/*
 * YTRevive - taiHEN plugin for the official PS Vita YouTube app (v2.30)
 *
 * The app talks to the long-dead GData v2 API (gdata.youtube.com/feeds/api),
 * registers itself through www.google.com/youtube/accounts/registerDevice and
 * signs in with an OAuth client that Google has disabled. This plugin hooks
 * the app's SceHttp imports and the web-browser launcher and sends all of that
 * traffic to a YTRevive bridge server, which speaks the old protocol and
 * translates it to today's YouTube.
 *
 * Nothing in the app binary is patched, only imports are hooked, so the plugin
 * does not depend on code addresses and works with any region of v2.30
 * (and very likely older 2.x builds too).
 *
 * Since 1.5 most of the bridge runs inside the plugin (../core): lists,
 * search, related videos, comments and channels are answered on the Vita
 * itself. Video playback and sign-in still use the bridge server for now.
 *
 * Config: ux0:data/ytrevive/config.txt
 *   server=http://192.168.1.50:8787
 *   core=1        answer list requests in the plugin (0 = send everything to the server)
 *   region=US     region for feeds and search
 *   hd=1  ryd=1  workers=4  heap_mb=8
 *   rewrite_callback=1
 *   log=0
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/devctl.h>
#include <psp2/io/stat.h>
#include <taihen.h>
#include <stdarg.h>

#include <psp2/kernel/processmgr.h>
#include "../../core/ytc.h"
/* memcpy/memset and the rest of the tiny libc live in minilibc.c */

#define CONFIG_PATH "ux0:data/ytrevive/config.txt"
#define LOG_PATH    "ux0:data/ytrevive/log.txt"

/* NIDs taken from the app's import table */
#define NID_LIB_SCEHTTP                    0xE8F15CDE
#define NID_sceHttpCreateConnectionWithURL 0xC616C200
#define NID_sceHttpCreateRequestWithURL    0xBD5DA1D0
#define NID_sceHttpCreateConnection        0xAEB3307E
#define NID_LIB_WEBBROWSER_CB              0xED5B824D
#define NID_sceAppUtilLaunchWebBrowserCB   0x3ED8F841

#define APP_MODULE_NAME "YouTubePlayerMain"

/* ------------------------------------------------------------------ */
/* config + logging                                                    */
/* ------------------------------------------------------------------ */
static char g_server[160] = "http://192.168.1.2:8787"; /* scheme://host[:port], no trailing slash */
static void log_printf(const char *fmt, ...);
#include "rewrite.h"
static char g_host[128] = "192.168.1.2";
static unsigned short g_port = 8787;
static int g_rewrite_cb = 1;
static int g_log = 0;
static int g_redirect_cache = 1;
static int g_selftest = 0;
static int g_heap_mb = 8;
static void maybe_start_selftest(void);

static void log_printf(const char *fmt, ...) {
	if (!g_log) return;
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	sceClibVsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
	if (fd >= 0) {
		sceIoWrite(fd, buf, s_len(buf));
		sceIoWrite(fd, "\n", 1);
		sceIoClose(fd);
	}
}

void ytr_log(const char *msg) { log_printf("%s", msg); }

static void parse_server(void) {
	/* The bridge server only speaks plain HTTP; a TLS handshake against it shows up
	 * as "Bad line ending, expected CRLF" on the server and an SSL error on the Vita. */
	if (s_starts(g_server, "https://")) {
		int l = s_len(g_server);
		for (int k = 4; k < l; k++) g_server[k] = g_server[k + 1]; /* "https://x" -> "http://x" */
		log_printf("note: config said https://, using plain http:// (the server does not speak TLS)");
	}
	/* strip trailing slashes */
	int n = s_len(g_server);
	while (n > 0 && g_server[n - 1] == '/') g_server[--n] = 0;

	const char *p = g_server;
	if (s_starts(p, "http://")) p += 7;
	else if (s_starts(p, "https://")) p += 8;

	int i = 0;
	while (p[i] && p[i] != ':' && p[i] != '/' && i < (int)sizeof(g_host) - 1) { g_host[i] = p[i]; i++; }
	g_host[i] = 0;

	g_port = s_starts(g_server, "https://") ? 443 : 80;
	if (p[i] == ':') {
		unsigned int port = 0;
		i++;
		while (p[i] >= '0' && p[i] <= '9') { port = port * 10 + (p[i] - '0'); i++; }
		if (port > 0 && port < 65536) g_port = (unsigned short)port;
	}
}

