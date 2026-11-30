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
void *ytc_json_malloc(size_t n);          /* for parse trees (freed with ytc_free); may equal ytc_malloc */
long long ytc_now(void);                 /* unix time, seconds */
void ytc_sleep_ms(int ms);
void ytc_log(const char *msg);
extern volatile int ytc_rate_cleared;    /* the last rating request removed the rating */           /* one line */
void ytc_lock(void);                     /* global mutex for core caches */
void ytc_unlock(void);
/* scratch files (the remuxed MP4 header lives in one instead of in memory) */
int ytc_file_write(const char *name, const void *data, int n);           /* 0 or <0 (creates/truncates) */
int ytc_file_append(const char *name, const void *data, int n);          /* 0 or <0 */
int ytc_file_read(const char *name, long long off, void *dst, int n);    /* bytes read or <0 */
void *ytc_mutex_new(void);               /* a separate (non-recursive) mutex */
void ytc_mutex_lock(void *m);
void ytc_mutex_unlock(void *m);
void ytc_mutex_free(void *m);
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
	int play;           /* 1 = videos are remuxed by the core (/vp/ on gdata.youtube.com), 0 = served by `server` */
	char topics[128];
	int net_conns;      /* parallel connections the core may use (the platform's TLS budget) */   /* signed-out home feed: comma-separated searches (this week's most viewed) */
} ytc_config;

extern ytc_config ytc_cfg;
void ytc_init(void);

/* ------------------------------------------------------------------ requests */
typedef struct ytc_media ytc_media;  /* a remuxed video (media.c) */

/* Host of the video URLs the core hands out (play=1). Never resolved: the plugin
 * answers requests to it itself. */
#define YTC_MEDIA_HOST "ytrevive.local"
#define YTC_MEDIA_ORIGIN "http://" YTC_MEDIA_HOST

typedef struct {
	int handled;        /* 0 = core does not handle this request (forward it) */
	int status;
	const char *content_type;
	char *body;         /* ytc_malloc'd */
	int body_len;
	/* streamed body instead of `body`: bytes [media_start, media_start + media_len) of `media`,
	 * read with ytc_media_read(); released by ytc_response_free */
	ytc_media *media;
	long long media_start, media_len;
	char headers[512];  /* extra response header lines, "Name: value\r\n" each */
} ytc_response;

/* reads up to n bytes at off; returns bytes read (0 = end) or <0 on error. May block on the network. */
int ytc_media_read(ytc_media *m, long long off, char *dst, int n);

/* method "GET"/"POST"/..., url absolute (http://gdata.youtube.com/...),
 * auth / range = values of the Authorization / Range headers or NULL, body may be NULL. */
/* 1 if ytc_handle would answer this request itself (cheap, no network) */
int ytc_wants(const char *method, const char *url);
void ytc_handle(const char *method, const char *url, const char *auth, const char *range, const char *body, int body_len,
                ytc_response *resp);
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
