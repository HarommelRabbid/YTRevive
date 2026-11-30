/* Vita implementation of the YTRevive core's platform API (core/ytc.h):
 * heap on a memblock (mspace), SceHttp through its exports (so none of the
 * app's hooked imports are involved), keep-alive connection reuse, worker
 * threads and lightweight mutexes. */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include "../../core/ytc.h"
#include "vita_platform.h"
#include <string.h>

int taiGetModuleExportFunc(const char *modname, unsigned int libnid, unsigned int funcnid, unsigned int *func);
void ytr_log(const char *msg);  /* main.c */

/* ------------------------------------------------------------------ heap */
static SceClibMspace g_ms;
static SceUID g_heap_mb = -1;
static int g_heap_size;
static SceKernelLwMutexWork g_heap_mu __attribute__((aligned(8)));
static SceKernelLwMutexWork g_core_mu __attribute__((aligned(8)));

void vp_log_free_memory(const char *when) {
	SceKernelFreeMemorySizeInfo fm;
	sceClibMemset(&fm, 0, sizeof(fm));
	fm.size = sizeof(fm);
	if (sceKernelGetFreeMemorySize(&fm) < 0) return;
	char m[160];
	sceClibSnprintf(m, sizeof(m), "[mem] %s: free main %d KB, cdram %d KB, phycont %d KB", when, fm.size_user >> 10, fm.size_cdram >> 10,
	                fm.size_phycont >> 10);
	ytr_log(m);
}

static int free_kb(int kind) {
	SceKernelFreeMemorySizeInfo fm;
	sceClibMemset(&fm, 0, sizeof(fm));
	fm.size = sizeof(fm);
	if (sceKernelGetFreeMemorySize(&fm) < 0) return -1;
	return (kind == 2 ? fm.size_phycont : kind == 1 ? fm.size_cdram : fm.size_user) >> 10;
}

/* Memory the app's video player still needs when playback starts (from logs with
 * log=1): the decoder takes ~3.7 MB of main memory and ~7 MB of phycont
 * (SceVideoCtlVideoCore*). Whatever the plugin takes must leave that free. */
#define RESERVE_MB 8

/* kind: 0 = main memory (the app's own budget), 1 = cdram, 2 = phycont, 3 = auto (phycont, else main) */
int vp_init(int heap_mb, int kind) {
	static const unsigned int TYPES[3] = {SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
	                                      SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW};
	static const char *const NAMES[3] = {"main", "cdram", "phycont"};
	if (kind < 0 || kind > 3) kind = 3;
	vp_log_free_memory("before the plugin heap");
	int kinds[2], nk = 0;
	if (kind == 3) { kinds[nk++] = 2; kinds[nk++] = 0; }
	else { kinds[nk++] = kind; if (kind) kinds[nk++] = 0; }
	for (int i = 0; i < nk && g_heap_mb < 0; i++) {
		int k = kinds[i];
		int avail = free_kb(k);
		int mb = heap_mb;
		if (avail >= 0 && (avail >> 10) - RESERVE_MB < mb) mb = (avail >> 10) - RESERVE_MB;
		for (; mb >= 4 && g_heap_mb < 0; mb -= 1) {
			g_heap_mb = sceKernelAllocMemBlock("ytr_heap", TYPES[k], mb << 20, NULL);
			if (g_heap_mb >= 0) { g_heap_size = mb << 20; kind = k; }
		}
		if (g_heap_mb < 0) {
			char m[120];
			sceClibSnprintf(m, sizeof(m), "[mem] no room for a heap in %s memory (%d KB free, %d MB kept for the video player)", NAMES[k],
			                avail, RESERVE_MB);
			ytr_log(m);
		}
	}
	if (g_heap_mb < 0) return g_heap_mb;
	{
		char m[80];
		sceClibSnprintf(m, sizeof(m), "[mem] plugin heap: %d MB of %s memory", g_heap_size >> 20, NAMES[kind < 3 ? kind : 0]);
		ytr_log(m);
	}
	vp_log_free_memory("after the plugin heap");
	void *base = 0;
	sceKernelGetMemBlockBase(g_heap_mb, &base);
	g_ms = sceClibMspaceCreate(base, g_heap_size);
	if (!g_ms) return -1;
	sceKernelCreateLwMutex(&g_heap_mu, "ytr_heap", 0, 0, NULL);
	sceKernelCreateLwMutex(&g_core_mu, "ytr_core", 2 /* recursive */, 0, NULL);
	return g_heap_size >> 20;
}