static int g_core_cfg = 1;
static void load_config(void) {
	static char buf[2048];
	SceUID fd = sceIoOpen(CONFIG_PATH, SCE_O_RDONLY, 0);
	if (fd < 0) return;
	int len = sceIoRead(fd, buf, sizeof(buf) - 1);
	sceIoClose(fd);
	if (len <= 0) return;
	buf[len] = 0;

	char *line = buf;
	while (*line) {
		char *end = line;
		while (*end && *end != '\n' && *end != '\r') end++;
		char saved = *end;
		*end = 0;

		while (*line == ' ' || *line == '\t') line++;
		if (*line && *line != '#' && *line != ';') {
			char *eq = line;
			while (*eq && *eq != '=') eq++;
			if (*eq == '=') {
				*eq = 0;
				char *key = line, *val = eq + 1;
				/* trim */
				int kl = s_len(key); while (kl > 0 && (key[kl - 1] == ' ' || key[kl - 1] == '\t')) key[--kl] = 0;
				while (*val == ' ' || *val == '\t') val++;
				int vl = s_len(val); while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = 0;

				if (s_ieq_n(key, "server", 7)) s_copy(g_server, val, sizeof(g_server));
				else if (s_ieq_n(key, "rewrite_callback", 17)) g_rewrite_cb = (val[0] == '1');
				else if (s_ieq_n(key, "log", 4)) g_log = (val[0] == '1');
				else if (s_ieq_n(key, "redirect_cache", 15)) g_redirect_cache = (val[0] == '1');
				else if (s_ieq_n(key, "selftest", 9)) g_selftest = (val[0] == '1');
				else if (s_ieq_n(key, "core", 5)) g_core_cfg = (val[0] == '1');
				else if (s_ieq_n(key, "hd", 3)) ytc_cfg.hd = (val[0] == '1');
				else if (s_ieq_n(key, "ryd", 4)) ytc_cfg.ryd = (val[0] == '1');
				else if (s_ieq_n(key, "enrich", 7)) ytc_cfg.enrich = (val[0] == '1');
				else if (s_ieq_n(key, "workers", 8)) { int w = val[0] - '0'; if (w >= 1 && w <= 8) ytc_cfg.workers = w; }
				else if (s_ieq_n(key, "heap_mb", 8)) {
					int m = 0;
					for (char *q = val; *q >= '0' && *q <= '9'; q++) m = m * 10 + (*q - '0');
					if (m >= 4 && m <= 64) g_heap_mb = m;
				} else if (s_ieq_n(key, "region", 7) && s_len(val) == 2) {
					ytc_cfg.region[0] = (char)(val[0] & ~0x20); ytc_cfg.region[1] = (char)(val[1] & ~0x20); ytc_cfg.region[2] = 0;
				}
			}
		}
		if (!saved) break;
		line = end + 1;
	}
}

/* ------------------------------------------------------------------ */
/* hooks                                                               */
/* ------------------------------------------------------------------ */
static void try_hook(SceUID *uid, tai_hook_ref_t *ref, uint32_t nid, const void *fn, const char *name) {
	if (*uid >= 0) return;
	SceUID r = taiHookFunctionImport(ref, TAI_MAIN_MODULE, NID_LIB_SCEHTTP, nid, fn);
	if (r >= 0) {
		*uid = r;
		log_printf("hooked %s (%08x)", name, r);
		return;
	}
	if (r == (SceUID)0x9001000A) return; /* SceHttp not loaded yet: retried after the next sysmodule load */
	/* The import hook can fail even though the app imports the function (seen with
	 * sceHttpCreateRequest). Hook the function in SceLibHttp itself instead. That
	 * also sees the core's own calls, which is harmless: the core never talks to a
	 * redirected host, so those pass straight through. */
	SceUID e = taiHookFunctionExport(ref, "SceLibHttp", NID_LIB_SCEHTTP, nid, fn);
	if (e >= 0) *uid = e;
	log_printf("hook %s: import %08x, export %08x", name, r, e);
}
#include "vhttp.h"

