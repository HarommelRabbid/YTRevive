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
 *   play=1        play videos from the plugin (0 = from the server)
 *   region=auto   region for feeds and search: auto = the country the app asks for, or a code like US, GB, RO
 *   topics=cars,car review,technology,tech review   signed-out home feed (searches)
 *   hd=1  ryd=1  workers=4  heap_mb=10 (most memory the core may hold at once)
 *   rewrite_callback=1
 *   log=0
 */
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/devctl.h>
#include <psp2/io/stat.h>
#include <taihen.h>
#include <stdarg.h>

#include <psp2/kernel/processmgr.h>
#include "../../core/ytc.h"
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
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
static char g_server[160] = ""; /* optional, for development: scheme://host[:port] of a GData bridge for requests the plugin does not answer */
static void log_printf(const char *fmt, ...);
#include "rewrite.h"
static char g_host[128] = "";
static unsigned short g_port = 8787;
static int g_rewrite_cb = 1;
static int g_log = 0;
static int g_ssl_extra_kb = 192;
static int g_signin_plugin = 1; /* sign in without the server (config signin=plugin|server) */ /* SceSsl pool on top of the app's (config ssl_extra_kb) */
static int g_redirect_cache = 1;
static int g_heap_mb = 10;
static int g_heap_mem = 3; /* heap_mem=auto|main|cdram|phycont */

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
	if (!g_server[0]) return;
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
				else if (s_ieq_n(key, "signin", 7)) g_signin_plugin = !s_ieq_n(val, "server", 7);
				else if (s_ieq_n(key, "rewrite_callback", 17)) g_rewrite_cb = (val[0] == '1');
				else if (s_ieq_n(key, "log", 4)) g_log = (val[0] == '1');
				else if (s_ieq_n(key, "redirect_cache", 15)) g_redirect_cache = (val[0] == '1');
				else if (s_ieq_n(key, "core", 5)) g_core_cfg = (val[0] == '1');
				else if (s_ieq_n(key, "hd", 3)) ytc_cfg.hd = (val[0] == '1');
				else if (s_ieq_n(key, "ryd", 4)) ytc_cfg.ryd = (val[0] == '1');
				else if (s_ieq_n(key, "play", 5)) ytc_cfg.play = (val[0] == '1');
				else if (s_ieq_n(key, "ssl_extra_kb", 13)) {
					int k = 0;
					for (char *q = val; *q >= '0' && *q <= '9'; q++) k = k * 10 + (*q - '0');
					if (k <= 1024) g_ssl_extra_kb = k;
				}
				else if (s_ieq_n(key, "topics", 7)) s_copy(ytc_cfg.topics, val, sizeof(ytc_cfg.topics));
				else if (s_ieq_n(key, "enrich", 7)) ytc_cfg.enrich = (val[0] == '1');
				else if (s_ieq_n(key, "workers", 8)) { int w = val[0] - '0'; if (w >= 1 && w <= 8) ytc_cfg.workers = w; }
				else if (s_ieq_n(key, "heap_mem", 9))
					g_heap_mem = s_ieq_n(val, "main", 4) ? 0 : s_ieq_n(val, "cdram", 5) ? 1 : s_ieq_n(val, "phycont", 7) ? 2 : 3;
				else if (s_ieq_n(key, "heap_mb", 8)) {
					int m = 0;
					for (char *q = val; *q >= '0' && *q <= '9'; q++) m = m * 10 + (*q - '0');
					if (m >= 4 && m <= 64) g_heap_mb = m;
				} else if (s_ieq_n(key, "region", 7) && s_ieq_n(val, "auto", 5)) {
					ytc_cfg.region[0] = 0;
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
	/* 9001000A: SceHttp not loaded yet, retried after the next sysmodule load.
	 * No export-hook fallback: patching SceLibHttp's code (1.5.2-1.5.4) could
	 * leak into other processes and freeze the system when switching apps. */
	if (r != (SceUID)0x9001000A) log_printf("hook %s failed: %08x", name, r);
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

static tai_hook_ref_t ref_status, ref_send;
static SceUID hk_status = -1, hk_send = -1;

static int hook_sceHttpGetStatusCode(int reqId, int *statusCode) {
	vreq *v = vreq_get(reqId);
	if (v) {
		VLOG(v, "GetStatusCode");
		if (statusCode) *statusCode = v->sent ? v->resp.status : 0;
		return v->sent ? 0 : (int)0x80431082;
	}
	int r = TAI_CONTINUE(int, ref_status, reqId, statusCode);
	log_printf("[http] status %d (ret %08x) for %s", statusCode ? *statusCode : -1, r, req_url(reqId));
	return r;
}

static int hook_sceHttpSendRequest(int reqId, const void *data, unsigned int size) {
	vreq *v = vreq_get(reqId);
	if (v) { VLOG(v, "SendRequest"); return vreq_send(v, data, size); }
	int r = TAI_CONTINUE(int, ref_send, reqId, data, size);
	if (r < 0) log_printf("[http] send FAILED %08x for %s", r, req_url(reqId));
	return r;
}


static int hook_sceHttpCreateConnection(int tmplId, const char *serverName, const char *scheme, unsigned short port, int enableKeepalive) {
	if (serverName && g_server[0] && host_is_redirected(serverName, s_len(serverName))) {
		log_printf("[http] connection %s://%s:%u -> %s:%u", scheme ? scheme : "?", serverName, port, g_host, g_port);
		int r = TAI_CONTINUE(int, ref_conn, tmplId, g_host, s_starts(g_server, "https://") ? "https" : "http", g_port, enableKeepalive);
		conn_map_put(r, scheme, serverName, port, 0);
		return r;
	}
	log_printf("[http] connection %s://%s:%u (not redirected)", scheme ? scheme : "?", serverName ? serverName : "?", port);
	int r = TAI_CONTINUE(int, ref_conn, tmplId, serverName, scheme, port, enableKeepalive);
	conn_map_put(r, scheme, serverName, port, 0); /* e.g. ytrevive.local: requests on it are answered by the core */
	return r;
}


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

/* Sign-in without the server: get a device code from Google (core/auth.c) and show
 * it on a page built into a data: URL. Its Continue link goes to the app's own
 * callback with code=<sid>; the app then trades that code at /o/oauth2/token, which
 * the core answers once the user has approved on youtube.com/activate. */
#include "signin_srv.h"
static char g_signin_page[64];
static char g_signin_data[2048];
static char g_si_dcode[200];
const char *auth_client_id(void); /* core/auth.c */

/* A short data: URL (1.8.0's 1.4 KB one was refused with 0x80100600; maybe for its
 * length): only characters a URL can't carry are escaped. */
static int short_data_url(const char *code, const char *cb, const char *sid, int with_script) {
	static char html[1600];
	int n;
	if (!with_script || !g_si_dcode[0])
		n = sceClibSnprintf(html, sizeof(html),
		    "<title>YouTube sign in</title><h1>Code: %s</h1><p>On a phone or computer go to youtube.com/activate, enter the code "
		    "and allow access. Then <a href=\"%s?code=%s\">continue</a>.</p>", code, cb, sid);
	else /* the page asks Google itself every 5 s and continues on its own, passing the
	      * refresh token in the code (RT.<token>); kept short: the browser refuses
	      * data: URLs over about 1 KB (1151 bytes failed with 0x80100600) */
		n = sceClibSnprintf(html, sizeof(html),
		    "<title>YouTube sign in</title><h1>Code: %s</h1><p>Enter it at youtube.com/activate. "
		    "<a href=\"%s?code=%s\">Continue</a></p><script>function p(){var x=new XMLHttpRequest;"
		    "x.open('POST','https://oauth2.googleapis.com/token');x.setRequestHeader('Content-Type','application/x-www-form-urlencoded');"
		    "x.onload=function(){var t=x.responseText.match(/refresh_token.:..([^\"]+)/);t?location='%s?code=RT.'+t[1]:setTimeout(p,5e3)};"
		    "x.send('%s&device_code=%s&grant_type=urn:ietf:params:oauth:grant-type:device_code')}setTimeout(p,5e3)</script>",
		    code, cb, sid, cb, auth_client_id(), g_si_dcode);
	(void)n;
	static const char hex[] = "0123456789ABCDEF";
	int pos = 0;
	if (!append_raw(g_signin_data, &pos, sizeof(g_signin_data), "data:text/html,")) return 0;
	for (const unsigned char *q = (const unsigned char *)html; *q; q++) {
		if (pos + 4 >= (int)sizeof(g_signin_data)) return 0;
		int keep = *q > 0x20 && *q < 0x7F && *q != '%' && *q != '#' && *q != '"' && *q != '\\';
		if (keep) g_signin_data[pos++] = (char)*q;
		else { g_signin_data[pos++] = '%'; g_signin_data[pos++] = hex[*q >> 4]; g_signin_data[pos++] = hex[*q & 15]; }
	}
	g_signin_data[pos] = 0;
	return pos;
}
static int signin_page(BrowserCBParam *param, BrowserCBParam *np) {
	if (!core_ready()) return 0;
	ytc_response r;
	sceClibMemset(&r, 0, sizeof(r));
	vp_handle("GET", "http://" YTC_MEDIA_HOST "/signin/start", 0, 0, 0, 0, &r);
	char sid[24] = "", code[24] = "", vurl[96] = "";
	static char dcode[200];
	dcode[0] = 0;
	if (r.status == 200 && r.body) {
		const char *p = r.body;
		char *outs[4] = {sid, code, vurl, dcode};
		int caps[4] = {sizeof(sid), sizeof(code), sizeof(vurl), sizeof(dcode)};
		for (int k = 0; k < 4; k++) {
			int n = 0;
			while (*p && *p != '\n' && n < caps[k] - 1) outs[k][n++] = *p++;
			outs[k][n] = 0;
			while (*p && *p != '\n') p++;
			if (*p) p++;
		}
	}
	ytc_response_free(&r);
	const char *cb = param->callback_url ? param->callback_url : "https://vitayt.dl.playstation.net/vitayt/authorized.html";
	if (!sid[0] || !code[0]) { log_printf("[browser] no sign-in code from Google"); }
	s_copy(g_si_sid, sid, sizeof(g_si_sid));
	s_copy(g_si_code, code[0] ? code : "(unavailable)", sizeof(g_si_code));
	s_copy(g_si_vurl, vurl[0] ? vurl : "google.com/device", sizeof(g_si_vurl));
	s_copy(g_si_cb, cb, sizeof(g_si_cb));
	s_copy(g_si_dcode, dcode, sizeof(g_si_dcode));
	const char *page = signin_server_url();
	if (!page) { log_printf("[browser] sign-in page server did not start"); return 0; }
	int pos = s_len(page);
	s_copy(g_signin_page, page, sizeof(g_signin_page));
	*np = *param;
	np->url = g_signin_page;
	np->url_len = pos;
	log_printf("[browser] sign-in page %s (code %s), callback %s", g_signin_page, code[0] ? code : "none", cb);
	return 1;
}

static int hook_launch_browser(BrowserCBParam *param) {
	static const char auth_prefix[] = "https://accounts.google.com/o/oauth2/auth";
	if (param && param->url && s_starts(param->url, auth_prefix) && g_core && (g_signin_plugin || !g_server[0])) {
		BrowserCBParam np;
		if (signin_page(param, &np)) {
			/* first a short data: page (no server needed), then the page server */
			for (int with_script = 1; with_script >= 0 && g_si_sid[0]; with_script--) {
				int dl = short_data_url(g_si_code, g_si_cb, g_si_sid, with_script);
				if (dl <= 0) continue;
				BrowserCBParam dp = np;
				dp.url = g_signin_data;
				dp.url_len = (unsigned)dl;
				int r = TAI_CONTINUE(int, ref_browser, &dp);
				log_printf("[browser] data: page%s (%d bytes) -> %08x", with_script ? " with auto-continue" : "", dl, r);
				if (r >= 0) return r;
			}
			int r = TAI_CONTINUE(int, ref_browser, &np);
			log_printf("[browser] launch -> %08x", r);
			return r;
		}
	}
	if (param && param->url && s_starts(param->url, auth_prefix) && g_server[0]) {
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

/* Diagnostics (log=1): where the player reads the cache file, compared with how far
 * the download got (g_dl_end in vhttp.h) */
#define NID_LIB_SCEIOFILEMGR 0xF2FF276E
static tai_hook_ref_t ref_ioread, ref_iopread;
static SceUID hk_ioread = -1, hk_iopread = -1;
static volatile SceUID g_pdl_fd[16];
static volatile int g_pdl_logs;
static int pdl_fd(SceUID fd) {
	for (int i = 0; i < 16; i++) if (g_pdl_fd[i] == fd && fd > 0) return 1;
	return 0;
}
static void pdl_read_log(const char *how, SceUID fd, long long off, unsigned size, int r) {
	long long end = g_dl_end;
	int ahead = end >= 0 && off + size > end;
	if (!ahead && r == (int)size) return;
	if (g_pdl_logs >= 200) return;
	g_pdl_logs++;
	log_printf("[pdl] player %s %u at %lld -> %d (download at %lld of %lld, %u ms in)", how, size, off, r, end, g_dl_total,
	           now_ms() - g_dl_t0);
}
static int hook_sceIoRead(SceUID fd, void *data, SceSize size) {
	if (!g_log || !pdl_fd(fd)) return TAI_CONTINUE(int, ref_ioread, fd, data, size);
	long long off = sceIoLseek(fd, 0, SCE_SEEK_CUR);
	int r = TAI_CONTINUE(int, ref_ioread, fd, data, size);
	pdl_read_log("read", fd, off, size, r);
	return r;
}
static int hook_sceIoPread(SceUID fd, void *data, SceSize size, SceOff off) {
	int r = TAI_CONTINUE(int, ref_iopread, fd, data, size, off);
	if (g_log && pdl_fd(fd)) pdl_read_log("pread", fd, off, size, r);
	return r;
}

static SceUID hook_sceIoOpen(const char *file, int flags, SceMode mode) {
	const char *p = redirect_path(file);
	SceUID r = TAI_CONTINUE(SceUID, ref_open, p, flags, mode);
	if (p != file && r > 0 && flags == SCE_O_RDONLY && s_contains(p, "pdl_cache.mp4")) {
		static int next;
		g_pdl_fd[next++ & 15] = r; /* fds are not reused quickly; the 16 most recent opens */
	}
	if (p != file && g_pdl_logs >= 200) return r; /* keep the log readable */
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

/* Diagnostics (log=1): the app's own memory block allocations */
static tai_hook_ref_t ref_memblock;
static SceUID hk_memblock = -1;
static SceUID hook_sceKernelAllocMemBlock(const char *name, SceKernelMemBlockType type, SceSize size, SceKernelAllocMemBlockOpt *opt) {
	SceUID r = TAI_CONTINUE(SceUID, ref_memblock, name, type, size, opt);
	if (g_log) log_printf("[mem] app AllocMemBlock %s type %08x %u KB -> %08x", name ? name : "?", (unsigned)type, (unsigned)(size >> 10), r);
	if (r < 0) vp_log_free_memory("after the app's failed allocation");
	if (name && s_starts(name, "SceVideoCoreAvcDec")) { g_vdec_ready = 1; g_vstart_ms = 0; } /* the last decoder block */
	return r;
}

static void install_cache_hooks(void) {
	/* always: it also tells the video-start gate (vhttp.h) when the decoder is ready */
	hk_memblock = taiHookFunctionImport(&ref_memblock, TAI_MAIN_MODULE, 0x37FE725A, 0xB9D5EBDE, hook_sceKernelAllocMemBlock);
	hk_devinfo = taiHookFunctionImport(&ref_devinfo, TAI_MAIN_MODULE, NID_LIB_SCEAPPUTILCACHE, NID_sceAppUtilCacheGetDevInfo, hook_sceAppUtilCacheGetDevInfo);
	hk_open = taiHookFunctionImport(&ref_open, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoOpen, hook_sceIoOpen);
	hk_remove = taiHookFunctionImport(&ref_remove, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoRemove, hook_sceIoRemove);
	hk_getstat = taiHookFunctionImport(&ref_getstat, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoGetstat, hook_sceIoGetstat);
	hk_rename = taiHookFunctionImport(&ref_rename, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoRename, hook_sceIoRename);
	hk_chstat = taiHookFunctionImport(&ref_chstat, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, NID_sceIoChstat, hook_sceIoChstat);
	if (g_log) {
		hk_ioread = taiHookFunctionImport(&ref_ioread, TAI_MAIN_MODULE, NID_LIB_SCEIOFILEMGR, 0xFDB32293, hook_sceIoRead);
		hk_iopread = taiHookFunctionImport(&ref_iopread, TAI_MAIN_MODULE, NID_LIB_SCELIBKERNEL, 0x52315AD7, hook_sceIoPread);
		log_printf("pdl read hooks: read=%08x pread=%08x", hk_ioread, hk_iopread);
	}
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
	if (hk_ioread >= 0) taiHookRelease(hk_ioread, ref_ioread);
	if (hk_iopread >= 0) taiHookRelease(hk_iopread, ref_iopread);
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

/* The app creates every gdata request with sceHttpCreateRequestWithURL2 (method as a
 * string, URL as a path on a host connection). */
static tai_hook_ref_t ref_requrl2;
static SceUID hk_requrl2 = -1;

static int method_num(const char *m) {
	static const char *const N[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT"};
	for (int i = 0; m && i < 8; i++) if (!sceClibStrncmp(m, N[i], 8)) return i;
	return -1;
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
		/* The app preloads the next related video in full (GET on this path; the player
		 * itself uses CreateRequestWithURL). That second remux and download during
		 * playback took the memory channel pages and comments need: decline it. */
		if (v && m == 0 && s_contains(full, "/vp/")) { vreq *pv = vreq_get(v); if (pv) pv->preload = 1; }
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

/* ------------------------------------------------------------------ */
/* Diagnostics (log=1): the app's own video pre-check (YouTube 2.30 patch  */
/* eboot, PCSF00150). Offsets are from segment 0 of YouTubePlayerMain.     */
/*   0x2f96d8  HEAD + cache space check -> ret, shortfall                 */
/*   0x0f01aa  ScePafHttpFile "get info" (Content-Length, Last-Modified)  */
/*   0x2f9d68  picks HD/SD: obj+0x40 = 0 HD, 1 SD, 3/4 error (+0x44 code) */
/* ------------------------------------------------------------------ */
static tai_hook_ref_t ref_d_check, ref_d_info, ref_d_state, ref_d_done, ref_d_open;
static SceUID hk_d_check = -1, hk_d_info = -1, hk_d_state = -1, hk_d_done = -1, hk_d_open = -1;
/* 0x0c2e62: FreeSpaceCheckForPlay completion (player, job, status 0 = done / 1 = cancelled) */
static int hook_d_done(unsigned char *player, unsigned char *job, int status) {
	log_printf("[pdl] check job finished: status %d, job state %d, code %08x", status, *(int *)(job + 0x40), *(unsigned *)(job + 0x44));
	int r = TAI_CONTINUE(int, ref_d_done, player, job, status);
	log_printf("[pdl] -> player state %d, code %08x (ret %d)", *(int *)(player + 0x54), *(unsigned *)(player + 0x58), r);
	return r;
}
/* Rating (to find the code that lights the Like/Dislike buttons):
 *   0x2947b0  rating API (vtable method): who calls it (LR) and with what
 *   0x294fa8  rating job: r2 = like (non-zero) / dislike (0) */
static tai_hook_ref_t ref_d_rapi, ref_d_rjob;
static SceUID hk_d_rapi = -1, hk_d_rjob = -1;
static const unsigned char *g_seg0;
static int hook_d_rapi(int a0, int a1, int a2, int a3) {
	unsigned lr = (unsigned)__builtin_return_address(0);
	log_printf("[rate] api(%08x, %08x, %08x, %08x) from +%x", a0, a1, a2, a3, lr - (unsigned)g_seg0);
	int r = TAI_CONTINUE(int, ref_d_rapi, a0, a1, a2, a3);
	log_printf("[rate] api -> %d", r);
	return r;
}
static int hook_d_rjob(int a0, int a1, int a2, int a3) {
	unsigned lr = (unsigned)__builtin_return_address(0);
	log_printf("[rate] job value %08x from +%x", a2, lr - (unsigned)g_seg0);
	int r = TAI_CONTINUE(int, ref_d_rjob, a0, a1, a2, a3);
	log_printf("[rate] job -> %d", r);
	return r;
}
/* one layer up: who creates / runs the rating jobs, and on which thread (the app's
 * main thread is the UI) */
static SceUID g_main_tid = -1;
#define RHOOK(n) \
	static tai_hook_ref_t ref_r##n; static SceUID hk_r##n = -1; \
	static int hook_r##n(int a0, int a1, int a2, int a3) { \
		unsigned lr = (unsigned)__builtin_return_address(0); \
		SceUID tid = sceKernelGetThreadId(); \
		log_printf("[rate] L%d(%08x, %08x, %08x, %08x) from +%x on %s thread %08x", n, a0, a1, a2, a3, lr - (unsigned)g_seg0, \
		           tid == g_main_tid ? "main" : "other", tid); \
		return TAI_CONTINUE(int, ref_r##n, a0, a1, a2, a3); \
	}
RHOOK(2) RHOOK(3) RHOOK(4) RHOOK(5)
/* crude backtrace: return addresses into the app's code found in the 4 KB of stack
 * above (each must follow a BL or BLX reg); the UI thread runs deep, so that's safe */
#define SEG0_TEXT 0x3f9bb8
static void rate_backtrace(const char *tag) {
	unsigned lo = (unsigned)__builtin_frame_address(0), end = lo + 0x1000;
	char line[400];
	int n = sceClibSnprintf(line, sizeof(line), "[rate] %s stack:", tag), k = 0;
	for (unsigned a = (lo + 3) & ~3u; a + 4 <= end && k < 24; a += 4) {
		unsigned w = *(const unsigned *)a;
		if (!(w & 1)) continue;
		unsigned off = (w & ~1u) - (unsigned)g_seg0;
		if (off < 4 || off >= SEG0_TEXT) continue;
		const unsigned short *h = (const unsigned short *)(g_seg0 + off);
		int bl = (h[-2] & 0xF800) == 0xF000 && (h[-1] & 0xC000) == 0xC000;
		int blx = (h[-1] & 0xFF87) == 0x4780;
		if (!bl && !blx) continue;
		n += sceClibSnprintf(line + n, sizeof(line) - n, " +%x", off);
		k++;
	}
	log_printf("%s", line);
}
/* 0x295d76: top of the rating chain seen so far (a virtual method, so its caller is unknown) */
static tai_hook_ref_t ref_r1; static SceUID hk_r1 = -1;
static int hook_r1(int a0, int a1, int a2, int a3) {
	unsigned lr = (unsigned)__builtin_return_address(0);
	log_printf("[rate] L1(%08x, %08x, %08x, %08x) from +%x on thread %08x", a0, a1, a2, a3, lr - (unsigned)g_seg0, sceKernelGetThreadId());
	rate_backtrace("L1");
	int r = TAI_CONTINUE(int, ref_r1, a0, a1, a2, a3);
	log_printf("[rate] L1 -> %d", r);
	return r;
}
/* 0x0be182: sets up cache0:pdl_cache.mp4 and the download */
static int hook_d_open(int a0, int a1, int a2, int a3) {
	log_printf("[pdl] download setup entered");
	int r = TAI_CONTINUE(int, ref_d_open, a0, a1, a2, a3);
	log_printf("[pdl] download setup -> %08x", r);
	return r;
}
static int hook_d_check(void *obj, void *url, unsigned long long *shortfall) {
	int r = TAI_CONTINUE(int, ref_d_check, obj, url, shortfall);
	log_printf("[pdl] HEAD/space check -> %08x, shortfall %llu", r, shortfall ? *shortfall : 0ULL);
	return r;
}
static int hook_d_info(void *file, unsigned char *info) {
	int r = TAI_CONTINUE(int, ref_d_info, file, info);
	log_printf("[pdl] HttpFile info -> %08x, length %lld", r, info && r == 0 ? *(long long *)(info + 8) : -1LL);
	return r;
}
static int hook_d_state(unsigned char *obj) {
	int r = TAI_CONTINUE(int, ref_d_state, obj);
	log_printf("[pdl] quality pick -> ret %08x, state %d, code %08x", r, *(int *)(obj + 0x40), *(unsigned *)(obj + 0x44));
	return r;
}
static void install_diag_hooks(void) {
	tai_module_info_t info;
	info.size = sizeof(info);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &info) < 0) return;
	/* only for the build these offsets come from: compare each function's first 6 bytes
	 * (push + sub sp; the movw after them holds a relocated address).
	 * Segment 0 starts 0x36b17c bytes before the import table in that build. */
	static const struct { unsigned off; unsigned char b[8]; } F[5] = {
		{0x2f96d8, {0x2d, 0xe9, 0xf0, 0x4f, 0xd1, 0xb0, 0x4c, 0xf6}},
		{0x0f01aa, {0x2d, 0xe9, 0xf0, 0x43, 0x8b, 0xb0, 0x4c, 0xf6}},
		{0x2f9d68, {0x2d, 0xe9, 0xf0, 0x43, 0x83, 0xb0, 0x4c, 0xf6}},
		{0x0c2e62, {0x2d, 0xe9, 0xf0, 0x41, 0x00, 0x24, 0x0f, 0x1c}},
		{0x0be182, {0x2d, 0xe9, 0xf0, 0x4f, 0xef, 0xb0, 0x4c, 0xf6}},
	};
	SceKernelModuleInfo mi;
	sceClibMemset(&mi, 0, sizeof(mi));
	mi.size = sizeof(mi);
	int gr = sceKernelGetModuleInfo(info.modid, &mi);
	const unsigned char *seg0 = (const unsigned char *)mi.segments[0].vaddr;
	log_printf("[pdl] module info %08x, segment 0 at %p (imports at %p)", gr, seg0, (void *)info.imports_start);
	if (gr < 0 || !seg0) return;
	for (int i = 0; i < 5; i++)
		for (int k = 0; k < 6; k++)
			if (seg0[F[i].off + k] != F[i].b[k]) {
				const unsigned char *p = seg0 + F[i].off;
				log_printf("[pdl] bytes at +%x: %02x%02x%02x%02x%02x%02x%02x%02x, not the 2.30 patch build: no diagnostic hooks", F[i].off,
				           p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
				return;
			}
	hk_d_check = taiHookFunctionOffset(&ref_d_check, info.modid, 0, 0x2f96d8, 1, hook_d_check);
	hk_d_info = taiHookFunctionOffset(&ref_d_info, info.modid, 0, 0x0f01aa, 1, hook_d_info);
	hk_d_state = taiHookFunctionOffset(&ref_d_state, info.modid, 0, 0x2f9d68, 1, hook_d_state);
	hk_d_done = taiHookFunctionOffset(&ref_d_done, info.modid, 0, 0x0c2e62, 1, hook_d_done);
	hk_d_open = taiHookFunctionOffset(&ref_d_open, info.modid, 0, 0x0be182, 1, hook_d_open);
	log_printf("[pdl] diagnostic hooks: %08x %08x %08x %08x %08x", hk_d_check, hk_d_info, hk_d_state, hk_d_done, hk_d_open);
	g_seg0 = seg0;
	static const unsigned char rapi[6] = {0x2d, 0xe9, 0xf0, 0x43, 0x83, 0xb0}, rjob[6] = {0x2d, 0xe9, 0xf0, 0x41, 0x8e, 0xb0};
	int ok = 1;
	for (int k = 0; k < 6; k++) ok &= seg0[0x2947b0 + k] == rapi[k] && seg0[0x294fa8 + k] == rjob[k];
	if (ok) {
		hk_d_rapi = taiHookFunctionOffset(&ref_d_rapi, info.modid, 0, 0x2947b0, 1, hook_d_rapi);
		hk_d_rjob = taiHookFunctionOffset(&ref_d_rjob, info.modid, 0, 0x294fa8, 1, hook_d_rjob);
	}
	/* n = bytes to compare: a movw right after the push holds a relocated address */
	static const struct { unsigned off; int n; unsigned char b[6]; } R[5] = {
		{0x295d76, 6, {0x2d, 0xe9, 0xf0, 0x47, 0x8a, 0xb0}}, {0x295d1e, 2, {0x10, 0xb5}},
		{0x294afc, 6, {0x2d, 0xe9, 0xf0, 0x43, 0x87, 0xb0}}, {0x2960d0, 6, {0x10, 0xb5, 0x82, 0xb0, 0x04, 0x9c}},
		{0x2957f0, 6, {0x2d, 0xe9, 0xb0, 0x4f, 0x88, 0xb0}},
	};
	for (int i = 0; i < 5; i++) for (int k = 0; k < R[i].n; k++) ok &= seg0[R[i].off + k] == R[i].b[k];
	if (ok) {
		hk_r1 = taiHookFunctionOffset(&ref_r1, info.modid, 0, R[0].off, 1, hook_r1);
		hk_r2 = taiHookFunctionOffset(&ref_r2, info.modid, 0, R[1].off, 1, hook_r2);
		hk_r3 = taiHookFunctionOffset(&ref_r3, info.modid, 0, R[2].off, 1, hook_r3);
		hk_r4 = taiHookFunctionOffset(&ref_r4, info.modid, 0, R[3].off, 1, hook_r4);
		hk_r5 = taiHookFunctionOffset(&ref_r5, info.modid, 0, R[4].off, 1, hook_r5);
	}
	log_printf("[rate] diagnostic hooks: %08x %08x | %08x %08x %08x %08x %08x", hk_d_rapi, hk_d_rjob, hk_r1, hk_r2, hk_r3, hk_r4, hk_r5);
}

/* More TLS connections: the app gives SceSsl a 320 KB pool, which holds about three
 * connections next to its own. 128 KB more lets the core fetch a long video's
 * fragment headers 5 at a time (loading a 40-minute video took ~17 s). */
static tai_hook_ref_t ref_sslinit;
static SceUID hk_sslinit = -1;
static int hook_sceSslInit(SceSize pool) {
	SceSize want = pool + (SceSize)g_ssl_extra_kb * 1024;
	int r = TAI_CONTINUE(int, ref_sslinit, want);
	if (r < 0 && want != pool) { log_printf("[ssl] init with %u KB failed (%08x), keeping %u KB", (unsigned)(want >> 10), r, (unsigned)(pool >> 10)); return TAI_CONTINUE(int, ref_sslinit, pool); }
	log_printf("[ssl] pool %u KB (app asked for %u KB) -> %08x", (unsigned)(want >> 10), (unsigned)(pool >> 10), r);
	if (r >= 0) ytc_cfg.net_conns = g_ssl_extra_kb >= 192 ? 5 : g_ssl_extra_kb >= 96 ? 4 : 3;
	return r;
}

static void install_http_hooks(void) {
	if (hk_sslinit < 0 && g_ssl_extra_kb > 0)
		hk_sslinit = taiHookFunctionImport(&ref_sslinit, TAI_MAIN_MODULE, 0xCAF5F2E9, 0x3C733316, hook_sceSslInit);
	try_hook(&hk_conn_url, &ref_conn_url, NID_sceHttpCreateConnectionWithURL, hook_sceHttpCreateConnectionWithURL, "sceHttpCreateConnectionWithURL");
	try_hook(&hk_req_url, &ref_req_url, NID_sceHttpCreateRequestWithURL, hook_sceHttpCreateRequestWithURL, "sceHttpCreateRequestWithURL");
	try_hook(&hk_conn, &ref_conn, NID_sceHttpCreateConnection, hook_sceHttpCreateConnection, "sceHttpCreateConnection");
	if (g_log || g_core) { /* needed for virtual requests; otherwise diagnostics only */
		try_hook(&hk_status, &ref_status, 0x27071691, hook_sceHttpGetStatusCode, "sceHttpGetStatusCode");
		try_hook(&hk_send, &ref_send, 0x9CA58B99, hook_sceHttpSendRequest, "sceHttpSendRequest");
	}
	install_vhttp_hooks();
	try_hook(&hk_requrl2, &ref_requrl2, 0x1B6B7983, hook_sceHttpCreateRequestWithURL2, "sceHttpCreateRequestWithURL2");
}

static void release_http_hooks(void) {
	if (hk_conn_url >= 0) { taiHookRelease(hk_conn_url, ref_conn_url); hk_conn_url = -1; }
	if (hk_req_url >= 0) { taiHookRelease(hk_req_url, ref_req_url); hk_req_url = -1; }
	if (hk_conn >= 0) { taiHookRelease(hk_conn, ref_conn); hk_conn = -1; }
	if (hk_status >= 0) { taiHookRelease(hk_status, ref_status); hk_status = -1; }
	if (hk_send >= 0) { taiHookRelease(hk_send, ref_send); hk_send = -1; }
	release_vhttp_hooks();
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
	g_main_tid = sceKernelGetThreadId();
	(void)args; (void)argp;

	tai_module_info_t info;
	info.size = sizeof(info);
	if (taiGetModuleInfo(TAI_MAIN_MODULE, &info) < 0) return SCE_KERNEL_START_NO_RESIDENT;
	if (sceClibStrncmp(info.name, APP_MODULE_NAME, sizeof(info.name)) != 0) return SCE_KERNEL_START_NO_RESIDENT;

	load_config();
	parse_server();
	log_printf("YTRevive 2.0.6 loaded%s%s", g_server[0] ? ", server=" : "", g_server);

	/* The core's heap and router thread are set up on the first request it
	 * handles, not here: at this point the app hasn't made its own allocations
	 * yet, and taking memory now can make them fail (1.5.0 crashed at boot). */
	if (g_log) { dump_http_imports(); install_diag_hooks(); }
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
	if (hk_memblock >= 0) taiHookRelease(hk_memblock, ref_memblock);
	if (hk_sslinit >= 0) taiHookRelease(hk_sslinit, ref_sslinit);
	if (hk_d_check >= 0) taiHookRelease(hk_d_check, ref_d_check);
	if (hk_d_info >= 0) taiHookRelease(hk_d_info, ref_d_info);
	if (hk_d_state >= 0) taiHookRelease(hk_d_state, ref_d_state);
	if (hk_d_done >= 0) taiHookRelease(hk_d_done, ref_d_done);
	if (hk_d_open >= 0) taiHookRelease(hk_d_open, ref_d_open);
	if (hk_d_rapi >= 0) taiHookRelease(hk_d_rapi, ref_d_rapi);
	if (hk_d_rjob >= 0) taiHookRelease(hk_d_rjob, ref_d_rjob);
	if (hk_r1 >= 0) taiHookRelease(hk_r1, ref_r1);
	if (hk_r2 >= 0) taiHookRelease(hk_r2, ref_r2);
	if (hk_r3 >= 0) taiHookRelease(hk_r3, ref_r3);
	if (hk_r4 >= 0) taiHookRelease(hk_r4, ref_r4);
	if (hk_r5 >= 0) taiHookRelease(hk_r5, ref_r5);
	(void)args; (void)argp;
	release_http_hooks();
	release_cache_hooks();
	if (hk_browser >= 0) taiHookRelease(hk_browser, ref_browser);
	if (hk_sm_load >= 0) taiHookRelease(hk_sm_load, ref_sm_load);
	if (hk_sm_unload >= 0) taiHookRelease(hk_sm_unload, ref_sm_unload);
	return SCE_KERNEL_STOP_SUCCESS;
}
