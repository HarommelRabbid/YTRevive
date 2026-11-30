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
/* The app's video decoder needs nearly all free memory while a video plays
 * (~8 MB main + all 18 MB phycont for 720p), so the plugin can't keep a fixed
 * heap. Memory is taken in small pieces from main memory and given back as
 * soon as it's unused:
 *   - allocations < 128 KB come from 1 MB arenas (mspace); an arena is freed
 *     when its last allocation is,
 *   - bigger ones get their own memory block, freed with them.
 * Every allocation has an 8-byte header (size + kind), so realloc can copy. */
#define ARENA_SIZE (1024 * 1024)
#define BIG_MIN (128 * 1024)
#define MAX_ARENAS 32
#define TAG_SMALL 0x59545231u /* "YTR1" */
#define TAG_BIG 0x59545232u   /* "YTR2" */

typedef struct { unsigned int size, tag; } ahdr;                    /* 8 bytes, keeps 8-byte alignment */
typedef struct { SceUID uid; char *base; SceClibMspace ms; int live; } arena;
typedef struct { SceUID uid; unsigned int pad; } bighdr;           /* before ahdr for big blocks */

/* two pools: 0 = general, 1 = JSON trees (always freed after each request, so
 * their arenas empty completely instead of being pinned by long-lived data) */
static arena g_ar[2][MAX_ARENAS];
static int g_nar[2];
static long long g_in_use, g_cap = 10LL << 20; /* bytes of memory blocks held, cap from heap_mb */
static int g_heap_ready;
static SceKernelLwMutexWork g_heap_mu __attribute__((aligned(8)));
static SceKernelLwMutexWork g_core_mu __attribute__((aligned(8)));

void vp_log_free_memory(const char *when) {
	SceKernelFreeMemorySizeInfo fm;
	sceClibMemset(&fm, 0, sizeof(fm));
	fm.size = sizeof(fm);
	if (sceKernelGetFreeMemorySize(&fm) < 0) return;
	char m[200];
	sceClibSnprintf(m, sizeof(m), "[mem] %s: free main %d KB, cdram %d KB, phycont %d KB (plugin holds %d KB in %d arenas)", when,
	                fm.size_user >> 10, fm.size_cdram >> 10, fm.size_phycont >> 10, (int)(g_in_use >> 10), g_nar[0] + g_nar[1]);
	ytr_log(m);
}

static SceUID block_alloc(unsigned int size, void **base) {
	if (g_in_use + size > g_cap) return -1;
	SceUID uid = sceKernelAllocMemBlock("ytr_mem", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, size, NULL);
	if (uid < 0) return uid;
	sceKernelGetMemBlockBase(uid, base);
	g_in_use += size;
	return uid;
}
static void block_free(SceUID uid, unsigned int size) {
	sceKernelFreeMemBlock(uid);
	g_in_use -= size;
}

int vp_init(int heap_mb, int kind) {
	(void)kind; /* always main memory now; heap_mem= is ignored */
	if (g_heap_ready) return (int)(g_cap >> 20);
	if (heap_mb >= 2) g_cap = (long long)heap_mb << 20;
	sceKernelCreateLwMutex(&g_heap_mu, "ytr_heap", 0, 0, NULL);
	sceKernelCreateLwMutex(&g_core_mu, "ytr_core", 2 /* recursive */, 0, NULL);
	g_heap_ready = 1;
	char m[96];
	sceClibSnprintf(m, sizeof(m), "[mem] plugin memory on demand, up to %d MB of main memory", (int)(g_cap >> 20));
	ytr_log(m);
	vp_log_free_memory("at start");
	return (int)(g_cap >> 20);
}

