/* Virtual HTTP: requests the in-plugin core can answer never reach the network.
 *
 * At request creation (sceHttpCreateRequest[WithURL]) the original URL and
 * method are checked with ytc_wants(). If the core handles it, the app gets a
 * request id from a reserved range (VREQ_BASE + n) and every id-based SceHttp
 * call on it is answered here; SendRequest runs the core on its router thread.
 * Everything else goes to the real SceHttp (and to the bridge server) as before.
 * Connections always stay real, so nothing changes for forwarded requests.
 */
#ifndef YTREVIVE_VHTTP_H
#define YTREVIVE_VHTTP_H
#include "vita_platform.h"

#define VREQ_BASE  0x3F000000
#define VREQ_SLOTS 16

typedef struct {
	volatile int used;
	int method;
	char *url, *auth, *body;
	int body_len;
	int sent, counted, preload, notfound;
	long long pos;
	ytc_response resp;
	char range[64];
	char headers[768];
} vreq;
static vreq g_vreq[VREQ_SLOTS];
static int g_core = 1;  /* config core=1 */
static volatile int g_core_state; /* 0 = not started, 1 = starting, 2 = ready */

/* lazy start (first request the core would handle); returns 1 when ready */
static int core_ready(void) {
	if (g_core_state == 2) return 1;
	if (!__sync_bool_compare_and_swap(&g_core_state, 0, 1)) return 0; /* another thread is starting it: forward this one */
	int mb = vp_init(g_heap_mb, g_heap_mem);
	if (mb < 0) {
		log_printf("[core] cannot allocate a heap (%08x): sending everything to the server", mb);
		g_core = 0;
		return 0;
	}
	s_copy(ytc_cfg.server, g_server, sizeof(ytc_cfg.server));
	ytc_init();
	int r = vp_start_router();
	log_printf("[core] in-plugin bridge on: heap %d MB, region %s, router %08x", mb, ytc_cfg.region, r);
	if (r < 0) { g_core = 0; return 0; }
	__sync_synchronize();
	g_core_state = 2;
	return 1;
}

static vreq *vreq_get(int id) {
	unsigned int i = (unsigned int)id - VREQ_BASE;
	return i < VREQ_SLOTS && g_vreq[i].used ? &g_vreq[i] : 0;
}