void *ytc_malloc(size_t n) {
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	void *p = sceClibMspaceMalloc(g_ms, n ? n : 1);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
	if (!p) ytr_log("[core] out of memory");
	return p;
}
void *ytc_realloc(void *p, size_t n) {
	if (!p) return ytc_malloc(n);
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	void *q = sceClibMspaceRealloc(g_ms, p, n ? n : 1);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
	if (!q) ytr_log("[core] out of memory (realloc)");
	return q;
}
void ytc_free(void *p) {
	if (!p) return;
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	sceClibMspaceFree(g_ms, p);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
}
/* cJSON's default allocator references these (the core installs ytc_* hooks anyway) */
void *malloc(size_t n) { return ytc_malloc(n); }
void *realloc(void *p, size_t n) { return ytc_realloc(p, n); }
void free(void *p) { ytc_free(p); }

long long ytc_now(void) { return (long long)sceKernelLibcTime(NULL); }
void ytc_log(const char *m) { ytr_log(m); }
void ytc_lock(void) { sceKernelLockLwMutex(&g_core_mu, 1, NULL); }
void ytc_unlock(void) { sceKernelUnlockLwMutex(&g_core_mu, 1); }

/* separate mutexes; the work area lives in the heap (user memory, 8-byte aligned) */
void *ytc_mutex_new(void) {
	SceKernelLwMutexWork *w = ytc_malloc(sizeof(SceKernelLwMutexWork)); /* mspace allocations are 8-byte aligned */
	if (!w) return 0;
	if (sceKernelCreateLwMutex(w, "ytr_mu", 0, 0, NULL) < 0) { ytc_free(w); return 0; }
	return w;
}
void ytc_mutex_lock(void *m) { if (m) sceKernelLockLwMutex((SceKernelLwMutexWork *)m, 1, NULL); }
void ytc_mutex_unlock(void *m) { if (m) sceKernelUnlockLwMutex((SceKernelLwMutexWork *)m, 1); }
void ytc_mutex_free(void *m) { if (m) { sceKernelDeleteLwMutex((SceKernelLwMutexWork *)m); ytc_free(m); } }

/* ------------------------------------------------------------------ threads */
typedef struct { ytc_job_fn fn; void **args; int n; volatile int next; } pool;

static int pool_worker(SceSize argc, void *argp) {
	pool *p = *(pool **)argp;
	for (;;) {
		int i = __atomic_fetch_add(&p->next, 1, __ATOMIC_SEQ_CST);
		if (i >= p->n) break;
		p->fn(p->args[i]);
	}
	return 0;
}

void ytc_parallel(ytc_job_fn fn, void **args, int n, int workers) {
	pool p = {fn, args, n, 0};
	pool *pp = &p;
	SceUID th[8];
	int started = 0;
	if (workers > 8) workers = 8;
	if (workers > n) workers = n;
	for (int i = 0; i < workers; i++) {
		SceUID t = sceKernelCreateThread("ytr_worker", pool_worker, 0x10000100, 0x10000, 0, 0, NULL);
		if (t < 0) break;
		if (sceKernelStartThread(t, sizeof(pp), &pp) < 0) { sceKernelDeleteThread(t); break; }
		th[started++] = t;
	}
	if (!started) pool_worker(sizeof(pp), &pp); /* no threads available: do it here */
	for (int i = 0; i < started; i++) {
		sceKernelWaitThreadEnd(th[i], NULL, NULL);
		sceKernelDeleteThread(th[i]);
	}
}

