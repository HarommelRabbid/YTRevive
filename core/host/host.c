/* Host test platform for the YTRevive core: libcurl + pthreads + tiny HTTP server.
 * Usage: ytc_host [port] [bridge-server]
 * Answers GData requests itself; anything the core does not handle gets 501
 * (or is proxied to the bridge server if one is given). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <curl/curl.h>
#include "../ytc.h"

/* counting allocator: reports the peak heap per request, to size the Vita heap */
static long g_cur, g_peak;
static pthread_mutex_t g_amu = PTHREAD_MUTEX_INITIALIZER;
static void mem_acct(long d) { pthread_mutex_lock(&g_amu); g_cur += d; if (g_cur > g_peak) g_peak = g_cur; pthread_mutex_unlock(&g_amu); }
void *ytc_malloc(size_t n) { size_t *p = malloc(n + 16); if (!p) return 0; *p = n; mem_acct((long)n); return (char *)p + 16; }
void *ytc_json_malloc(size_t n) { return ytc_malloc(n); }
void ytc_free(void *q) { if (!q) return; size_t *p = (size_t *)((char *)q - 16); mem_acct(-(long)*p); free(p); }
void *ytc_realloc(void *q, size_t n) {
	if (!q) return ytc_malloc(n);
	size_t *p = (size_t *)((char *)q - 16), old = *p;
	size_t *np = realloc(p, n + 16);
	if (!np) return 0;
	*np = n; mem_acct((long)n - (long)old);
	return (char *)np + 16;
}
long long ytc_now(void) { return (long long)time(0); }
void ytc_log(const char *m) { fprintf(stderr, "[ytc] %s\n", m); }
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
void ytc_lock(void) { pthread_mutex_lock(&g_mu); }
void ytc_unlock(void) { pthread_mutex_unlock(&g_mu); }
static void scratch_path(char *out, int max, const char *name) {
	const char *dir = getenv("YTC_SCRATCH");
	snprintf(out, max, "%s/ytc_%s", dir ? dir : "/tmp", name);
}
int ytc_file_write(const char *name, const void *data, int n) {
	char path[512];
	scratch_path(path, sizeof(path), name);
	FILE *f = fopen(path, "wb");
	if (!f) return -1;
	int ok = (int)fwrite(data, 1, n, f) == n;
	fclose(f);
	return ok ? 0 : -1;
}
void ytc_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
int ytc_file_append(const char *name, const void *data, int n) {
	char path[512];
	scratch_path(path, sizeof(path), name);
	FILE *f = fopen(path, "ab");
	if (!f) return -1;
	int ok = (int)fwrite(data, 1, n, f) == n;
	fclose(f);
	return ok ? 0 : -1;
}
int ytc_file_read(const char *name, long long off, void *dst, int n) {
	char path[512];
	scratch_path(path, sizeof(path), name);
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	fseek(f, off, SEEK_SET);
	int r = (int)fread(dst, 1, n, f);
	fclose(f);
	return r;
}
void *ytc_mutex_new(void) { pthread_mutex_t *m = malloc(sizeof(*m)); pthread_mutex_init(m, 0); return m; }
void ytc_mutex_lock(void *m) { pthread_mutex_lock(m); }
void ytc_mutex_unlock(void *m) { pthread_mutex_unlock(m); }
void ytc_mutex_free(void *m) { pthread_mutex_destroy(m); free(m); }

typedef struct { ytc_job_fn fn; void **args; int n, next; pthread_mutex_t mu; } pool;
static void *pool_worker(void *a) {
	pool *p = (pool *)a;
	for (;;) {
		pthread_mutex_lock(&p->mu);
		int i = p->next++;
		pthread_mutex_unlock(&p->mu);
		if (i >= p->n) return 0;
		p->fn(p->args[i]);
	}
}
void ytc_parallel(ytc_job_fn fn, void **args, int n, int workers) {
	pool p = {fn, args, n, 0, PTHREAD_MUTEX_INITIALIZER};
	if (workers > n) workers = n;
	if (workers < 1) workers = 1;
	pthread_t t[16];
	if (workers > 16) workers = 16;
	for (int i = 0; i < workers; i++) pthread_create(&t[i], 0, pool_worker, &p);
	for (int i = 0; i < workers; i++) pthread_join(t[i], 0);
}

typedef struct { char *p; size_t n; } mem;
static size_t on_data(char *d, size_t s, size_t n, void *u) {
	mem *m = (mem *)u;
	char *q = ytc_realloc(m->p, m->n + s * n + 1);
	if (!q) return 0;
	m->p = q;
	memcpy(m->p + m->n, d, s * n);
	m->n += s * n;
	m->p[m->n] = 0;
	return s * n;
}