static const char *method_name(int m) {
	static const char *const N[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT"};
	return m >= 0 && m < 8 ? N[m] : "?";
}

/* connection id -> original origin, for sceHttpCreateRequest(conn, path) */
#define CONN_MAP 32
static struct { int id; char origin[96]; } g_conn_map[CONN_MAP];
static volatile unsigned int g_conn_map_idx;

static void conn_map_put(int id, const char *scheme, const char *host, unsigned short port, const char *url) {
	if (id < 0) return;
	unsigned int i = __atomic_fetch_add(&g_conn_map_idx, 1, __ATOMIC_RELAXED) % CONN_MAP;
	int pos = 0;
	char *o = g_conn_map[i].origin;
	if (url) { /* scheme://host[:port] of the URL */
		int slashes = 0;
		for (const char *p = url; *p && pos < 95; p++) { if (*p == '/' && ++slashes == 3) break; o[pos++] = *p; }
		o[pos] = 0;
	} else {
		append_raw(o, &pos, 96, scheme ? scheme : "http");
		append_raw(o, &pos, 96, "://");
		append_raw(o, &pos, 96, host);
		if (port && port != 80 && port != 443) {
			char pb[8];
			sceClibSnprintf(pb, sizeof(pb), ":%u", port);
			append_raw(o, &pos, 96, pb);
		}
	}
	g_conn_map[i].id = id;
}
static const char *conn_map_get(int id) {
	for (int i = 0; i < CONN_MAP; i++) if (g_conn_map[i].id == id && g_conn_map[i].origin[0]) return g_conn_map[i].origin;
	return 0;
}

static int url_host_redirected(const char *url) {
	const char *p = url;
	if (s_starts(p, "http://")) p += 7;
	else if (s_starts(p, "https://")) p += 8;
	else return 0;
	int n = 0;
	while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?') n++;
	if (n == (int)sizeof(YTC_MEDIA_HOST) - 1 && s_ieq_n(p, YTC_MEDIA_HOST, n)) return 1; /* videos (play=1) */
	return host_is_redirected(p, n);
}

/* returns a virtual id, or 0 if the request is not for the core */
static int vreq_create(int method, const char *url) {
	if (!g_core || !url || !url_host_redirected(url)) return 0;
	int notfound = 0;
	if (!ytc_wants(method_name(method), url)) {
		if (g_server[0]) return 0; /* a development server answers the rest */
		notfound = 1;              /* no server: the plugin answers 404 itself (GData is gone) */
	}
	if (!core_ready()) return 0;
	for (int i = 0; i < VREQ_SLOTS; i++) {
		if (__sync_bool_compare_and_swap(&g_vreq[i].used, 0, 1)) {
			vreq *v = &g_vreq[i];
			v->method = method;
			v->url = ytc_strdup(url);
			v->auth = v->body = 0;
			v->body_len = v->sent = v->counted = v->preload = 0;
			v->notfound = notfound;
			v->pos = 0;
			v->range[0] = 0;
			sceClibMemset(&v->resp, 0, sizeof(v->resp));
			v->headers[0] = 0;
			if (!v->url) { v->used = 0; return 0; }
			return VREQ_BASE + i;
		}
	}
	log_printf("[core] no free virtual request slot, forwarding %s", url);
	return 0;
}

/* ------------------------------------------------------------------ hooks on id-based calls */
/* every call the app makes on a virtual id is logged (log=1), to spot unsupported ones */
#define VLOG(v, what) do { if (g_log) log_printf("[vreq] %08x %s", (int)(VREQ_BASE + ((v) - g_vreq)), what); } while (0)

/* Diagnostics: which header fields the app looks up in our responses, and what it gets */
static tai_hook_ref_t ref_v_parsehdr;
static SceUID hk_v_parsehdr = -1;
static int hook_v_ParseResponseHeader(const char *header, unsigned int len, const char *field, const char **value, unsigned int *vlen) {
	int r = TAI_CONTINUE(int, ref_v_parsehdr, header, len, field, value, vlen);
	if (g_log && header >= (const char *)g_vreq && header < (const char *)(g_vreq + VREQ_SLOTS)) {
		char v[96] = "";
		if (r >= 0 && value && *value && vlen) {
			unsigned int n = *vlen < sizeof(v) - 1 ? *vlen : sizeof(v) - 1;
			sceClibMemcpy(v, *value, n);
			v[n] = 0;
		}
		log_printf("[vreq] ParseResponseHeader %s -> %08x '%s'", field ? field : "?", r, v);
	}
	return r;
}

static tai_hook_ref_t ref_v_autoredir, ref_v_getautoredir, ref_v_authen, ref_v_authcb, ref_v_retry, ref_v_sslcb;
static SceUID hk_v_autoredir = -1, hk_v_getautoredir = -1, hk_v_authen = -1, hk_v_authcb = -1, hk_v_retry = -1, hk_v_sslcb = -1;
/* per-request settings PAF's file downloader makes; accepted and ignored on virtual requests */
static int hook_v_SetAutoRedirect(int id, int en) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_autoredir, id, en);
	VLOG(v, "SetAutoRedirect");
	return 0;
}
static int hook_v_GetAutoRedirect(int id, int *en) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_getautoredir, id, en);
	VLOG(v, "GetAutoRedirect");
	if (en) *en = 1;
	return 0;
}
static int hook_v_SetAuthEnabled(int id, int en) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_authen, id, en);
	VLOG(v, "SetAuthEnabled");
	return 0;
}
static int hook_v_SetAuthInfoCallback(int id, void *cb, void *arg) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_authcb, id, cb, arg);
	VLOG(v, "SetAuthInfoCallback");
	return 0;
}
static int hook_v_SetResolveRetry(int id, int retry) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_retry, id, retry);
	VLOG(v, "SetResolveRetry");
	return 0;
}
static int hook_v_SetSslCallback(int id, void *cb, void *arg) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_sslcb, id, cb, arg);
	VLOG(v, "SetSslCallback");
	return 0;
}

static tai_hook_ref_t ref_v_hdr, ref_v_gzip, ref_v_tconn, ref_v_trecv, ref_v_tsend, ref_v_tres,
	ref_v_len, ref_v_read, ref_v_allhdr, ref_v_abort, ref_v_delreq;
static SceUID hk_v_hdr = -1, hk_v_gzip = -1, hk_v_tconn = -1, hk_v_trecv = -1, hk_v_tsend = -1, hk_v_tres = -1,
	hk_v_len = -1, hk_v_read = -1, hk_v_allhdr = -1, hk_v_abort = -1, hk_v_delreq = -1;