static void oom(size_t n) {
	static unsigned int last_ms, quiet;
	unsigned int now = sceKernelGetProcessTimeLow() / 1000;
	if (now - last_ms < 2000 && last_ms) { quiet++; return; } /* at most one line per 2 s */
	last_ms = now;
	if (quiet) { char q[64]; sceClibSnprintf(q, sizeof(q), "[mem] (%u more allocations failed)", quiet); ytr_log(q); quiet = 0; }
	char m[80];
	sceClibSnprintf(m, sizeof(m), "out of memory for %u bytes", (unsigned)n);
	vp_log_free_memory(m);
}

static void *alloc_locked(int pool, size_t n) {
	if (n >= BIG_MIN) {
		unsigned int total = (unsigned int)((n + sizeof(bighdr) + sizeof(ahdr) + 0xFFF) & ~0xFFFu);
		void *base = 0;
		SceUID uid = block_alloc(total, &base);
		if (uid < 0) return 0;
		bighdr *bh = (bighdr *)base;
		bh->uid = uid;
		bh->pad = total;
		ahdr *h = (ahdr *)(bh + 1);
		h->size = (unsigned int)n;
		h->tag = TAG_BIG;
		return h + 1;
	}
	size_t need = n + sizeof(ahdr);
	for (int pass = 0; pass < 2; pass++) {
		arena *ar = g_ar[pool];
		for (int i = 0; i < g_nar[pool]; i++) {
			ahdr *h = (ahdr *)sceClibMspaceMalloc(ar[i].ms, need);
			if (h) {
				ar[i].live++;
				h->size = (unsigned int)n;
				h->tag = TAG_SMALL;
				return h + 1;
			}
		}
		if (pass || g_nar[pool] >= MAX_ARENAS) break;
		void *base = 0;
		SceUID uid = block_alloc(ARENA_SIZE, &base);
		if (uid < 0) break;
		SceClibMspace ms = sceClibMspaceCreate(base, ARENA_SIZE);
		if (!ms) { block_free(uid, ARENA_SIZE); break; }
		arena *na = &g_ar[pool][g_nar[pool]++];
		na->uid = uid; na->base = base; na->ms = ms; na->live = 0;
	}
	return 0;
}

static void free_locked(void *p) {
	ahdr *h = (ahdr *)p - 1;
	if (h->tag == TAG_BIG) {
		bighdr *bh = (bighdr *)h - 1;
		h->tag = 0;
		block_free(bh->uid, bh->pad);
		return;
	}
	for (int pool = 0; pool < 2; pool++) {
		arena *ar = g_ar[pool];
		for (int i = 0; i < g_nar[pool]; i++) {
			if ((char *)h >= ar[i].base && (char *)h < ar[i].base + ARENA_SIZE) {
				h->tag = 0;
				sceClibMspaceFree(ar[i].ms, h);
				if (--ar[i].live == 0) { /* give the arena back */
					sceClibMspaceDestroy(ar[i].ms);
					block_free(ar[i].uid, ARENA_SIZE);
					ar[i] = ar[--g_nar[pool]];
				}
				return;
			}
		}
	}
	ytr_log("[mem] free of an unknown pointer ignored");
}

static void *pool_malloc(int pool, size_t n) {
	if (!n) n = 1;
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	void *p = alloc_locked(pool, n);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
	if (!p) oom(n);
	return p;
}
void *ytc_json_malloc(size_t n) { return pool_malloc(1, n); }

void *ytc_malloc(size_t n) {
	if (!n) n = 1;
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	void *p = alloc_locked(0, n);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
	if (!p) oom(n);
	return p;
}
void ytc_free(void *p) {
	if (!p) return;
	sceKernelLockLwMutex(&g_heap_mu, 1, NULL);
	free_locked(p);
	sceKernelUnlockLwMutex(&g_heap_mu, 1);
}
void *ytc_realloc(void *p, size_t n) {
	if (!p) return ytc_malloc(n);
	if (!n) n = 1;
	ahdr *h = (ahdr *)p - 1;
	if (h->size >= n && (h->tag == TAG_SMALL || n >= BIG_MIN / 2)) { return p; } /* shrinking: keep it */
	void *q = ytc_malloc(n);
	if (!q) return 0;
	sceClibMemcpy(q, p, h->size < n ? h->size : n);
	ytc_free(p);
	return q;
}
/* cJSON's default allocator references these (the core installs ytc_* hooks anyway) */
void *malloc(size_t n) { return ytc_malloc(n); }
void *realloc(void *p, size_t n) { return ytc_realloc(p, n); }
void free(void *p) { ytc_free(p); }