static tai_hook_ref_t ref_conn_url, ref_req_url, ref_conn, ref_browser;
static SceUID hk_conn_url = -1, hk_req_url = -1, hk_conn = -1, hk_browser = -1;

/* request id -> url, so status codes can be logged against the URL */
#define REQ_SLOTS 32
static struct { int id; char url[200]; } g_reqs[REQ_SLOTS];
static volatile unsigned int g_req_idx;

static void remember_req(int id, const char *what) {
	if (!g_log || id < 0) return;
	unsigned int i = __atomic_fetch_add(&g_req_idx, 1, __ATOMIC_RELAXED) % REQ_SLOTS;
	g_reqs[i].id = id;
	s_copy(g_reqs[i].url, what ? what : "?", sizeof(g_reqs[i].url));
}

static const char *req_url(int id) {
	for (int i = 0; i < REQ_SLOTS; i++) if (g_reqs[i].id == id) return g_reqs[i].url;
	return "?";
}

static int hook_sceHttpCreateConnectionWithURL(int tmplId, const char *url, int enableKeepalive) {
	const char *u = rewrite_url(url);
	int r = TAI_CONTINUE(int, ref_conn_url, tmplId, u, enableKeepalive);
	conn_map_put(r, 0, 0, 0, url);
	log_printf("[http] connURL %s = %08x", u, r);
	return r;
}

static int hook_sceHttpCreateRequestWithURL(int connId, int method, const char *url, unsigned long long contentLength) {
	log_printf("[http] createURL conn=%08x m=%d %s lr=%p", connId, method, url ? url : "?", __builtin_return_address(0));
	int v = vreq_create(method, url);
	if (v) return v;
	const char *u = rewrite_url(url);
	int r = TAI_CONTINUE(int, ref_req_url, connId, method, u, contentLength);
	log_printf("[http] req m=%d %s = %08x", method, u, r);
	remember_req(r, u);
	return r;
}

static tai_hook_ref_t ref_status, ref_send, ref_req;
static SceUID hk_status = -1, hk_send = -1, hk_req = -1;

static int hook_sceHttpGetStatusCode(int reqId, int *statusCode) {
	vreq *v = vreq_get(reqId);
	if (v) { if (statusCode) *statusCode = v->sent ? v->resp.status : 0; return v->sent ? 0 : (int)0x80431082; }
	int r = TAI_CONTINUE(int, ref_status, reqId, statusCode);
	log_printf("[http] status %d (ret %08x) for %s", statusCode ? *statusCode : -1, r, req_url(reqId));
	return r;
}

static int hook_sceHttpSendRequest(int reqId, const void *data, unsigned int size) {
	vreq *v = vreq_get(reqId);
	if (v) return vreq_send(v, data, size);
	int r = TAI_CONTINUE(int, ref_send, reqId, data, size);
	if (r < 0) log_printf("[http] send FAILED %08x for %s", r, req_url(reqId));
	return r;
}

static int hook_sceHttpCreateRequest(int connId, int method, const char *path, unsigned long long contentLength) {
	const char *origin = conn_map_get(connId);
	log_printf("[http] create conn=%08x (%s) m=%d %s lr=%p", connId, origin ? origin : "?", method, path ? path : "?", __builtin_return_address(0));
	if (origin && path && path[0] == '/') {
		char *full = urlbuf_get();
		int pos = 0;
		if (append_raw(full, &pos, URLBUF_SIZE, origin) && append_raw(full, &pos, URLBUF_SIZE, path)) {
			int v = vreq_create(method, full);
			if (v) return v;
		}
	}
	int r = TAI_CONTINUE(int, ref_req, connId, method, path, contentLength);
	log_printf("[http] req(path) m=%d %s = %08x", method, path ? path : "?", r);
	remember_req(r, path);
	return r;
}