static int hook_v_AddRequestHeader(int id, const char *name, const char *value, unsigned int mode) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_hdr, id, name, value, mode);
	if (g_log) log_printf("[vreq] %08x AddRequestHeader %s: %s", id, name ? name : "?", value ? value : "?");
	if (name && value && s_ieq_n(name, "Authorization", 14)) { ytc_free(v->auth); v->auth = ytc_strdup(value); }
	if (name && value && s_ieq_n(name, "Range", 6)) s_copy(v->range, value, sizeof(v->range));
	return 0;
}
static int hook_v_SetAcceptEncodingGZIPEnabled(int id, int en) {
	return vreq_get(id) ? 0 : TAI_CONTINUE(int, ref_v_gzip, id, en);
}
static int hook_v_SetConnectTimeOut(int id, unsigned int us) { return vreq_get(id) ? 0 : TAI_CONTINUE(int, ref_v_tconn, id, us); }
static int hook_v_SetRecvTimeOut(int id, unsigned int us) { return vreq_get(id) ? 0 : TAI_CONTINUE(int, ref_v_trecv, id, us); }
static int hook_v_SetSendTimeOut(int id, unsigned int us) { return vreq_get(id) ? 0 : TAI_CONTINUE(int, ref_v_tsend, id, us); }
static int hook_v_SetResolveTimeOut(int id, unsigned int us) { return vreq_get(id) ? 0 : TAI_CONTINUE(int, ref_v_tres, id, us); }

/* While a video starts, the decoder takes nearly all free memory (it fails with
 * "An error has occurred" otherwise). Requests the app fires at the same time
 * (related, comments, channel) wait until the H.264 decoder has its memory
 * (seen by the sceKernelAllocMemBlock hook in main.c), 15 s at most. */
static volatile unsigned int g_vstart_ms; /* 0 = no video starting */
static volatile int g_vdec_ready;

static int s_contains(const char *h, const char *n) {
	if (!h) return 0;
	for (; *h; h++) {
		int i = 0;
		while (n[i] && h[i] == n[i]) i++;
		if (!n[i]) return 1;
	}
	return 0;
}

static unsigned int now_ms(void) { return sceKernelGetProcessTimeLow() / 1000; }

/* progress of the open video download (for the player-read diagnostics in main.c) */
extern volatile int g_media_streams;      /* open video GETs: one connection stays free for them (vita_platform.c) */
static volatile long long g_dl_end = -1;  /* bytes of the file the app has received so far, -1 = none */
static volatile long long g_dl_total;
static volatile unsigned int g_dl_t0;

static void video_gate(vreq *v) {
	int is_video = s_contains(v->url, "/vp/");
	if (is_video) {
		if (v->method == 2 && !g_vstart_ms) { g_vstart_ms = now_ms() | 1; g_vdec_ready = 0; }
		return;
	}
	if (!g_vstart_ms || g_vdec_ready) return;
	unsigned int t0 = now_ms();
	log_printf("[mem] %s waits for the video decoder", v->url);
	while (g_vstart_ms && !g_vdec_ready && now_ms() - g_vstart_ms < 15000) sceKernelDelayThread(100 * 1000);
	g_vstart_ms = 0;
	log_printf("[mem] decoder %s, continuing after %u ms", g_vdec_ready ? "ready" : "not seen (timeout)", now_ms() - t0);
}

static int vreq_send(vreq *v, const void *data, unsigned int size) {
	if (v->sent) return 0;
	video_gate(v);
	if (data && size) {
		v->body = ytc_malloc(size + 1);
		if (v->body) { sceClibMemcpy(v->body, data, size); v->body[size] = 0; v->body_len = (int)size; }
	}
	unsigned int t0 = sceKernelGetProcessTimeLow();
	if (v->notfound) {
		log_printf("[core] not handled: %s %s", method_name(v->method), v->url);
		v->resp.handled = 1;
		v->resp.status = 404;
		v->resp.content_type = "text/plain";
	} else if (v->preload) {
		log_printf("[core] declined the app's preload of %s", v->url);
		v->resp.handled = 1;
		v->resp.status = 503;
		v->resp.content_type = "text/plain";
	} else
	vp_handle(method_name(v->method), v->url, v->auth, v->range[0] ? v->range : 0, v->body, v->body_len, &v->resp);
	if (!v->resp.handled) { /* should not happen: ytc_wants said yes */
		v->resp.handled = 1;
		v->resp.status = 503;
		v->resp.content_type = "text/plain";
	}
	v->sent = 1;
	if (v->resp.media && v->method != 2) {
		__sync_fetch_and_add(&g_media_streams, 1);
		v->counted = 1;
		g_dl_end = v->resp.media_start;
		g_dl_total = v->resp.media_start + v->resp.media_len;
		g_dl_t0 = now_ms();
	}
	long long clen = v->resp.media_len ? v->resp.media_len : v->resp.body_len;
	sceClibSnprintf(v->headers, sizeof(v->headers),
	                "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %lld\r\n%sGData-Version: 2.1\r\nConnection: keep-alive\r\n\r\n",
	                v->resp.status, v->resp.status < 300 ? "OK" : "Error", v->resp.content_type ? v->resp.content_type : "text/plain",
	                clen, v->resp.headers);
	log_printf("[core] %s %s%s%s -> %d, %lld bytes, %u ms", method_name(v->method), v->url, v->range[0] ? " " : "", v->range,
	           v->resp.status, clen, (sceKernelGetProcessTimeLow() - t0) / 1000);
	if (g_log && v->resp.content_type && !s_ieq_n(v->resp.content_type, "application/atom", 16)) log_printf("[vreq] headers:\n%s", v->headers);
	return 0;
}

