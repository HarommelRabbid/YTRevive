/* Sign-in page served by the plugin on 127.0.0.1 (included by main.c).
 *
 * The system browser refuses data: URLs (sceAppUtilLaunchWebBrowserCB 0x80100600),
 * so the page with the device code comes from a tiny HTTP server in the app's
 * process, at the Vita's own Wi-Fi address (the browser could not reach 127.0.0.1). The page refreshes itself every 5 s; each refresh asks the core whether
 * the user has approved (/signin/poll). Once they have, it redirects to the app's
 * callback with code=<sid>, the browser closes, and the app trades the code at
 * /o/oauth2/token (answered by core/auth.c with the tokens it already has).
 *
 * SceNet is resolved at runtime (the app loads it after the plugin starts). */
#define SIGNIN_PORT 8790

typedef struct { unsigned char len, family; unsigned short port; unsigned int addr; unsigned short vport; char zero[6]; } net_sockaddr_in;
static struct {
	int (*socket)(const char *, int, int, int);
	int (*bind)(int, const void *, unsigned int);
	int (*listen)(int, int);
	int (*accept)(int, void *, unsigned int *);
	int (*recv)(int, void *, unsigned int, int);
	int (*send)(int, const void *, unsigned int, int);
	int (*close)(int);
	int (*setsockopt)(int, int, int, const void *, unsigned int);
} N;
static volatile int g_srv_up;
static char g_si_sid[24], g_si_code[24], g_si_vurl[96], g_si_cb[256];

static int net_resolve(void) {
	if (N.socket) return 1;
	static const struct { unsigned nid; void **fn; } F[] = {
		{0xF084FCE3, (void **)&N.socket}, {0x1296A94B, (void **)&N.bind}, {0x7A8DA094, (void **)&N.listen},
		{0x1ADF9BB1, (void **)&N.accept}, {0x023643B7, (void **)&N.recv}, {0xE3DD8CD9, (void **)&N.send},
		{0x29822B4D, (void **)&N.close}, {0x065505CA, (void **)&N.setsockopt},
	};
	for (unsigned i = 0; i < sizeof(F) / sizeof(F[0]); i++) {
		uintptr_t a = 0;
		if ((taiGetModuleExportFunc("SceNet", 0x6BF8B2A2, F[i].nid, &a) < 0 || !a) &&
		    (taiGetModuleExportFunc("SceNetPs", 0x6BF8B2A2, F[i].nid, &a) < 0 || !a)) { log_printf("[signin] SceNet %08x not found", F[i].nid); N.socket = 0; return 0; }
		*F[i].fn = (void *)a;
	}
	return 1;
}

static void srv_send_all(int s, const char *p, int n) {
	while (n > 0) { int w = N.send(s, p, (unsigned)n, 0); if (w <= 0) break; p += w; n -= w; }
}