static int hook_sceHttpCreateConnection(int tmplId, const char *serverName, const char *scheme, unsigned short port, int enableKeepalive) {
	if (serverName && host_is_redirected(serverName, s_len(serverName))) {
		log_printf("[http] connection %s://%s:%u -> %s:%u", scheme ? scheme : "?", serverName, port, g_host, g_port);
		maybe_start_selftest();
		int r = TAI_CONTINUE(int, ref_conn, tmplId, g_host, s_starts(g_server, "https://") ? "https" : "http", g_port, enableKeepalive);
		conn_map_put(r, scheme, serverName, port, 0);
		return r;
	}
	log_printf("[http] connection %s://%s:%u (not redirected)", scheme ? scheme : "?", serverName ? serverName : "?", port);
	return TAI_CONTINUE(int, ref_conn, tmplId, serverName, scheme, port, enableKeepalive);
}

#include "selftest.h"

/* Layout recovered from the app (FUN_812818c2): 0x18 bytes, mode = 1 */
typedef struct BrowserCBParam {
	const char *url;
	unsigned int url_len;
	const char *callback_url;
	unsigned int callback_len;
	unsigned int mode;
	unsigned int reserved;
} BrowserCBParam;

static char g_browser_url[2048];
static char g_callback_url[256];

static int hook_launch_browser(BrowserCBParam *param) {
	static const char auth_prefix[] = "https://accounts.google.com/o/oauth2/auth";
	if (param && param->url && s_starts(param->url, auth_prefix)) {
		BrowserCBParam np = *param;
		int pos = 0, ok = 1;
		ok &= append_raw(g_browser_url, &pos, sizeof(g_browser_url), g_server);
		ok &= append_raw(g_browser_url, &pos, sizeof(g_browser_url), "/o/oauth2/auth");
		ok &= append_raw(g_browser_url, &pos, sizeof(g_browser_url), param->url + sizeof(auth_prefix) - 1);
		if (g_rewrite_cb) {
			ok &= append_raw(g_browser_url, &pos, sizeof(g_browser_url), "&ytr_cb=1");
			int cpos = 0;
			ok &= append_raw(g_callback_url, &cpos, sizeof(g_callback_url), g_server);
			ok &= append_raw(g_callback_url, &cpos, sizeof(g_callback_url), "/vitayt/authorized.html");
			np.callback_url = g_callback_url;
			np.callback_len = cpos;
		}
		if (ok) {
			np.url = g_browser_url;
			np.url_len = pos;
			log_printf("[browser] %s -> %s (cb %s)", param->url, np.url, np.callback_url ? np.callback_url : "-");
			return TAI_CONTINUE(int, ref_browser, &np);
		}
	}
	return TAI_CONTINUE(int, ref_browser, param);
}

/* ------------------------------------------------------------------ */
/* Video cache: the player downloads the whole MP4 to cache0:pdl_cache.mp4 */
/* and refuses to start when the size from HEAD doesn't fit the app's     */
/* small cache partition (FUN_812ae65c -> sceAppUtilCacheGetDevInfo).     */
/* We move those files to ux0 and report ux0's free space instead.        */
/* ------------------------------------------------------------------ */
#define NID_LIB_SCEAPPUTILCACHE        0xE96B941B
#define NID_sceAppUtilCacheGetDevInfo  0x1171B736
#define NID_LIB_SCELIBKERNEL           0xCAE9ACE6
#define NID_sceIoOpen                  0x6C60AC61
#define NID_sceIoRemove                0xE20ED0F3
#define NID_sceIoGetstat               0xBCA5B623
#define NID_sceIoRename                0xF737E369
#define NID_sceIoChstat                0x29482F7F
#define CACHE_DIR "ux0:data/ytrevive/"


