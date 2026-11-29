/* Feasibility self-test for a server-less YTRevive.
 *
 * Runs once (selftest=1 in config.txt) in a background thread after the app has
 * initialized its network stack, and checks with the Vita's own SceHttp/SceSsl:
 *   T1  plain TLS request to www.youtube.com
 *   T2  InnerTube search (WEB client)             -> lists/search on-device
 *   T3  InnerTube player (VISIONOS client)         -> stream URLs without JS / PO token
 *   T4  ranged GET from googlevideo (720p video + audio)
 *   T5  Google OAuth device-code endpoint          -> sign-in on-device
 *   T6  HLS manifest, 720p variant and first segment (no PO token needed)
 * Results go to ux0:data/ytrevive/log.txt. SceHttp is called through its
 * exports (taiGetModuleExportFunc), so none of the app's hooks are involved.
 */
#ifndef YTREVIVE_SELFTEST_H
#define YTREVIVE_SELFTEST_H

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>

int taiGetModuleExportFunc(const char *modname, uint32_t libnid, uint32_t funcnid, uintptr_t *func);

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

static struct {
	f_tmpl tmpl; f_conn conn; f_req req; f_hdr hdr; f_send send; f_status status; f_read read;
	f_del del_req, del_conn, del_tmpl; f_flags https_disable; f_timeout t_conn, t_recv, t_send;
} H;

static int st_resolve(void) {
	struct { void *dst; uint32_t nid; } t[] = {
		{&H.tmpl, 0x62241DAB}, {&H.conn, 0xC616C200}, {&H.req, 0xBD5DA1D0}, {&H.hdr, 0x7B51B122},
		{&H.send, 0x9CA58B99}, {&H.status, 0x27071691}, {&H.read, 0x7EDE3979}, {&H.del_req, 0x3D3D29AD},
		{&H.del_conn, 0xF0F65C15}, {&H.del_tmpl, 0xEC85ECFB}, {&H.https_disable, 0xC6D60403},
		{&H.t_conn, 0x237CA86E}, {&H.t_recv, 0x94BF196E}, {&H.t_send, 0x8AE3F008},
	};
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		uintptr_t f = 0;
		int r = taiGetModuleExportFunc("SceLibHttp", NID_LIB_SCEHTTP, t[i].nid, &f);
		if (r < 0 || !f) { log_printf("[selftest] cannot resolve SceHttp nid %08x: %08x", t[i].nid, r); return -1; }
		*(uintptr_t *)t[i].dst = f;
	}
	return 0;
}

static char *g_st_buf;
#define ST_BUF_SIZE (2 * 1024 * 1024)

/* Performs one request. Returns bytes read into g_st_buf (NUL-terminated) or <0; *status gets the HTTP status. */
static int st_http(const char *label, int method, const char *url, const char *ua, const char **headers,
                   const char *body, int *status) {
	*status = 0;
	int tmpl = H.tmpl(ua, 2 /* HTTP/1.1 */, 1);
	if (tmpl < 0) { log_printf("[selftest] %s: CreateTemplate %08x", label, tmpl); return tmpl; }
	H.t_conn(tmpl, 10 * 1000 * 1000);
	H.t_recv(tmpl, 20 * 1000 * 1000);
	H.t_send(tmpl, 20 * 1000 * 1000);
	int total = -1;
	int conn = H.conn(tmpl, url, 0);
	if (conn < 0) { log_printf("[selftest] %s: CreateConnection %08x", label, conn); goto out_tmpl; }
	int blen = body ? s_len(body) : 0;
	int req = H.req(conn, method, url, (unsigned long long)blen);
	if (req < 0) { log_printf("[selftest] %s: CreateRequest %08x", label, req); goto out_conn; }
	for (int i = 0; headers && headers[i]; i += 2) H.hdr(req, headers[i], headers[i + 1], 0);
	int r = H.send(req, body, blen);
	if (r < 0) {
		log_printf("[selftest] %s: SendRequest FAILED %08x (TLS/network error)", label, r);
		total = r;
		goto out_req;
	}
	H.status(req, status);
	total = 0;
	while (total < ST_BUF_SIZE - 1) {
		int n = H.read(req, g_st_buf + total, ST_BUF_SIZE - 1 - total);
		if (n <= 0) { if (n < 0) log_printf("[selftest] %s: ReadData %08x after %d bytes", label, n, total); break; }
		total += n;
	}
	g_st_buf[total] = 0;
	log_printf("[selftest] %s: HTTP %d, %d bytes", label, *status, total);
out_req:
	H.del_req(req);
out_conn:
	H.del_conn(conn);
out_tmpl:
	H.del_tmpl(tmpl);
	return total;
}

