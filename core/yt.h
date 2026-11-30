#ifndef YT_H
#define YT_H
#include "ytc.h"
#include "cJSON.h"

typedef struct {
	char id[12];
	char channel_id[25];
	char *title, *author, *desc, *category;
	int duration;
	long long views, likes, dislikes, published;
	int live, is_short, enriched;
	char *favorite_id; /* not owned by caches */
} ytc_video;

typedef struct { ytc_video *v; int n, cap; } vlist;

void video_free(ytc_video *v);
void video_copy(ytc_video *dst, const ytc_video *src);
void vlist_init(vlist *l);
void vlist_free(vlist *l);
void vlist_push(vlist *l, const ytc_video *v);          /* deep copy */
int vlist_has(const vlist *l, const char *id);

/* json helpers */
cJSON *J(const cJSON *o, const char *key);
char *jtext(const cJSON *o);                              /* simpleText / runs / content, malloc'd ("" if none) */
const char *jstr(const cJSON *o, const char *key);       /* string item or NULL */
void jfind_all(const cJSON *o, const char *key, void (*cb)(const cJSON *, void *), void *ctx);
const cJSON *jfind(const cJSON *o, const char *key);     /* first match, depth-first */
int first_channel_id(const cJSON *o, char out[25]);

long long parse_count(const char *s);
int parse_duration(const char *s);
long long parse_ago(const char *s);
long long parse_date_text(const char *s);

/* InnerTube */
enum { CLIENT_WEB, CLIENT_TV, CLIENT_VISIONOS, CLIENT_ANDROID_VR };
cJSON *it_call(int client, const char *endpoint, const char *body_inner, const char *token, int *http_status);
cJSON *it_search(const char *q, const char *params, const char *gl);
cJSON *it_browse(const char *id, const char *params, const char *gl);
cJSON *it_continue(const char *endpoint, const char *token);
cJSON *it_next(const char *video_id);
cJSON *it_next_mask(const char *video_id, const char *mask); /* X-Goog-FieldMask */
cJSON *it_browse_mask(const char *id, const char *mask);
int it_has_visitor(void);
void it_ensure_visitor(void);
const char *it_vr_ua(void);       /* the android_vr client's (its stream URLs expect it) */
const char *it_vos_ua(void);      /* User-Agent the visionos client's stream URLs expect */

void extract_videos(const cJSON *root, vlist *out);
char *continuation_token(const cJSON *root);              /* malloc'd or NULL */
void enrich(vlist *l);                                     /* fills metadata in place (parallel) */
void meta_get(const char *id, ytc_video *out);             /* enriched copy for one id */

void json_escape(buf *b, const char *s);                 /* quoted JSON string */

/* auth.c */
void auth_start(ytc_response *resp);
void auth_token(ytc_response *resp, const char *body);
void auth_poll(ytc_response *resp, const char *sid);

void remember_name(const char *name, const char *cid);

/* media.c: remuxed videos (ytc_media is declared in ytc.h) */
void media_init(void);
void meta_clear(void);
void ytc_purge_caches(void); /* api.c: lists, comments, metadata (before a video build) */
ytc_media *media_get(const char *video_id, int hd); /* builds or reuses; NULL if not playable */
void media_release(ytc_media *m);
long long media_size(ytc_media *m);
ytc_media *media_build_urls(const char *video_url, long long video_index_end, const char *audio_url, long long audio_index_end);
int resolve_channel(const char *user, char out[25]);
#endif