static tai_hook_ref_t ref_devinfo, ref_open, ref_remove, ref_getstat, ref_rename, ref_chstat;
static SceUID hk_devinfo = -1, hk_open = -1, hk_remove = -1, hk_getstat = -1, hk_rename = -1, hk_chstat = -1;

static const char *redirect_path(const char *path) {
	if (!g_redirect_cache || !path || !s_starts(path, "cache0:")) return path;
	const char *rest = path + 7;
	while (*rest == '/') rest++;
	if (!s_starts(rest, "pdl_cache")) return path;
	char *out = urlbuf_get();
	int pos = 0;
	if (!append_raw(out, &pos, URLBUF_SIZE, CACHE_DIR) || !append_raw(out, &pos, URLBUF_SIZE, rest)) return path;
	return out;
}

static SceUID hook_sceIoOpen(const char *file, int flags, SceMode mode) {
	const char *p = redirect_path(file);
	SceUID r = TAI_CONTINUE(SceUID, ref_open, p, flags, mode);
	if (p != file) log_printf("[cache] open %s -> %s flags=%x = %08x", file, p, flags, r);
	else if (file && !s_starts(file, "app0:")) log_printf("[io] open %s flags=%x = %08x", file, flags, r);
	return r;
}
static int hook_sceIoRemove(const char *file) {
	return TAI_CONTINUE(int, ref_remove, redirect_path(file));
}
static int hook_sceIoGetstat(const char *file, void *stat) {
	return TAI_CONTINUE(int, ref_getstat, redirect_path(file), stat);
}
static int hook_sceIoRename(const char *a, const char *b) {
	return TAI_CONTINUE(int, ref_rename, redirect_path(a), redirect_path(b));
}
static int hook_sceIoChstat(const char *file, void *stat, int bits) {
	return TAI_CONTINUE(int, ref_chstat, redirect_path(file), stat, bits);
}

typedef struct { unsigned long long max_size, free_size; unsigned int cluster_size; void *unk; } DevInfo;

static int hook_sceAppUtilCacheGetDevInfo(unsigned long long *total, unsigned long long *free_bytes) {
	int ret = TAI_CONTINUE(int, ref_devinfo, total, free_bytes);
	log_printf("[cache] GetDevInfo original ret=%08x total=%u KB free=%u KB", ret,
	           total ? (unsigned)(*total >> 10) : 0, free_bytes ? (unsigned)(*free_bytes >> 10) : 0);
	if (ret == 0 && g_redirect_cache) {
		DevInfo di;
		sceClibMemset(&di, 0, sizeof(di));
		unsigned long long f = 2ULL << 30; /* fallback: 2 GB */
		if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &di, sizeof(di)) >= 0 && di.free_size)
			f = di.free_size > (64ULL << 20) ? di.free_size - (64ULL << 20) : 0;
		if (free_bytes) *free_bytes = f;
		if (total && *total < f) *total = f;
		log_printf("[cache] GetDevInfo -> free %u MB (ux0)", (unsigned)(f >> 20));
	}
	return ret;
}

static void install_cache_hooks(void) {
	hk_devinfo = taiHookFunctionImport(&ref_devinfo, TAI_MAIN_MODULE, NID_LIB_SCEAPPUTILCACHE, NID_sceAppUtilCacheGetDevInfo, hook_sceAppUtilCacheGetDevInfo);
	hk_open = taiHookFunctionImport(&ref_open, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoOpen, hook_sceIoOpen);
	hk_remove = taiHookFunctionImport(&ref_remove, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoRemove, hook_sceIoRemove);
	hk_getstat = taiHookFunctionImport(&ref_getstat, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoGetstat, hook_sceIoGetstat);
	hk_rename = taiHookFunctionImport(&ref_rename, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoRename, hook_sceIoRename);
	hk_chstat = taiHookFunctionImport(&ref_chstat, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoChstat, hook_sceIoChstat);
	log_printf("cache hooks: devinfo=%08x open=%08x remove=%08x getstat=%08x rename=%08x chstat=%08x",
	           hk_devinfo, hk_open, hk_remove, hk_getstat, hk_rename, hk_chstat);
}

