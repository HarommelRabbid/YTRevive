#ifndef GDATA_H
#define GDATA_H
#include "yt.h"

typedef struct { char *id, *text, *author; char channel_id[25]; long long published, likes, replies; } gd_comment;
typedef struct { char channel_id[25]; char *name, *description, *avatar; long long subscribers, videos, views; } gd_channel;
typedef struct { char *id, *title; char channel_id[25]; char thumb_video[12]; long long count; } gd_playlist;

extern const char *GD_NS;
void gd_iso(buf *b, long long t);
void gd_media_url(buf *b, const char *vid, int itag);
void gd_video_entry(buf *b, const ytc_video *v, int root, const char *favorite_id, int batch_code);
void gd_comment_entry(buf *b, const gd_comment *c, const char *video_id);
void gd_page_url(buf *b, const char *path, const char *query_wo_paging, int start, int per);
void gd_feed_begin(buf *b, const char *title, const char *feed_id, const char *kind, const char *path,
                   const char *query, int start, int per, long long total, int has_next);
void gd_feed_end(buf *b);
void gd_profile_entry(buf *b, const gd_channel *c);
void gd_playlist_entry(buf *b, const gd_playlist *p);
void gd_subscription_entry(buf *b, const gd_channel *c);
void gd_channel_entry(buf *b, const gd_channel *c);
void gd_error(buf *b, const char *code, const char *reason);
#endif
