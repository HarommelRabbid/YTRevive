/* YTRevive core: a portable C implementation of the GData v2 bridge.
 *
 * The core never touches platform APIs directly. A platform (the Vita plugin,
 * or the host test build) implements the functions in the "platform" section.
 * The core only uses a handful of libc functions (memcpy, memset, memcmp,
 * memmove, strlen, strcmp, strncmp, strchr, strstr); the Vita build provides
 * them in minilibc.c.
 */
#ifndef YTC_H
#define YTC_H

#include <stddef.h>

/* ------------------------------------------------------------------ platform */
typedef struct { const char *name, *value; } ytc_header;

/* Performs an HTTP(S) request. On success returns 0, sets *status and *out
 * (allocated with ytc_malloc, NUL-terminated, caller frees) / *out_len.
 * Returns <0 on transport errors. */
int ytc_http(const char *method, const char *url, const ytc_header *hdrs, int nhdrs,
             const char *body, int body_len, int *status, char **out, int *out_len);

void *ytc_malloc(size_t n);
void *ytc_realloc(void *p, size_t n);
void ytc_free(void *p);
long long ytc_now(void);                 /* unix time, seconds */
void ytc_log(const char *msg);           /* one line */
void ytc_lock(void);                     /* global mutex for core caches */
void ytc_unlock(void);
typedef void (*ytc_job_fn)(void *arg);
void ytc_parallel(ytc_job_fn fn, void **args, int n, int workers); /* runs fn(args[i]) for all i, returns when done */

/* ------------------------------------------------------------------ config */
typedef struct {
	char server[160];   /* optional bridge server (video/sign-in during phase 1), e.g. http://192.168.1.2:8787 */
	char region[3];     /* default gl */
	int hd;             /* offer itag 22 */
	int ryd;            /* likes/dislikes from returnyoutubedislikeapi.com */
	int enrich;         /* per-video metadata (description, exact views/date) */
	int workers;        /* parallel requests for enrichment */
} ytc_config;

extern ytc_config ytc_cfg;
void ytc_init(void);

/* ------------------------------------------------------------------ requests */
typedef struct {
	int handled;        /* 0 = core does not handle this request (forward it) */
	int status;
	const char *content_type;
	char *body;         /* ytc_malloc'd */
	int body_len;
} ytc_response;

/* method "GET"/"POST"/..., url absolute (http://gdata.youtube.com/...),
 * auth = value of the Authorization header or NULL, body may be NULL. */
/* 1 if ytc_handle would answer this request itself (cheap, no network) */
int ytc_wants(const char *method, const char *url);
void ytc_handle(const char *method, const char *url, const char *auth, const char *body, int body_len, ytc_response *resp);
void ytc_response_free(ytc_response *r);

/* ------------------------------------------------------------------ utilities shared by the core */
typedef struct { char *p; int len, cap; } buf;
void buf_init(buf *b);
void buf_free(buf *b);
void buf_put(buf *b, const char *s, int n);
void buf_puts(buf *b, const char *s);
void buf_putc(buf *b, char c);
void buf_putll(buf *b, long long v);
void buf_xml(buf *b, const char *s);     /* escaped text / attribute value (no quotes) */
void buf_urlenc(buf *b, const char *s);
char *buf_take(buf *b);                  /* returns the NUL-terminated string, resets b */

char *ytc_strdup(const char *s);
char *ytc_strndup(const char *s, int n);
long long ytc_atoll(const char *s);

#endif
