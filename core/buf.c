#include <string.h>
#include "ytc.h"

void buf_init(buf *b) { b->p = 0; b->len = b->cap = 0; }
void buf_free(buf *b) { if (b->p) ytc_free(b->p); buf_init(b); }

/* After a failed allocation the buffer stays failed (p = NULL, cap = -1): later
 * writes are ignored instead of retrying (and logging) the allocation each time. */
static void buf_reserve(buf *b, int extra) {
	if (b->cap < 0 || b->len + extra + 1 <= b->cap) return;
	int nc = b->cap ? b->cap : 256;
	while (nc < b->len + extra + 1) nc *= 2;
	char *np = (char *)ytc_realloc(b->p, nc);
	if (!np) { ytc_free(b->p); b->p = 0; b->len = 0; b->cap = -1; return; }
	b->p = np;
	b->cap = nc;
}

void buf_put(buf *b, const char *s, int n) {
	if (n <= 0) return;
	buf_reserve(b, n);
	if (b->cap < 0 || b->len + n + 1 > b->cap) return; /* out of memory */
	memcpy(b->p + b->len, s, n);
	b->len += n;
	b->p[b->len] = 0;
}
void buf_puts(buf *b, const char *s) { if (s) buf_put(b, s, (int)strlen(s)); }
void buf_putc(buf *b, char c) { buf_put(b, &c, 1); }

void buf_putll(buf *b, long long v) {
	char tmp[24];
	int i = 0, neg = v < 0;
	unsigned long long u = neg ? (unsigned long long)(-v) : (unsigned long long)v;
	do { tmp[i++] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) tmp[i++] = '-';
	while (i) buf_putc(b, tmp[--i]);
}

void buf_xml(buf *b, const char *s) {
	if (!s) return;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '&': buf_puts(b, "&amp;"); break;
		case '<': buf_puts(b, "&lt;"); break;
		case '>': buf_puts(b, "&gt;"); break;
		case '"': buf_puts(b, "&quot;"); break;
		case '\'': buf_puts(b, "&apos;"); break;
		default:
			if (*p < 0x20 && *p != '\n' && *p != '\t' && *p != '\r') break; /* invalid in XML 1.0 */
			buf_putc(b, (char)*p);
		}
	}
}

void buf_urlenc(buf *b, const char *s) {
	static const char hex[] = "0123456789ABCDEF";
	for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
		if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
		    *p == '-' || *p == '_' || *p == '.' || *p == '~') buf_putc(b, (char)*p);
		else { buf_putc(b, '%'); buf_putc(b, hex[*p >> 4]); buf_putc(b, hex[*p & 15]); }
	}
}

char *buf_take(buf *b) {
	if (!b->p) { buf_putc(b, 0); b->len = 0; }
	char *p = b->p;
	buf_init(b);
	return p;
}

char *ytc_strndup(const char *s, int n) {
	if (!s) return 0;
	char *p = (char *)ytc_malloc(n + 1);
	if (!p) return 0;
	memcpy(p, s, n);
	p[n] = 0;
	return p;
}
char *ytc_strdup(const char *s) { return s ? ytc_strndup(s, (int)strlen(s)) : 0; }

long long ytc_atoll(const char *s) {
	long long v = 0;
	int neg = 0;
	if (!s) return 0;
	while (*s == ' ') s++;
	if (*s == '-') { neg = 1; s++; }
	while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
	return neg ? -v : v;
}