long long ytc_now(void) { return (long long)sceKernelLibcTime(NULL); }
void ytc_log(const char *m) { ytr_log(m); }
void ytc_lock(void) { sceKernelLockLwMutex(&g_core_mu, 1, NULL); }
void ytc_unlock(void) { sceKernelUnlockLwMutex(&g_core_mu, 1); }

/* ------------------------------------------------------------------ scratch files */
#include <psp2/io/fcntl.h>
static void scratch_path(char *out, int max, const char *name) { sceClibSnprintf(out, max, "ux0:data/ytrevive/%s", name); }
int ytc_file_write(const char *name, const void *data, int n) {
	char path[96];
	scratch_path(path, sizeof(path), name);
	SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd < 0) return fd;
	int w = sceIoWrite(fd, data, n);
	sceIoClose(fd);
	return w == n ? 0 : -1;
}
void ytc_sleep_ms(int ms) { sceKernelDelayThread((unsigned)ms * 1000); }
int ytc_file_append(const char *name, const void *data, int n) {
	char path[96];
	scratch_path(path, sizeof(path), name);
	SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
	if (fd < 0) return fd;
	int w = sceIoWrite(fd, data, n);
	sceIoClose(fd);
	return w == n ? 0 : -1;
}
int ytc_file_read(const char *name, long long off, void *dst, int n) {
	char path[96];
	scratch_path(path, sizeof(path), name);
	SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) return fd;
	int r = sceIoPread(fd, dst, n, off);
	sceIoClose(fd);
	return r;
}