/* ------------------------------------------------------------------ http */
typedef int (*f_tmpl)(const char *, int, int);
typedef int (*f_conn)(int, const char *, int);
typedef int (*f_req)(int, int, const char *, unsigned long long);
typedef int (*f_hdr)(int, const char *, const char *, unsigned int);
typedef int (*f_send)(int, const void *, unsigned int);
typedef int (*f_status)(int, int *);
typedef int (*f_read)(int, void *, unsigned int);
typedef int (*f_del)(int);
typedef int (*f_flags)(unsigned int);
typedef int (*f_timeout)(int, unsigned int);
typedef int (*f_gzip)(int, int);
typedef int (*f_redirect)(int, int);

static struct {
	f_tmpl tmpl; f_conn conn; f_req req; f_hdr hdr; f_send send; f_status status; f_read read;
	f_del del_req, del_conn; f_flags https_disable; f_timeout t_conn, t_recv, t_send, t_resolve; f_gzip gzip; f_redirect redirect;
} H;
static int g_http_ready, g_tmpl = -1, g_gzip_ok = 1;

#define NID_LIB_SCEHTTP 0xE8F15CDE
static int http_resolve(void) {
	struct { void *dst; unsigned int nid; } t[] = {
		{&H.tmpl, 0x62241DAB}, {&H.conn, 0xC616C200}, {&H.req, 0xBD5DA1D0}, {&H.hdr, 0x7B51B122},
		{&H.send, 0x9CA58B99}, {&H.status, 0x27071691}, {&H.read, 0x7EDE3979}, {&H.del_req, 0x3D3D29AD},
		{&H.del_conn, 0xF0F65C15}, {&H.https_disable, 0xC6D60403}, {&H.t_conn, 0x237CA86E},
		{&H.t_recv, 0x94BF196E}, {&H.t_send, 0x8AE3F008}, {&H.t_resolve, 0x8455B5B3}, {&H.gzip, 0x7295C704},
		{&H.redirect, 0x34891C3F},
	};
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		unsigned int f = 0;
		if (taiGetModuleExportFunc("SceLibHttp", NID_LIB_SCEHTTP, t[i].nid, &f) < 0 || !f) return -1;
		*(unsigned int *)t[i].dst = f;
	}
	return 0;
}

static int http_ready(void) {
	if (g_http_ready) return 1;
	ytc_lock();
	if (!g_http_ready && http_resolve() == 0) {
		g_tmpl = H.tmpl("Mozilla/5.0", 2 /* HTTP/1.1 */, 1);
		if (g_tmpl >= 0) {
			H.t_resolve(g_tmpl, 10 * 1000 * 1000);
			H.t_conn(g_tmpl, 10 * 1000 * 1000);
			H.t_recv(g_tmpl, 20 * 1000 * 1000);
			H.t_send(g_tmpl, 20 * 1000 * 1000);
			H.https_disable(1 /* SCE_HTTPS_FLAG_SERVER_VERIFY */);
			H.redirect(g_tmpl, 1); /* googlevideo answers range requests with 302 */
			g_http_ready = 1;
		}
	}
	ytc_unlock();
	return g_http_ready;
}

/* keep-alive connections, one per (slot, host); a TLS handshake costs ~0.5 s on the Vita */
#define CONN_SLOTS 8
static struct { char origin[96]; int conn; int busy; long long last; } g_cs[CONN_SLOTS];

static void origin_of(const char *url, char *out, int max) {
	const char *p = url;
	int slashes = 0, i = 0;
	for (; *p && i < max - 1; p++) {
		if (*p == '/' && ++slashes == 3) break;
		out[i++] = *p;
	}
	out[i] = 0;
}