static int st_count(const char *hay, const char *needle) {
	int n = 0, nl = s_len(needle);
	for (const char *p = hay; *p; p++) if (s_starts(p, needle)) { n++; p += nl - 1; }
	return n;
}

static const char *st_find(const char *hay, const char *needle) {
	for (const char *p = hay; *p; p++) if (s_starts(p, needle)) return p;
	return 0;
}

/* copies the JSON string value following `pat` (which ends with the opening quote) */
static int st_json_str(const char *json, const char *pat, char *out, int max) {
	const char *p = st_find(json, pat);
	out[0] = 0;
	if (!p) return 0;
	p += s_len(pat);
	int o = 0;
	while (*p && *p != '"' && o < max - 1) {
		if (s_starts(p, "\\u0026")) { out[o++] = '&'; p += 6; }
		else if (s_starts(p, "\\u003d")) { out[o++] = '='; p += 6; }
		else if (s_starts(p, "\\/")) { out[o++] = '/'; p += 2; }
		else if (*p == '\\' && p[1]) { out[o++] = p[1]; p += 2; }
		else out[o++] = *p++;
	}
	out[o] = 0;
	return o;
}

/* finds "itag":<itag>, then its "url":"..." before the next "itag"; unescapes & and \/ */
static int st_format_url(const char *json, const char *itag_pat, char *out, int max) {
	const char *p = st_find(json, itag_pat);
	if (!p) return 0;
	const char *next = st_find(p + 8, "\"itag\":");
	const char *u = st_find(p, "\"url\":\"");
	if (!u || (next && u > next)) return -1; /* signatureCipher: would need JS */
	u += 7;
	int o = 0;
	while (*u && *u != '"' && o < max - 1) {
		if (s_starts(u, "\\u0026")) { out[o++] = '&'; u += 6; }
		else if (s_starts(u, "\\/")) { out[o++] = '/'; u += 2; }
		else out[o++] = *u++;
	}
	out[o] = 0;
	return o;
}

