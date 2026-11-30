/* Pure string / URL logic of the plugin, kept free of Vita APIs so it can be
 * unit-tested on a PC (see tests/test_rewrite.c). The includer must provide
 * `g_server` (char[]) and a `log_printf(fmt, ...)` function or macro. */
#ifndef YTREVIVE_REWRITE_H
#define YTREVIVE_REWRITE_H

/* ------------------------------------------------------------------ */
/* small string helpers (no libc in a plugin)                          */
/* ------------------------------------------------------------------ */
static int s_len(const char *s) { int n = 0; if (!s) return 0; while (s[n]) n++; return n; }

static int s_starts(const char *s, const char *p) {
	while (*p) { if (*s++ != *p++) return 0; }
	return 1;
}

static int s_ieq_n(const char *a, const char *b, int n) {
	for (int i = 0; i < n; i++) {
		char x = a[i], y = b[i];
		if (x >= 'A' && x <= 'Z') x += 32;
		if (y >= 'A' && y <= 'Z') y += 32;
		if (x != y) return 0;
		if (!x) return 1;
	}
	return 1;
}

static __attribute__((unused)) void s_copy(char *dst, const char *src, int max) {
	int i = 0;
	for (; i < max - 1 && src[i]; i++) dst[i] = src[i];
	dst[i] = 0;
}

/* ------------------------------------------------------------------ */
/* URL rewriting                                                       */
/* ------------------------------------------------------------------ */
static const char *const k_hosts[] = {
	"gdata.youtube.com",   /* the whole GData v2 API                  */
	"www.google.com",      /* /youtube/accounts/registerDevice, ClientLogin */
	"accounts.google.com", /* /o/oauth2/token (and auth)              */
};

static int host_is_redirected(const char *h, int hl) {
	for (unsigned i = 0; i < sizeof(k_hosts) / sizeof(k_hosts[0]); i++) {
		int n = s_len(k_hosts[i]);
		if (n == hl && s_ieq_n(h, k_hosts[i], n)) return 1;
	}
	return 0;
}

static int needs_escape(unsigned char c) {
	return c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>' || c == '\\' ||
	       c == '^' || c == '`' || c == '{' || c == '|' || c == '}';
}

/* Appends src to dst (pos is updated), percent-escaping characters that are
 * not legal in a URL (author names with spaces, UTF-8 search terms...).
 * Returns 0 on overflow. */
static int append_escaped(char *dst, int *pos, int max, const char *src) {
	static const char hex[] = "0123456789ABCDEF";
	int p = *pos;
	for (; *src; src++) {
		unsigned char c = (unsigned char)*src;
		if (needs_escape(c)) {
			if (p + 3 >= max) return 0;
			dst[p++] = '%'; dst[p++] = hex[c >> 4]; dst[p++] = hex[c & 15];
		} else {
			if (p + 1 >= max) return 0;
			dst[p++] = (char)c;
		}
	}
	dst[p] = 0;
	*pos = p;
	return 1;
}

static int append_raw(char *dst, int *pos, int max, const char *src) {
	int p = *pos;
	for (; *src; src++) { if (p + 1 >= max) return 0; dst[p++] = *src; }
	dst[p] = 0;
	*pos = p;
	return 1;
}

#define URLBUF_SIZE 2048
#define URLBUF_COUNT 16
static char g_urlbufs[URLBUF_COUNT][URLBUF_SIZE];
static volatile unsigned int g_urlbuf_idx;

static char *urlbuf_get(void) {
	unsigned int i = __atomic_fetch_add(&g_urlbuf_idx, 1, __ATOMIC_RELAXED);
	return g_urlbufs[i % URLBUF_COUNT];
}

/* Returns either the original url or a rewritten copy. */
static const char *rewrite_url(const char *url) {
	if (!url || !g_server[0]) return url;
	const char *p;
	if (s_starts(url, "http://")) p = url + 7;
	else if (s_starts(url, "https://")) p = url + 8;
	else return url;

	int hl = 0;
	while (p[hl] && p[hl] != '/' && p[hl] != ':' && p[hl] != '?') hl++;
	if (!host_is_redirected(p, hl)) return url;

	const char *rest = p + hl;
	if (*rest == ':') { while (*rest && *rest != '/' && *rest != '?') rest++; } /* drop original port */

	char *out = urlbuf_get();
	int pos = 0;
	if (!append_raw(out, &pos, URLBUF_SIZE, g_server)) return url;
	if (*rest != '/' && !append_raw(out, &pos, URLBUF_SIZE, "/")) return url;
	if (!append_escaped(out, &pos, URLBUF_SIZE, rest)) return url;

	log_printf("[http] %s -> %s", url, out);
	return out;
}

#endif