static void release_cache_hooks(void) {
	if (hk_devinfo >= 0) taiHookRelease(hk_devinfo, ref_devinfo);
	if (hk_open >= 0) taiHookRelease(hk_open, ref_open);
	if (hk_remove >= 0) taiHookRelease(hk_remove, ref_remove);
	if (hk_getstat >= 0) taiHookRelease(hk_getstat, ref_getstat);
	if (hk_rename >= 0) taiHookRelease(hk_rename, ref_rename);
	if (hk_chstat >= 0) taiHookRelease(hk_chstat, ref_chstat);
}

/* ------------------------------------------------------------------ */
/* SceHttp is not loaded when the app starts: the app pulls it in later  */
/* with sceSysmoduleLoadModule(), and until then its import stubs are    */
/* unresolved (taiHEN returns TAI_ERROR_STUB_NOT_RESOLVED). So the HTTP  */
/* hooks are (re)installed after every sysmodule load, and released      */
/* before the HTTP library is unloaded.                                  */
/* ------------------------------------------------------------------ */
#define NID_LIB_SCESYSMODULE        0x03FCF19D
#define NID_sceSysmoduleLoadModule   0x79A0160A
#define NID_sceSysmoduleUnloadModule 0x31D87805
#define SYSMODULE_HTTP  0x0002
#define SYSMODULE_HTTPS 0x0004

static tai_hook_ref_t ref_sm_load, ref_sm_unload;
static SceUID hk_sm_load = -1, hk_sm_unload = -1;

/* sceHttpCreateRequest2 / sceHttpCreateRequestWithURL2 take the method as a string.
 * The ELF we analyzed doesn't import them, but the app on a user's Vita may. */
static tai_hook_ref_t ref_req2, ref_requrl2;
static SceUID hk_req2 = -1, hk_requrl2 = -1;

static int method_num(const char *m) {
	static const char *const N[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT"};
	for (int i = 0; m && i < 8; i++) if (!sceClibStrncmp(m, N[i], 8)) return i;
	return -1;
}
static int hook_sceHttpCreateRequest2(int connId, const char *method, const char *path, unsigned long long contentLength) {
	const char *origin = conn_map_get(connId);
	log_printf("[http] create2 conn=%08x (%s) %s %s lr=%p", connId, origin ? origin : "?", method ? method : "?", path ? path : "?",
	           __builtin_return_address(0));
	int m = method_num(method);
	if (m >= 0 && origin && path && path[0] == '/') {
		char *full = urlbuf_get();
		int pos = 0;
		if (append_raw(full, &pos, URLBUF_SIZE, origin) && append_raw(full, &pos, URLBUF_SIZE, path)) {
			int v = vreq_create(m, full);
			if (v) return v;
		}
	}
	int r = TAI_CONTINUE(int, ref_req2, connId, method, path, contentLength);
	remember_req(r, path);
	return r;
}
static int hook_sceHttpCreateRequestWithURL2(int connId, const char *method, const char *url, unsigned long long contentLength) {
	log_printf("[http] createURL2 conn=%08x %s %s lr=%p", connId, method ? method : "?", url ? url : "?", __builtin_return_address(0));
	int m = method_num(method);
	if (m >= 0 && url) {
		/* the app passes only a path here, on a connection made from a host name */
		const char *full = url;
		const char *origin = url[0] == '/' ? conn_map_get(connId) : 0;
		if (origin) {
			char *b = urlbuf_get();
			int pos = 0;
			full = append_raw(b, &pos, URLBUF_SIZE, origin) && append_raw(b, &pos, URLBUF_SIZE, url) ? b : 0;
		}
		int v = full ? vreq_create(m, full) : 0;
		if (v) return v;
	}
	const char *u = rewrite_url(url);
	int r = TAI_CONTINUE(int, ref_requrl2, connId, method, u, contentLength);
	remember_req(r, u);
	return r;
}

/* Writes the SceHttp NIDs the running app imports to the log, to compare with the ELF. */
static void dump_http_imports(void) {
	tai_module_info_t info;
	info.size = sizeof(info);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &info) < 0) return;
	int libs = 0;
	for (uintptr_t cur = info.imports_start; cur < info.imports_end;) {
		unsigned short size = *(unsigned short *)cur;
		if (size != 0x34 && size != 0x24) { log_printf("[imports] odd entry size %u", size); break; }
		unsigned short nf = *(unsigned short *)(cur + 6);
		uint32_t lnid = size == 0x34 ? *(uint32_t *)(cur + 0x10) : *(uint32_t *)(cur + 0x0c);
		const uint32_t *nids = (const uint32_t *)(size == 0x34 ? *(uint32_t *)(cur + 0x1c) : *(uint32_t *)(cur + 0x14));
		libs++;
		if (lnid == NID_LIB_SCEHTTP) {
			char line[400];
			int pos = sceClibSnprintf(line, sizeof(line), "[imports] SceHttp %u functions:", nf);
			for (int i = 0; i < nf && pos < (int)sizeof(line) - 12; i++) pos += sceClibSnprintf(line + pos, sizeof(line) - pos, " %08x", (unsigned)nids[i]);
			log_printf("%s", line);
		}
		cur += size;
	}
	log_printf("[imports] %d libraries, module %s nid %08x", libs, info.name, (unsigned)info.module_nid);
}