int ytc_http(const char *method, const char *url, const ytc_header *hdrs, int nhdrs,
             const char *body, int body_len, int *status, char **out, int *out_len) {
	CURL *c = curl_easy_init();
	if (!c) return -1;
	mem m = {0, 0};
	struct curl_slist *hl = 0;
	char line[2048];
	for (int i = 0; i < nhdrs; i++) {
		snprintf(line, sizeof(line), "%s: %s", hdrs[i].name, hdrs[i].value);
		hl = curl_slist_append(hl, line);
	}
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
	curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L); /* googlevideo redirects range requests */
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
	if (!strcmp(method, "POST")) {
		curl_easy_setopt(c, CURLOPT_POST, 1L);
		curl_easy_setopt(c, CURLOPT_POSTFIELDS, body ? body : "");
		curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)(body ? body_len : 0));
	} else if (strcmp(method, "GET")) curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
	CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_slist_free_all(hl);
	curl_easy_cleanup(c);
	if (rc != CURLE_OK) { ytc_free(m.p); fprintf(stderr, "[http] %s -> %s\n", url, curl_easy_strerror(rc)); return -1; }
	if (!m.p) { m.p = ytc_malloc(1); m.p[0] = 0; }
	*status = (int)code;
	*out = m.p;
	*out_len = (int)m.n;
	return 0;
}

/* ------------------------------------------------------------------ server */
static void send_all(int fd, const char *p, size_t n) {
	while (n) { ssize_t w = send(fd, p, n, MSG_NOSIGNAL); if (w <= 0) return; p += w; n -= w; }
}

static void *serve(void *a) {
	int fd = (int)(long)a;
	char *req = malloc(65536);
	int len = 0, hdr_end = -1, clen = 0;
	while (len < 65535) {
		int r = recv(fd, req + len, 65535 - len, 0);
		if (r <= 0) break;
		len += r;
		req[len] = 0;
		if (hdr_end < 0) {
			char *e = strstr(req, "\r\n\r\n");
			if (e) {
				hdr_end = (int)(e - req) + 4;
				char *cl = strcasestr(req, "\r\nContent-Length:");
				if (cl && cl < e) clen = atoi(cl + 17);
			}
		}
		if (hdr_end >= 0 && len >= hdr_end + clen) break;
	}
	if (hdr_end < 0) { close(fd); free(req); return 0; }
	char method[8] = "", path[4096] = "", auth[1024] = "";
	sscanf(req, "%7s %4095s", method, path);
	char range[128] = "";
	char *rg = strcasestr(req, "\r\nRange:");
	if (rg && rg < req + hdr_end) { rg += 8; while (*rg == ' ') rg++; sscanf(rg, "%127[^\r]", range); }
	char *au = strcasestr(req, "\r\nAuthorization:");
	if (au) { au += 16; while (*au == ' ') au++; sscanf(au, "%1023[^\r]", auth); }
	char url[4200];
	snprintf(url, sizeof(url), "http://gdata.youtube.com%s", path);
	pthread_mutex_lock(&g_amu); long base = g_cur; g_peak = g_cur; pthread_mutex_unlock(&g_amu);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ytc_response r;
	ytc_handle(method, url, auth[0] ? auth : 0, range[0] ? range : 0, req + hdr_end, len - hdr_end, &r);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	char head[512];
	if (r.handled) {
		long long clen = r.media_len ? r.media_len : r.body_len;
		int hl = snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %lld\r\n%sConnection: close\r\n\r\n",
		                  r.status, r.content_type, clen, r.headers);
		send_all(fd, head, hl);
		if (strcmp(method, "HEAD")) {
			if (r.media) { /* stream it, like the Vita's ReadData loop */
				char *chunk = malloc(64 * 1024);
				long long pos = r.media_start, end = r.media_start + r.media_len;
				while (pos < end) {
					int want = end - pos < 64 * 1024 ? (int)(end - pos) : 64 * 1024;
					int n = ytc_media_read(r.media, pos, chunk, want);
					if (n <= 0) { fprintf(stderr, "media read %d at %lld\n", n, pos); break; }
					if (send(fd, chunk, n, MSG_NOSIGNAL) != n) break;
					pos += n;
				}
				free(chunk);
			} else send_all(fd, r.body, r.body_len);
		}
	} else {
		const char *m = "not handled by core\n";
		int hl = snprintf(head, sizeof(head), "HTTP/1.1 501 X\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", (int)strlen(m));
		send_all(fd, head, hl);
		send_all(fd, m, strlen(m));
	}
	fprintf(stderr, "%s %s -> %d %s (%d bytes, peak +%ldK, cached %ldK, %.2fs)\n", method, path, r.handled ? r.status : 501,
	        r.handled ? "" : "[unhandled]", r.body_len, (g_peak - base) / 1024, g_cur / 1024, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
	ytc_response_free(&r);
	close(fd);
	free(req);
	return 0;
}

int main(int argc, char **argv) {
	int port = argc > 1 ? atoi(argv[1]) : 8790;
	if (argc > 2) snprintf(ytc_cfg.server, sizeof(ytc_cfg.server), "%s", argv[2]);
	curl_global_init(CURL_GLOBAL_ALL);
	ytc_init();
	int s = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 32)) { perror("bind"); return 1; }
	fprintf(stderr, "ytc_host listening on 127.0.0.1:%d\n", port);
	for (;;) {
		int c = accept(s, 0, 0);
		if (c < 0) continue;
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_attr_setstacksize(&at, 256 * 1024); /* similar to what the Vita thread will get */
		pthread_create(&t, &at, serve, (void *)(long)c);
		pthread_attr_destroy(&at);
	}
}