static int selftest_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	sceKernelDelayThread(4 * 1000 * 1000);
	log_printf("[selftest] ===== starting =====");
	if (st_resolve() < 0) return sceKernelExitDeleteThread(0);
	SceUID mb = sceKernelAllocMemBlock("ytr_selftest", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, ST_BUF_SIZE, NULL);
	if (mb < 0) { log_printf("[selftest] AllocMemBlock %08x", mb); return sceKernelExitDeleteThread(0); }
	sceKernelGetMemBlockBase(mb, (void **)&g_st_buf);
	int r1 = H.https_disable(1 /* SCE_HTTPS_FLAG_SERVER_VERIFY */);
	log_printf("[selftest] disable cert verify: %08x", r1);

	static const char web_ua[] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
	static const char vos_ua[] = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
	int st, n;
	int ok_tls = 0, ok_search = 0, ok_player = 0, ok_stream = 0, ok_oauth = 0;

	/* T1 */
	n = st_http("T1 tls", 0, "https://www.youtube.com/generate_204", web_ua, NULL, NULL, &st);
	ok_tls = (n >= 0 && (st == 204 || st == 200));

	/* T2 (also gives us a visitorData id) */
	static char visitor[256];
	visitor[0] = 0;
	{
		const char *h[] = {"Content-Type", "application/json", "X-Youtube-Client-Name", "1",
		                   "X-Youtube-Client-Version", "2.20251120.01.00", NULL};
		n = st_http("T2 search", 1 /* POST */, "https://www.youtube.com/youtubei/v1/search?prettyPrint=false", web_ua, h,
		            "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20251120.01.00\",\"hl\":\"en\",\"gl\":\"US\"}},\"query\":\"ps vita\"}", &st);
		if (n > 0) {
			int c = st_count(g_st_buf, "\"videoRenderer\"") + st_count(g_st_buf, "\"lockupViewModel\"");
			st_json_str(g_st_buf, "\"visitorData\":\"", visitor, sizeof(visitor));
			log_printf("[selftest] T2 search: %d video results, visitorData=%d chars", c, s_len(visitor));
			ok_search = c > 0;
		}
	}

	/* T3: VISIONOS player (yt-dlp's default JS-less client: no JS, no PO token) */
	static char url136[3072], url140[3072], hls[3072], body[1024], reason[160];
	url136[0] = url140[0] = hls[0] = reason[0] = 0;
	int ok_hls = 0;
	{
		const char *h[] = {"Content-Type", "application/json", "X-Youtube-Client-Name", "101",
		                   "X-Youtube-Client-Version", "1.02", "X-Goog-Visitor-Id", visitor, NULL};
		if (!visitor[0]) h[6] = NULL;
		sceClibSnprintf(body, sizeof(body),
		    "{\"context\":{\"client\":{\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\",\"deviceMake\":\"Apple\","
		    "\"deviceModel\":\"RealityDevice17,1\",\"osName\":\"visionOS\",\"osVersion\":\"26.5.23O471\",\"hl\":\"en\",\"gl\":\"US\""
		    "%s%s%s}},\"videoId\":\"dQw4w9WgXcQ\",\"contentCheckOk\":true,\"racyCheckOk\":true}",
		    visitor[0] ? ",\"visitorData\":\"" : "", visitor, visitor[0] ? "\"" : "");
		n = st_http("T3 player", 1 /* POST */, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", vos_ua, h, body, &st);
		if (n > 0) {
			char pst[24] = "?";
			st_json_str(g_st_buf, "\"playabilityStatus\":{\"status\":\"", pst, sizeof(pst));
			st_json_str(g_st_buf, "\"reason\":\"", reason, sizeof(reason));
			int u136 = st_format_url(g_st_buf, "\"itag\":136,", url136, sizeof(url136));
			int u140 = st_format_url(g_st_buf, "\"itag\":140,", url140, sizeof(url140));
			int uh = st_json_str(g_st_buf, "\"hlsManifestUrl\":\"", hls, sizeof(hls));
			log_printf("[selftest] T3 player: playability=%s reason=\"%s\" itags=%d has18=%d url136=%d url140=%d hls=%d cipher=%d",
			           pst, reason, st_count(g_st_buf, "\"itag\":"), st_find(g_st_buf, "\"itag\":18,") != 0,
			           u136, u140, uh, st_count(g_st_buf, "signatureCipher"));
			ok_player = (u136 > 0 && u140 > 0) || uh > 0;
		}
	}

	/* T4: direct (DASH) downloads, at the start AND in the middle of each file
	 * (PO-token enforcement typically lets the first chunk through, then 403s) */
	if (url136[0] && url140[0]) {
		const char *h0[] = {"Range", "bytes=0-262143", NULL};
		const char *hv[] = {"Range", "bytes=13000000-13262143", NULL}; /* middle of the 26 MB 720p file */
		const char *ha[] = {"Range", "bytes=1700000-1962143", NULL};   /* middle of the 3.4 MB audio file */
		int s1, s2, s3, s4;
		int a = st_http("T4 dash 720p start", 0, url136, vos_ua, h0, NULL, &s1);
		int b = st_http("T4 dash 720p middle", 0, url136, vos_ua, hv, NULL, &s2);
		int c = st_http("T4 dash audio start", 0, url140, vos_ua, h0, NULL, &s3);
		int d = st_http("T4 dash audio middle", 0, url140, vos_ua, ha, NULL, &s4);
		ok_stream = a > 0 && b > 0 && c > 0 && d > 0 && s1 == 206 && s2 == 206 && s3 == 206 && s4 == 206;
	}

	/* T6: HLS (no PO token needed) */
	if (hls[0]) {
		static char variant[3072], seg[3072], audio[3072];
		variant[0] = seg[0] = audio[0] = 0;
		n = st_http("T6 hls master", 0, hls, vos_ua, NULL, NULL, &st);
		if (n > 0 && st == 200) {
			log_printf("[selftest] T6 master: %d variants, %d EXT-X-MEDIA", st_count(g_st_buf, "#EXT-X-STREAM-INF"),
			           st_count(g_st_buf, "#EXT-X-MEDIA"));
			/* log every variant's attributes (truncated) and keep the 720p one */
			const char *p = g_st_buf;
			int logged = 0;
			while ((p = st_find(p, "#EXT-X-STREAM-INF:")) != 0) {
				const char *eol = p; while (*eol && *eol != '\n') eol++;
				char line[220]; int l = (int)(eol - p) - 18; if (l > 219) l = 219; if (l < 0) l = 0;
				sceClibMemcpy(line, p + 18, l); line[l] = 0;
				if (logged++ < 10) log_printf("[selftest]   variant: %s", line);
				const char *u = eol; while (*u == '\n' || *u == '\r') u++;
				if (st_find(line, "x720") && !variant[0]) {
					int i = 0; while (u[i] && u[i] != '\n' && u[i] != '\r' && i < (int)sizeof(variant) - 1) { variant[i] = u[i]; i++; } variant[i] = 0;
				}
				p = eol;
			}
			const char *am = st_find(g_st_buf, "TYPE=AUDIO");
			if (am) {
				const char *eol = am; while (*eol && *eol != '\n') eol++;
				const char *uri = st_find(am, "URI=\"");
				if (uri && uri < eol) { uri += 5; int i = 0; while (uri[i] && uri[i] != '"' && i < (int)sizeof(audio) - 1) { audio[i] = uri[i]; i++; } audio[i] = 0; }
			}
			log_printf("[selftest] T6 720p variant=%d chars, separate audio=%d chars", s_len(variant), s_len(audio));
		}
		if (variant[0]) {
			n = st_http("T6 hls 720p playlist", 0, variant, vos_ua, NULL, NULL, &st);
			if (n > 0 && st == 200) {
				const char *map = st_find(g_st_buf, "#EXT-X-MAP:");
				const char *p = st_find(g_st_buf, "#EXTINF:");
				log_printf("[selftest] T6 720p playlist: %d segments, EXT-X-MAP=%d", st_count(g_st_buf, "#EXTINF:"), map != 0);
				if (p) {
					while (*p && *p != '\n') p++;
					while (*p == '\n' || *p == '\r') p++;
					int i = 0; while (p[i] && p[i] != '\n' && p[i] != '\r' && i < (int)sizeof(seg) - 1) { seg[i] = p[i]; i++; } seg[i] = 0;
				}
			}
		}
		if (seg[0]) {
			n = st_http("T6 hls first segment", 0, seg, vos_ua, NULL, NULL, &st);
			if (n >= 8) {
				unsigned char *b = (unsigned char *)g_st_buf;
				log_printf("[selftest] T6 segment starts %02x %02x %02x %02x %02x %02x %02x %02x (%s)",
				           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
				           b[0] == 0x47 ? "MPEG-TS" : (st_find((char *)b + 4, "ftyp") == (char *)b + 4 ||
				           st_find((char *)b + 4, "styp") == (char *)b + 4 || st_find((char *)b + 4, "moof") == (char *)b + 4) ? "fMP4" : "unknown");
				ok_hls = st == 200;
			}
		}
	}

	/* T5 */
	{
		const char *h[] = {"Content-Type", "application/x-www-form-urlencoded", NULL};
		n = st_http("T5 oauth", 1 /* SCE_HTTP_METHOD_POST */, "https://oauth2.googleapis.com/device/code", web_ua, h,
		            "client_id=861556708454-d6dlm3lh05idd8npek18k6be8ba3oc68.apps.googleusercontent.com"
		            "&scope=http://gdata.youtube.com%20https://www.googleapis.com/auth/youtube&device_id=ytrevive-selftest&device_model=ytlr::", &st);
		ok_oauth = n > 0 && st == 200 && st_find(g_st_buf, "user_code");
	}

	log_printf("[selftest] ===== RESULT: tls=%s search=%s player=%s dash=%s hls=%s oauth=%s =====",
	           ok_tls ? "OK" : "FAIL", ok_search ? "OK" : "FAIL", ok_player ? "OK" : "FAIL",
	           ok_stream ? "OK" : "FAIL", ok_hls ? "OK" : "FAIL", ok_oauth ? "OK" : "FAIL");
	sceKernelFreeMemBlock(mb);
	return sceKernelExitDeleteThread(0);
}


static volatile int g_selftest_started = 0;

static void maybe_start_selftest(void) {
	if (!g_selftest || __atomic_exchange_n(&g_selftest_started, 1, __ATOMIC_SEQ_CST)) return;
	SceUID th = sceKernelCreateThread("ytr_selftest", selftest_thread, 0x10000100, 0x10000, 0, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
	log_printf("[selftest] thread %08x", th);
}

#endif