/* returns slot index (or -1 for a temporary connection in *conn) */
static int conn_acquire(const char *url, int *conn, int fresh, int *reused) {
	char origin[96];
	origin_of(url, origin, sizeof(origin));
	long long now = ytc_now();
	int slot = -1;
	ytc_lock();
	if (!fresh)
		for (int i = 0; i < CONN_SLOTS; i++)
			if (!g_cs[i].busy && g_cs[i].conn > 0 && now - g_cs[i].last < 50 && !strcmp(g_cs[i].origin, origin)) { slot = i; break; }
	if (slot < 0) {
		for (int i = 0; i < CONN_SLOTS; i++)
			if (!g_cs[i].busy && (slot < 0 || g_cs[i].conn <= 0 || g_cs[i].last < g_cs[slot].last)) slot = i;
		if (slot >= 0) {
			if (g_cs[slot].conn > 0) H.del_conn(g_cs[slot].conn);
			g_cs[slot].conn = 0;
		}
	}
	if (slot >= 0) g_cs[slot].busy = 1;
	ytc_unlock();
	*reused = 0;
	if (slot >= 0 && g_cs[slot].conn > 0) { *conn = g_cs[slot].conn; *reused = 1; return slot; }
	int c = H.conn(g_tmpl, url, 1);
	*conn = c;
	if (slot >= 0) {
		if (c > 0) { g_cs[slot].conn = c; strcpy(g_cs[slot].origin, origin); }
		else g_cs[slot].busy = 0;
		if (c <= 0) slot = -1;
	}
	return slot;
}

static void conn_release(int slot, int conn, int broken) {
	if (slot < 0) { if (conn > 0) H.del_conn(conn); return; }
	ytc_lock();
	if (broken) { H.del_conn(g_cs[slot].conn); g_cs[slot].conn = 0; }
	g_cs[slot].last = ytc_now();
	g_cs[slot].busy = 0;
	ytc_unlock();
}

static int http_once(const char *method, const char *url, const ytc_header *hdrs, int nhdrs, const char *body, int body_len,
                     int *status, char **out, int *out_len, int fresh, int *reused) {
	int conn = 0;
	int slot = conn_acquire(url, &conn, fresh, reused);
	if (conn <= 0) return conn ? conn : -1;
	int m = !strcmp(method, "POST") ? 1 : !strcmp(method, "HEAD") ? 2 : 0;
	int req = H.req(conn, m, url, (unsigned long long)(body ? body_len : 0));
	if (req < 0) { conn_release(slot, conn, 1); return req; }
	for (int i = 0; i < nhdrs; i++) H.hdr(req, hdrs[i].name, hdrs[i].value, 0 /* overwrite */);
	if (g_gzip_ok) H.gzip(req, 1);
	int r = H.send(req, body, body ? body_len : 0);
	if (r < 0) { H.del_req(req); conn_release(slot, conn, 1); return r; }
	H.status(req, status);
	int cap = 64 * 1024, len = 0;
	char *b = ytc_malloc(cap);
	while (b) {
		if (cap - len < 16 * 1024) {
			char *nb = ytc_realloc(b, cap * 2);
			if (!nb) { ytc_free(b); b = 0; break; }
			b = nb;
			cap *= 2;
		}
		int n = H.read(req, b + len, cap - len - 1);
		if (n <= 0) { if (n < 0) r = n; break; }
		len += n;
	}
	H.del_req(req);
	conn_release(slot, conn, r < 0);
	if (!b) return -2;
	if (r < 0) { ytc_free(b); return r; }
	b[len] = 0;
	*out = b;
	*out_len = len;
	return 0;
}

int ytc_http(const char *method, const char *url, const ytc_header *hdrs, int nhdrs,
             const char *body, int body_len, int *status, char **out, int *out_len) {
	*out = 0;
	*out_len = 0;
	*status = 0;
	if (!http_ready()) { ytr_log("[core] SceHttp not available"); return -1; }
	int reused = 0;
	int r = http_once(method, url, hdrs, nhdrs, body, body_len, status, out, out_len, 0, &reused);
	if (r < 0) {
		/* stale keep-alive socket, or the app turned server verification back on */
		char m[160];
		sceClibSnprintf(m, sizeof(m), "[core] http %08x (%s), retrying: %.100s", r, reused ? "reused" : "new", url);
		ytr_log(m);
		H.https_disable(1);
		r = http_once(method, url, hdrs, nhdrs, body, body_len, status, out, out_len, 1, &reused);
	}
	if (r == 0 && g_gzip_ok && *out_len > 2 && (unsigned char)(*out)[0] == 0x1f && (unsigned char)(*out)[1] == 0x8b) {
		/* SceHttp did not inflate: stop asking for gzip */
		ytr_log("[core] gzip not decoded by SceHttp, disabling");
		g_gzip_ok = 0;
		ytc_free(*out);
		r = http_once(method, url, hdrs, nhdrs, body, body_len, status, out, out_len, 0, &reused);
	}
	return r;
}