static void install_http_hooks(void) {
	try_hook(&hk_conn_url, &ref_conn_url, NID_sceHttpCreateConnectionWithURL, hook_sceHttpCreateConnectionWithURL, "sceHttpCreateConnectionWithURL");
	try_hook(&hk_req_url, &ref_req_url, NID_sceHttpCreateRequestWithURL, hook_sceHttpCreateRequestWithURL, "sceHttpCreateRequestWithURL");
	try_hook(&hk_conn, &ref_conn, NID_sceHttpCreateConnection, hook_sceHttpCreateConnection, "sceHttpCreateConnection");
	if (g_log || g_core) { /* needed for virtual requests; otherwise diagnostics only */
		try_hook(&hk_status, &ref_status, 0x27071691, hook_sceHttpGetStatusCode, "sceHttpGetStatusCode");
		try_hook(&hk_send, &ref_send, 0x9CA58B99, hook_sceHttpSendRequest, "sceHttpSendRequest");
		try_hook(&hk_req, &ref_req, 0xB0284270, hook_sceHttpCreateRequest, "sceHttpCreateRequest");
	}
	install_vhttp_hooks();
	if (g_core || g_log) {
		if (hk_req2 < 0) { SceUID e = taiHookFunctionExport(&ref_req2, "SceLibHttp", NID_LIB_SCEHTTP, 0x857D9242, hook_sceHttpCreateRequest2); if (e >= 0) { hk_req2 = e; log_printf("hooked sceHttpCreateRequest2 (export %08x)", e); } }
		if (hk_requrl2 < 0) { SceUID e = taiHookFunctionExport(&ref_requrl2, "SceLibHttp", NID_LIB_SCEHTTP, 0x1B6B7983, hook_sceHttpCreateRequestWithURL2); if (e >= 0) { hk_requrl2 = e; log_printf("hooked sceHttpCreateRequestWithURL2 (export %08x)", e); } }
	}
}

static void release_http_hooks(void) {
	if (hk_conn_url >= 0) { taiHookRelease(hk_conn_url, ref_conn_url); hk_conn_url = -1; }
	if (hk_req_url >= 0) { taiHookRelease(hk_req_url, ref_req_url); hk_req_url = -1; }
	if (hk_conn >= 0) { taiHookRelease(hk_conn, ref_conn); hk_conn = -1; }
	if (hk_status >= 0) { taiHookRelease(hk_status, ref_status); hk_status = -1; }
	if (hk_send >= 0) { taiHookRelease(hk_send, ref_send); hk_send = -1; }
	if (hk_req >= 0) { taiHookRelease(hk_req, ref_req); hk_req = -1; }
	release_vhttp_hooks();
	if (hk_req2 >= 0) { taiHookRelease(hk_req2, ref_req2); hk_req2 = -1; }
	if (hk_requrl2 >= 0) { taiHookRelease(hk_requrl2, ref_requrl2); hk_requrl2 = -1; }
}