static int hook_v_GetResponseContentLength(int id, unsigned long long *len) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_len, id, len);
	VLOG(v, "GetResponseContentLength");
	if (len) *len = (unsigned long long)(v->resp.media_len ? v->resp.media_len : v->resp.body_len);
	return 0;
}
static int hook_v_ReadData(int id, void *data, unsigned int size) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_read, id, data, size);
	if (g_log && !v->resp.media) log_printf("[vreq] %08x ReadData %u (at %lld of %d)", id, size, v->pos, v->resp.body_len);
	if (v->method == 2) return 0;
	if (v->resp.media) { /* video: streamed from googlevideo on the media thread */
		long long left = v->resp.media_len - v->pos;
		if (left <= 0) return 0;
		int want = (long long)size < left ? (int)size : (int)left;
		if (!v->pos) VLOG(v, "ReadData (first video read)");
		/* Always fill the whole request. Our reads used to stop at chunk and read-ahead
		 * boundaries, and the app's downloader takes a short read near the end of the
		 * file (the last ~150 KB) for the end of the download: the last second or two
		 * never arrived, and playback ended with "An error has occurred". */
		if (!v->pos) log_printf("[dl] app reads %u bytes at a time", size);
		unsigned int t0 = now_ms();
		int n = 0;
		while (n < want) {
			int r = vp_media_read(v->resp.media, v->resp.media_start + v->pos + n, (char *)data + n, want - n);
			if (r <= 0) { if (!n) n = r; break; }
			n += r;
		}
		unsigned int dt = now_ms() - t0;
		if (n <= 0) {
			log_printf("[core] video read failed (%d) at %lld of %lld after %u ms", n, v->pos, v->resp.media_len, dt);
			return (int)0x80431082; /* the player reports a network error */
		}
		long long before = v->pos;
		v->pos += n;
		g_dl_end = v->resp.media_start + v->pos;
		if (g_log && dt >= 1000)
			log_printf("[dl] slow read: %d bytes at %lld took %u ms", n, v->resp.media_start + before, dt);
		if (g_log && (before >> 22) != (v->pos >> 22)) /* every 4 MB */
			log_printf("[dl] %lld of %lld KB after %u ms", (v->resp.media_start + v->pos) >> 10, g_dl_total >> 10, now_ms() - g_dl_t0);
		return n;
	}
	int left = v->resp.body_len - (int)v->pos;
	if (left <= 0) return 0;
	int n = (int)size < left ? (int)size : left;
	sceClibMemcpy(data, v->resp.body + v->pos, n);
	v->pos += n;
	return n;
}
static int hook_v_GetAllResponseHeaders(int id, char **header, unsigned int *size) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_allhdr, id, header, size);
	VLOG(v, "GetAllResponseHeaders");
	if (header) *header = v->headers;
	if (size) *size = s_len(v->headers);
	return 0;
}
static int hook_v_AbortRequest(int id) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_abort, id);
	VLOG(v, "AbortRequest");
	if (v->resp.media) log_printf("[core] video request aborted at %lld of %lld bytes, %u ms in", v->pos, v->resp.media_len, now_ms() - g_dl_t0);
	return 0;
}
static int hook_v_DeleteRequest(int id) {
	vreq *v = vreq_get(id);
	if (!v) return TAI_CONTINUE(int, ref_v_delreq, id);
	VLOG(v, "DeleteRequest");
	if (v->resp.media) log_printf("[core] video request closed after %lld of %lld bytes, %u ms in", v->pos, v->resp.media_len, now_ms() - g_dl_t0);
	if (v->counted) { __sync_fetch_and_sub(&g_media_streams, 1); v->counted = 0; }
	ytc_free(v->url); ytc_free(v->auth); ytc_free(v->body);
	ytc_response_free(&v->resp);
	v->url = v->auth = v->body = 0;
	__sync_synchronize();
	v->used = 0;
	return 0;
}