/* separate mutexes; the work area lives in the heap (user memory, 8-byte aligned) */
void *ytc_mutex_new(void) {
	SceKernelLwMutexWork *w = ytc_malloc(sizeof(SceKernelLwMutexWork)); /* allocations are 8-byte aligned */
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

/* Keep-alive connections. TLS memory comes from the SceSsl pool the app sized
 * at start-up, shared with the app: more than a few open TLS connections fail
 * with SCE_SSL_ERROR_OUT_OF_MEMORY (0x80435022) / SCE_HTTP_ERROR_SSL (0x80431075).
 * So: at most CONN_SLOTS connections, idle ones included; a request waits for
 * a free slot; idle connections are closed after IDLE_MS. */
#define CONN_MAX 6
#define CONN_SLOTS (ytc_cfg.net_conns > 0 && ytc_cfg.net_conns <= CONN_MAX ? ytc_cfg.net_conns : 3)
#define IDLE_MS 3000
static struct { char origin[96]; int conn; int busy; unsigned int last_ms; } g_cs[CONN_MAX];
/* While the app downloads a video, the last free connection is kept for the media
 * thread: feed requests and their metadata lookups queued in front of the video's
 * reads and the player ran dry. */
volatile int g_media_streams;
/* Reused TLS keep-alive connections kept failing (0x80431075), one retry each: a
 * long video's 344 fragment headers took 63 s. After the first such failure every
 * request gets a fresh connection. */
static volatile int g_no_reuse;
static volatile SceUID g_media_tid = -1;

static unsigned int ms_now(void) { return sceKernelGetProcessTimeLow() / 1000; }

static void origin_of(const char *url, char *out, int max) {
	const char *p = url;
	int slashes = 0, i = 0;
	for (; *p && i < max - 1; p++) {
		if (*p == '/' && ++slashes == 3) break;
		out[i++] = *p;
	}
	out[i] = 0;
}

/* closes idle connections (all of them, or only those idle for IDLE_MS); call with ytc_lock held */
static void close_idle_locked(int all) {
	unsigned int now = ms_now();
	for (int i = 0; i < CONN_SLOTS; i++)
		if (!g_cs[i].busy && g_cs[i].conn > 0 && (all || now - g_cs[i].last_ms > IDLE_MS)) {
			H.del_conn(g_cs[i].conn);
			g_cs[i].conn = 0;
		}
}

/* returns the slot index (always one: waits for a free slot) */
static int conn_acquire(const char *url, int *conn, int fresh, int *reused) {
	char origin[96];
	origin_of(url, origin, sizeof(origin));
	int slot = -1;
	int media = sceKernelGetThreadId() == g_media_tid;
	for (int waited = 0;; waited++) {
		ytc_lock();
		close_idle_locked(0);
		if (!media && g_media_streams > 0) {
			int busy = 0;
			for (int i = 0; i < CONN_SLOTS; i++) busy += g_cs[i].busy;
			if (busy >= CONN_SLOTS - 1) { ytc_unlock(); sceKernelDelayThread(20 * 1000); continue; }
		}
		if (!fresh)
			for (int i = 0; i < CONN_SLOTS; i++)
				if (!g_cs[i].busy && g_cs[i].conn > 0 && !strcmp(g_cs[i].origin, origin)) { slot = i; break; }
		if (slot < 0) {
			for (int i = 0; i < CONN_SLOTS; i++) /* prefer an empty slot, else the longest idle one */
				if (!g_cs[i].busy && (slot < 0 || g_cs[i].conn <= 0 || (g_cs[slot].conn > 0 && g_cs[i].last_ms < g_cs[slot].last_ms))) slot = i;
			if (slot >= 0 && g_cs[slot].conn > 0) { H.del_conn(g_cs[slot].conn); g_cs[slot].conn = 0; }
		}
		if (slot >= 0) g_cs[slot].busy = 1;
		ytc_unlock();
		if (slot >= 0) break;
		sceKernelDelayThread(20 * 1000); /* all slots busy */
	}
	*reused = 0;
	if (g_cs[slot].conn > 0) { *conn = g_cs[slot].conn; *reused = 1; return slot; }
	int c = H.conn(g_tmpl, url, 1);
	*conn = c;
	if (c > 0) { g_cs[slot].conn = c; strcpy(g_cs[slot].origin, origin); }
	return slot;
}

static void conn_release(int slot, int conn, int broken) {
	(void)conn;
	ytc_lock();
	if (broken && g_cs[slot].conn > 0) { H.del_conn(g_cs[slot].conn); g_cs[slot].conn = 0; }
	g_cs[slot].last_ms = ms_now();
	g_cs[slot].busy = 0;
	ytc_unlock();
}

static int http_once(const char *method, const char *url, const ytc_header *hdrs, int nhdrs, const char *body, int body_len,
                     int *status, char **out, int *out_len, int fresh, int *reused) {
	int conn = 0;
	int slot = conn_acquire(url, &conn, fresh || g_no_reuse, reused);
	if (conn <= 0) { conn_release(slot, 0, 1); return conn ? conn : -1; }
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
		if (reused && !g_no_reuse && r == (int)0x80431075) { g_no_reuse = 1; ytr_log("[core] reused connections fail: new connection per request from now on"); }
		if (r == (int)0x80435022 || r == (int)0x80431075) { /* SSL pool exhausted: give idle connections back, let it settle */
			if (r == (int)0x80435022 && ytc_cfg.net_conns > 3) { /* and use one connection fewer from now on */
				ytc_cfg.net_conns--;
				char m2[64]; sceClibSnprintf(m2, sizeof(m2), "[core] SSL memory full: %d connections from now on", ytc_cfg.net_conns); ytr_log(m2);
			}
			ytc_lock();
			close_idle_locked(1);
			ytc_unlock();
			sceKernelDelayThread(200 * 1000);
		}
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
	g_media_tid = sceKernelGetThreadId();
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