/* ------------------------------------------------------------------ router thread */
/* The core needs a deep stack (JSON trees, nested parsers); the app's HTTP
 * threads are not ours to size, so requests run here and the caller waits. */
static SceUID g_job_sema = -1, g_done_sema = -1, g_router = -1;
static SceKernelLwMutexWork g_router_mu __attribute__((aligned(8)));
static struct { const char *method, *url, *auth, *range, *body; int body_len; ytc_response *resp; } g_job;

static int router_main(SceSize argc, void *argp) {
	for (;;) {
		if (sceKernelWaitSema(g_job_sema, 1, NULL) < 0) break;
		if (!g_job.resp) break;
		ytc_handle(g_job.method, g_job.url, g_job.auth, g_job.range, g_job.body, g_job.body_len, g_job.resp);
		sceKernelSignalSema(g_done_sema, 1);
	}
	return 0;
}

int vp_start_router(void) {
	sceKernelCreateLwMutex(&g_router_mu, "ytr_router", 0, 0, NULL);
	g_job_sema = sceKernelCreateSema("ytr_job", 0, 0, 1, NULL);
	g_done_sema = sceKernelCreateSema("ytr_done", 0, 0, 1, NULL);
	g_router = sceKernelCreateThread("ytr_router", router_main, 0x10000100, 0x40000, 0, 0, NULL);
	if (g_router < 0) return g_router;
	return sceKernelStartThread(g_router, 0, NULL);
}

void vp_handle(const char *method, const char *url, const char *auth, const char *range, const char *body, int body_len,
               ytc_response *resp) {
	sceKernelLockLwMutex(&g_router_mu, 1, NULL);
	g_job.method = method; g_job.url = url; g_job.auth = auth; g_job.range = range; g_job.body = body; g_job.body_len = body_len;
	g_job.resp = resp;
	sceKernelSignalSema(g_job_sema, 1);
	sceKernelWaitSema(g_done_sema, 1, NULL);
	sceKernelUnlockLwMutex(&g_router_mu, 1);
}

/* ------------------------------------------------------------------ media thread */
/* The player's ReadData calls block on googlevideo; they run here, not on the app's thread. */
static SceUID g_mjob_sema = -1, g_mdone_sema = -1, g_mthread = -1;
static SceKernelLwMutexWork g_media_mu __attribute__((aligned(8)));
static struct { ytc_media *m; long long off; char *dst; int n, result; } g_mjob;

static int media_main(SceSize argc, void *argp) {
	for (;;) {
		if (sceKernelWaitSema(g_mjob_sema, 1, NULL) < 0) break;
		g_mjob.result = ytc_media_read(g_mjob.m, g_mjob.off, g_mjob.dst, g_mjob.n);
		sceKernelSignalSema(g_mdone_sema, 1);
	}
	return 0;
}

int vp_media_read(ytc_media *m, long long off, char *dst, int n) {
	if (g_mthread < 0) {
		ytc_lock();
		if (g_mthread < 0) {
			sceKernelCreateLwMutex(&g_media_mu, "ytr_media", 0, 0, NULL);
			g_mjob_sema = sceKernelCreateSema("ytr_mjob", 0, 0, 1, NULL);
			g_mdone_sema = sceKernelCreateSema("ytr_mdone", 0, 0, 1, NULL);
			SceUID t = sceKernelCreateThread("ytr_media", media_main, 0x10000100, 0x20000, 0, 0, NULL);
			if (t >= 0 && sceKernelStartThread(t, 0, NULL) >= 0) g_mthread = t;
		}
		ytc_unlock();
		if (g_mthread < 0) return -1;
	}
	sceKernelLockLwMutex(&g_media_mu, 1, NULL);
	g_mjob.m = m; g_mjob.off = off; g_mjob.dst = dst; g_mjob.n = n;
	sceKernelSignalSema(g_mjob_sema, 1);
	sceKernelWaitSema(g_mdone_sema, 1, NULL);
	int r = g_mjob.result;
	sceKernelUnlockLwMutex(&g_media_mu, 1);
	return r;
}