static int hook_sysmodule_load(unsigned short id) {
	int ret = TAI_CONTINUE(int, ref_sm_load, id);
	log_printf("sceSysmoduleLoadModule(0x%04x) = %08x", id, ret);
	install_http_hooks();
	return ret;
}

static int hook_sysmodule_unload(unsigned short id) {
	if (id == SYSMODULE_HTTP || id == SYSMODULE_HTTPS) {
		log_printf("sceSysmoduleUnloadModule(0x%04x): releasing HTTP hooks", id);
		release_http_hooks();
	}
	int ret = TAI_CONTINUE(int, ref_sm_unload, id);
	install_http_hooks(); /* still loaded (e.g. HTTPS unloaded, HTTP kept): hook again */
	return ret;
}

/* ------------------------------------------------------------------ */
/* module entry                                                        */
/* ------------------------------------------------------------------ */
void _start() __attribute__((weak, alias("module_start")));

int module_start(SceSize args, void *argp) {
	(void)args; (void)argp;

	tai_module_info_t info;
	info.size = sizeof(info);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &info) < 0) return SCE_KERNEL_START_NO_RESIDENT;
	if (sceClibStrncmp(info.name, APP_MODULE_NAME, sizeof(info.name)) != 0) return SCE_KERNEL_START_NO_RESIDENT;

	load_config();
	if (g_selftest) g_log = 1;
	parse_server();
	log_printf("YTRevive 1.5.4 loaded, server=%s host=%s port=%u cb=%d", g_server, g_host, g_port, g_rewrite_cb);

	/* The core's heap and router thread are set up on the first request it
	 * handles, not here: at this point the app hasn't made its own allocations
	 * yet, and taking memory now can make them fail (1.5.0 crashed at boot). */
	if (g_log) dump_http_imports();
	g_core = g_core_cfg;
	log_printf("[core] %s (heap %d MB on first use)", g_core ? "enabled" : "disabled", g_heap_mb);

	hk_sm_load = taiHookFunctionImport(&ref_sm_load, TAI_MAIN_MODULE, NID_LIB_SCESYSMODULE,
	                                   NID_sceSysmoduleLoadModule, hook_sysmodule_load);
	hk_sm_unload = taiHookFunctionImport(&ref_sm_unload, TAI_MAIN_MODULE, NID_LIB_SCESYSMODULE,
	                                     NID_sceSysmoduleUnloadModule, hook_sysmodule_unload);
	hk_browser = taiHookFunctionImport(&ref_browser, TAI_MAIN_MODULE, NID_LIB_WEBBROWSER_CB,
	                                   NID_sceAppUtilLaunchWebBrowserCB, hook_launch_browser);
	install_http_hooks(); /* in case SceHttp is already loaded */
	if (g_redirect_cache) {
		sceIoMkdir("ux0:data/ytrevive", 0777);
		install_cache_hooks();
	}

	log_printf("hooks: sysmoduleLoad=%08x sysmoduleUnload=%08x browser=%08x http=%08x/%08x/%08x",
	           hk_sm_load, hk_sm_unload, hk_browser, hk_conn_url, hk_req_url, hk_conn);
	return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp) {
	(void)args; (void)argp;
	release_http_hooks();
	release_cache_hooks();
	if (hk_browser >= 0) taiHookRelease(hk_browser, ref_browser);
	if (hk_sm_load >= 0) taiHookRelease(hk_sm_load, ref_sm_load);
	if (hk_sm_unload >= 0) taiHookRelease(hk_sm_unload, ref_sm_unload);
	return SCE_KERNEL_STOP_SUCCESS;
}