static void install_vhttp_hooks(void) {
	if (!g_core) return;
	try_hook(&hk_v_hdr, &ref_v_hdr, 0x7B51B122, hook_v_AddRequestHeader, "sceHttpAddRequestHeader");
	try_hook(&hk_v_gzip, &ref_v_gzip, 0x7295C704, hook_v_SetAcceptEncodingGZIPEnabled, "sceHttpSetAcceptEncodingGZIPEnabled");
	try_hook(&hk_v_tconn, &ref_v_tconn, 0x237CA86E, hook_v_SetConnectTimeOut, "sceHttpSetConnectTimeOut");
	try_hook(&hk_v_trecv, &ref_v_trecv, 0x94BF196E, hook_v_SetRecvTimeOut, "sceHttpSetRecvTimeOut");
	try_hook(&hk_v_tsend, &ref_v_tsend, 0x8AE3F008, hook_v_SetSendTimeOut, "sceHttpSetSendTimeOut");
	try_hook(&hk_v_tres, &ref_v_tres, 0x8455B5B3, hook_v_SetResolveTimeOut, "sceHttpSetResolveTimeOut");
	try_hook(&hk_v_len, &ref_v_len, 0xF580D304, hook_v_GetResponseContentLength, "sceHttpGetResponseContentLength");
	try_hook(&hk_v_read, &ref_v_read, 0x7EDE3979, hook_v_ReadData, "sceHttpReadData");
	try_hook(&hk_v_allhdr, &ref_v_allhdr, 0x11F6C27F, hook_v_GetAllResponseHeaders, "sceHttpGetAllResponseHeaders");
	try_hook(&hk_v_abort, &ref_v_abort, 0xEA61662F, hook_v_AbortRequest, "sceHttpAbortRequest");
	try_hook(&hk_v_delreq, &ref_v_delreq, 0x3D3D29AD, hook_v_DeleteRequest, "sceHttpDeleteRequest");
	try_hook(&hk_v_parsehdr, &ref_v_parsehdr, 0x03A6C89E, hook_v_ParseResponseHeader, "sceHttpParseResponseHeader");
	try_hook(&hk_v_autoredir, &ref_v_autoredir, 0x34891C3F, hook_v_SetAutoRedirect, "sceHttpSetAutoRedirect");
	try_hook(&hk_v_getautoredir, &ref_v_getautoredir, 0x6EAD73EB, hook_v_GetAutoRedirect, "sceHttpGetAutoRedirect");
	try_hook(&hk_v_authen, &ref_v_authen, 0x11EC42D0, hook_v_SetAuthEnabled, "sceHttpSetAuthEnabled");
	try_hook(&hk_v_authcb, &ref_v_authcb, 0xE0A3A88D, hook_v_SetAuthInfoCallback, "sceHttpSetAuthInfoCallback");
	try_hook(&hk_v_retry, &ref_v_retry, 0x9AB56EA7, hook_v_SetResolveRetry, "sceHttpSetResolveRetry");
	try_hook(&hk_v_sslcb, &ref_v_sslcb, 0xA0926037, hook_v_SetSslCallback, "sceHttpsSetSslCallback");
}

#define RELEASE(h, r) if (h >= 0) { taiHookRelease(h, r); h = -1; }
static void release_vhttp_hooks(void) {
	RELEASE(hk_v_hdr, ref_v_hdr) RELEASE(hk_v_gzip, ref_v_gzip) RELEASE(hk_v_tconn, ref_v_tconn)
	RELEASE(hk_v_trecv, ref_v_trecv) RELEASE(hk_v_tsend, ref_v_tsend) RELEASE(hk_v_tres, ref_v_tres)
	RELEASE(hk_v_len, ref_v_len) RELEASE(hk_v_read, ref_v_read) RELEASE(hk_v_allhdr, ref_v_allhdr)
	RELEASE(hk_v_abort, ref_v_abort) RELEASE(hk_v_delreq, ref_v_delreq)
	RELEASE(hk_v_parsehdr, ref_v_parsehdr) RELEASE(hk_v_autoredir, ref_v_autoredir) RELEASE(hk_v_getautoredir, ref_v_getautoredir) RELEASE(hk_v_authen, ref_v_authen)
	RELEASE(hk_v_authcb, ref_v_authcb) RELEASE(hk_v_retry, ref_v_retry) RELEASE(hk_v_sslcb, ref_v_sslcb)
}
#endif