static void srv_page(int s, const char *status, int refresh) {
	static char html[2600];
	int n;
	if (status[0] == 'e')
		n = sceClibSnprintf(html, sizeof(html),
		    "<html><head><title>YouTube sign in</title></head><body style='background:#181818;color:#eee;font-family:sans-serif;padding:24px 40px'>"
		    "<h1>Sign in failed</h1><p style='font-size:24px'>%s</p><p style='font-size:24px'>Close the browser and choose Sign In again.</p></body></html>",
		    status);
	else
		n = sceClibSnprintf(html, sizeof(html),
		    "<html><head><title>YouTube sign in</title>%s</head>"
		    "<body style='background:#181818;color:#eee;font-family:sans-serif;padding:24px 40px'>"
		    "<h1 style='font-size:32px'>Sign in to YouTube</h1>"
		    "<p style='font-size:24px'>On your phone or computer, go to <b style='color:#3ea6ff'>youtube.com/activate</b> "
		    "(or %s) and enter this code:</p>"
		    "<div style='font-size:64px;font-weight:bold;letter-spacing:6px;background:#c00;color:#fff;display:inline-block;padding:12px 28px'>%s</div>"
		    "<p style='font-size:24px'>This page continues by itself once you have allowed access.</p>"
		    "<p style='font-size:18px;color:#999'>The code works for 30 minutes. Close the browser to cancel.</p></body></html>",
		    refresh ? "<meta http-equiv='refresh' content='5;url=/poll'>" : "", g_si_vurl, g_si_code);
	char hdr[160];
	int h = sceClibSnprintf(hdr, sizeof(hdr), "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\n"
	                        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", n);
	srv_send_all(s, hdr, h);
	srv_send_all(s, html, n);
}

static int srv_main(SceSize argc, void *argp) {
	(void)argc; (void)argp;
	int ls = N.socket("ytr_signin", 2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
	if (ls < 0) { log_printf("[signin] socket %08x", ls); g_srv_up = 0; return 0; }
	int one = 1;
	N.setsockopt(ls, 0xFFFF, 0x0004 /* SO_REUSEADDR */, &one, sizeof(one));
	net_sockaddr_in a;
	sceClibMemset(&a, 0, sizeof(a));
	a.len = sizeof(a);
	a.family = 2;
	a.port = (unsigned short)((SIGNIN_PORT >> 8) | ((SIGNIN_PORT & 0xFF) << 8));
	a.addr = 0; /* any address: the browser is another process and can't reach the app's 127.0.0.1 */
	int r = N.bind(ls, &a, sizeof(a));
	if (r >= 0) r = N.listen(ls, 4);
	if (r < 0) { log_printf("[signin] bind/listen %08x", r); N.close(ls); g_srv_up = 0; return 0; }
	log_printf("[signin] page server on port %d", SIGNIN_PORT);
	for (;;) {
		net_sockaddr_in from;
		unsigned int fl = sizeof(from);
		int s = N.accept(ls, &from, &fl);
		if (s < 0) { sceKernelDelayThread(200 * 1000); continue; }
		char req[512];
		int n = N.recv(s, req, sizeof(req) - 1, 0);
		req[n > 0 ? n : 0] = 0;
		{ char line[64]; int i = 0; while (i < 63 && req[i] && req[i] != '\r' && req[i] != '\n') { line[i] = req[i]; i++; } line[i] = 0; log_printf("[signin] browser asked: %s", line); }
		int poll = s_starts(req, "GET /poll");
		if (!poll) srv_page(s, "", 1);
		else {
			char url[96];
			sceClibSnprintf(url, sizeof(url), "http://" YTC_MEDIA_HOST "/signin/poll?sid=%s", g_si_sid);
			ytc_response pr;
			sceClibMemset(&pr, 0, sizeof(pr));
			vp_handle("GET", url, 0, 0, 0, 0, &pr);
			const char *st = pr.body ? pr.body : "pending";
			if (s_starts(st, "ok")) {
				char hdr[400];
				int h = sceClibSnprintf(hdr, sizeof(hdr), "HTTP/1.0 302 Found\r\nLocation: %s?code=%s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
				                        g_si_cb, g_si_sid);
				srv_send_all(s, hdr, h);
				log_printf("[signin] approved, back to the app");
			} else srv_page(s, st, !s_starts(st, "error"));
			ytc_response_free(&pr);
		}
		N.close(s);
	}
	return 0;
}

/* the Vita's own address on the network (sceNetCtlInetGetInfo, IP address) */
static int vita_ip(char out[16]) {
	uintptr_t f = 0;
	if ((taiGetModuleExportFunc("SceLibNetCtl", 0xC6083AE1, 0xB26D07F3, &f) < 0 || !f) &&
	    (taiGetModuleExportFunc("SceNetCtl", 0xC6083AE1, 0xB26D07F3, &f) < 0 || !f)) { log_printf("[signin] NetCtl not found"); return 0; }
	char info[256];
	sceClibMemset(info, 0, sizeof(info));
	int r = ((int (*)(int, void *))f)(15 /* SCE_NETCTL_INFO_GET_IP_ADDRESS */, info);
	if (r < 0 || !info[0]) { log_printf("[signin] no IP address (%08x)", r); return 0; }
	s_copy(out, info, 16);
	return 1;
}

/* starts the server once; returns the page URL or NULL */
static char g_srv_url[48];
static const char *signin_server_url(void) {
	if (!g_srv_up) {
		if (!net_resolve()) return 0;
		g_srv_up = 1;
		SceUID t = sceKernelCreateThread("ytr_signin", srv_main, 0x10000100, 0x8000, 0, 0, NULL);
		if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) { g_srv_up = 0; return 0; }
		sceKernelDelayThread(100 * 1000); /* let it bind */
	}
	if (!g_srv_up) return 0;
	char ip[16];
	if (!vita_ip(ip)) s_copy(ip, "127.0.0.1", sizeof(ip));
	sceClibSnprintf(g_srv_url, sizeof(g_srv_url), "http://%s:%d/", ip, SIGNIN_PORT);
	return g_srv_url;
}
