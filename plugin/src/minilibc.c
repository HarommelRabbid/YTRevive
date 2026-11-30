/* The few libc functions the core (and cJSON) need. The plugin links no libc. */
#include <psp2/kernel/clib.h>
#include <stddef.h>
#include <stdarg.h>

void *memcpy(void *d, const void *s, size_t n) { return sceClibMemcpy(d, s, n); }
void *memset(void *d, int c, size_t n) { return sceClibMemset(d, c, n); }
void *memmove(void *d, const void *s, size_t n) { return sceClibMemmove(d, s, n); }
int memcmp(const void *a, const void *b, size_t n) {
	const unsigned char *x = a, *y = b;
	for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
	return 0;
}
size_t strlen(const char *s) { const char *p = s; while (*p) p++; return (size_t)(p - s); }
int strcmp(const char *a, const char *b) {
	while (*a && *a == *b) { a++; b++; }
	return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
	for (; n; n--, a++, b++) {
		if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
		if (!*a) return 0;
	}
	return 0;
}
char *strpbrk(const char *s, const char *accept) {
	for (; *s; s++) for (const char *a = accept; *a; a++) if (*s == *a) return (char *)s;
	return 0;
}
char *strchr(const char *s, int c) {
	for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return 0; }
}
char *strrchr(const char *s, int c) {
	const char *r = 0;
	for (;; s++) { if (*s == (char)c) r = s; if (!*s) return (char *)r; }
}
char *strstr(const char *h, const char *n) {
	size_t nl = strlen(n);
	if (!nl) return (char *)h;
	for (; *h; h++) if (*h == *n && !strncmp(h, n, nl)) return (char *)h;
	return 0;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)); return r; }
char *strncpy(char *d, const char *s, size_t n) {
	size_t i = 0;
	for (; i < n && s[i]; i++) d[i] = s[i];
	for (; i < n; i++) d[i] = 0;
	return d;
}
char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }
char *strncat(char *d, const char *s, size_t n) {
	char *e = d + strlen(d);
	while (n-- && *s) *e++ = *s++;
	*e = 0;
	return d;
}

/* newlib's <ctype.h> macros index this table at c+1 */
#define U 01
#define L 02
#define N 04
#define S 010
#define P 020
#define C 040
#define X 0100
#define B 0200
const char _ctype_[1 + 256] = {
	0,
	C, C, C, C, C, C, C, C, C, C | S, C | S, C | S, C | S, C | S, C, C,
	C, C, C, C, C, C, C, C, C, C, C, C, C, C, C, C,
	S | B, P, P, P, P, P, P, P, P, P, P, P, P, P, P, P,
	N, N, N, N, N, N, N, N, N, N, P, P, P, P, P, P,
	P, U | X, U | X, U | X, U | X, U | X, U | X, U, U, U, U, U, U, U, U, U,
	U, U, U, U, U, U, U, U, U, U, U, P, P, P, P, P,
	P, L | X, L | X, L | X, L | X, L | X, L | X, L, L, L, L, L, L, L, L, L,
	L, L, L, L, L, L, L, L, L, L, L, P, P, P, P, C,
};
int tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int toupper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

double fabs(double x) { return x < 0 ? -x : x; }
double floor(double x) {
	if (x >= 9007199254740992.0 || x <= -9007199254740992.0) return x;
	long long i = (long long)x;
	return (double)(x < 0 && (double)i != x ? i - 1 : i);
}

double strtod(const char *s, char **end) {
	const char *p = s;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	int neg = 0;
	if (*p == '-' || *p == '+') neg = *p++ == '-';
	double v = 0;
	int digits = 0;
	while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); digits++; }
	if (*p == '.') {
		p++;
		double f = 0.1;
		while (*p >= '0' && *p <= '9') { v += (*p++ - '0') * f; f *= 0.1; digits++; }
	}
	if (!digits) { if (end) *end = (char *)s; return 0; }
	if (*p == 'e' || *p == 'E') {
		const char *q = p + 1;
		int eneg = 0, e = 0;
		if (*q == '-' || *q == '+') eneg = *q++ == '-';
		if (*q >= '0' && *q <= '9') {
			while (*q >= '0' && *q <= '9') { if (e < 400) e = e * 10 + (*q - '0'); q++; }
			double m = 1, b = 10;
			for (int k = e; k; k >>= 1, b *= b) if (k & 1) m *= b;
			v = eneg ? v / m : v * m;
			p = q;
		}
	}
	if (end) *end = (char *)p;
	return neg ? -v : v;
}

/* cJSON only formats numbers when printing JSON, which the core never does.
 * Integers are formatted exactly; other values with up to 6 decimals. */
int sprintf(char *out, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int r;
	if (fmt[0] == '%' && fmt[1] == 'd') r = sceClibSnprintf(out, 32, "%d", va_arg(ap, int));
	else {
		double d = va_arg(ap, double);
		long long i = (long long)d;
		if ((double)i == d) r = sceClibSnprintf(out, 32, "%lld", i);
		else {
			int neg = d < 0;
			if (neg) d = -d;
			long long ip = (long long)d, fp = (long long)((d - (double)ip) * 1000000.0 + 0.5);
			if (fp >= 1000000) { ip++; fp -= 1000000; }
			r = sceClibSnprintf(out, 32, "%s%lld.%06lld", neg ? "-" : "", ip, fp);
		}
	}
	va_end(ap);
	return r;
}
/* only used by cJSON as sscanf(str, "%lg", &d) */
int sscanf(const char *s, const char *fmt, ...) {
	(void)fmt;
	va_list ap;
	va_start(ap, fmt);
	double *d = va_arg(ap, double *);
	char *e;
	*d = strtod(s, &e);
	va_end(ap);
	return e != s;
}
