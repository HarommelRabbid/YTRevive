/* GData v2 Atom builders (port of server/ytrevive/gdata.py) */
#include <string.h>
#include "gdata.h"

#define GDATA "http://gdata.youtube.com"
const char *GD_NS = "xmlns='http://www.w3.org/2005/Atom' xmlns:media='http://search.yahoo.com/mrss/' "
                    "xmlns:openSearch='http://a9.com/-/spec/opensearch/1.1/' xmlns:gd='http://schemas.google.com/g/2005' "
                    "xmlns:yt='http://gdata.youtube.com/schemas/2007' xmlns:batch='http://schemas.google.com/gdata/batch'";

static void put2(buf *b, int v) { buf_putc(b, (char)('0' + v / 10 % 10)); buf_putc(b, (char)('0' + v % 10)); }

void gd_iso(buf *b, long long t) {
	if (t <= 0) t = 1114214400; /* 2005-04-23 */
	long long z = t / 86400, secs = t % 86400;
	z += 719468;
	long long era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	long long y = (long long)yoe + era * 400;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	unsigned d = doy - (153 * mp + 2) / 5 + 1;
	unsigned m = mp < 10 ? mp + 3 : mp - 9;
	y += m <= 2;
	buf_putll(b, y); buf_putc(b, '-'); put2(b, (int)m); buf_putc(b, '-'); put2(b, (int)d);
	buf_putc(b, 'T'); put2(b, (int)(secs / 3600)); buf_putc(b, ':'); put2(b, (int)(secs / 60 % 60));
	buf_putc(b, ':'); put2(b, (int)(secs % 60)); buf_puts(b, ".000Z");
}

static void attr(buf *b, const char *name, const char *val) {
	buf_putc(b, ' '); buf_puts(b, name); buf_puts(b, "='"); buf_xml(b, val); buf_putc(b, '\'');
}
static void tag(buf *b, const char *name, const char *text) {
	buf_putc(b, '<'); buf_puts(b, name); buf_putc(b, '>'); buf_xml(b, text);
	buf_puts(b, "</"); buf_puts(b, name); buf_putc(b, '>');
}
static const char *uid_of(const char *cid) { return (cid && !strncmp(cid, "UC", 2)) ? cid + 2 : (cid ? cid : ""); }

void gd_media_url(buf *b, const char *vid, int itag) {
	/* With play=1 the plugin serves the video itself. Not on gdata.youtube.com: the app
	 * fetches URLs on that host with its API client, not with the player's downloader. */
	buf_puts(b, ytc_cfg.play ? YTC_MEDIA_ORIGIN : ytc_cfg.server);
	buf_puts(b, "/vp/"); buf_puts(b, vid); buf_putc(b, '/'); buf_putll(b, itag);
	buf_puts(b, "?itag="); buf_putll(b, itag); buf_puts(b, "&type=video%2Fmp4%3B");
}

/* YouTube category name -> GData term (the terms categories.cat lists) */
static const char *category_term(const char *label) {
	static const char *const M[][2] = {
		{"Film & Animation", "Film"}, {"Autos & Vehicles", "Autos"}, {"Music", "Music"}, {"Pets & Animals", "Animals"},
		{"Sports", "Sports"}, {"Travel & Events", "Travel"}, {"Gaming", "Games"}, {"People & Blogs", "People"},
		{"Comedy", "Comedy"}, {"Entertainment", "Entertainment"}, {"News & Politics", "News"}, {"Howto & Style", "Howto"},
		{"Education", "Education"}, {"Science & Technology", "Tech"}, {"Nonprofits & Activism", "Nonprofit"},
	};
	for (unsigned i = 0; i < sizeof(M) / sizeof(M[0]); i++) if (!strcmp(label, M[i][0])) return M[i][1];
	return "Entertainment";
}

void gd_video_entry(buf *b, const ytc_video *v, int root, const char *favorite_id, int batch_code) {
	const char *vid = v->id;
	const char *cid = v->channel_id;
	const char *author = (v->author && *v->author) ? v->author : "YouTube";
	const char *cat = (v->category && *v->category) ? v->category : "Entertainment";
	long long raters = v->likes + v->dislikes;
	buf_puts(b, "<entry");
	if (root) { buf_putc(b, ' '); buf_puts(b, GD_NS); }
	buf_puts(b, " gd:etag='W/&quot;"); buf_puts(b, vid); buf_puts(b, ".&quot;'>");
	if (favorite_id) { buf_puts(b, "<id>tag:youtube.com,2008:favorite:"); buf_xml(b, favorite_id); buf_puts(b, "</id>"); }
	else { buf_puts(b, "<id>tag:youtube.com,2008:video:"); buf_puts(b, vid); buf_puts(b, "</id>"); }
	if (batch_code) {
		buf_puts(b, "<batch:status code='"); buf_putll(b, batch_code);
		buf_puts(b, batch_code == 200 ? "' reason='Success'/>" : "' reason='Not found'/>");
		buf_puts(b, "<batch:operation type='query'/>");
	}
	buf_puts(b, "<published>"); gd_iso(b, v->published); buf_puts(b, "</published><updated>"); gd_iso(b, v->published); buf_puts(b, "</updated>");
	if (favorite_id) tag(b, "yt:favoriteId", favorite_id);
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#video'/>");
	buf_puts(b, "<category scheme='http://gdata.youtube.com/schemas/2007/categories.cat'"); attr(b, "term", category_term(cat)); attr(b, "label", cat); buf_puts(b, "/>");
	tag(b, "title", (v->title && *v->title) ? v->title : "(untitled)");
	buf_puts(b, "<content type='application/x-shockwave-flash' src='http://www.youtube.com/v/"); buf_puts(b, vid);
	buf_puts(b, "?version=3&amp;f=videos&amp;app=youtube_gdata'/>");
	buf_puts(b, "<link rel='alternate' type='text/html' href='http://www.youtube.com/watch?v="); buf_puts(b, vid); buf_puts(b, "&amp;feature=youtube_gdata'/>");
	buf_puts(b, "<link rel='http://gdata.youtube.com/schemas/2007#video.related' type='application/atom+xml' href='" GDATA "/feeds/api/videos/");
	buf_puts(b, vid); buf_puts(b, "/related?v=2'/>");
	buf_puts(b, "<link rel='http://gdata.youtube.com/schemas/2007#mobile' type='text/html' href='http://m.youtube.com/details?v=");
	buf_puts(b, vid); buf_puts(b, "'/>");
	buf_puts(b, "<link rel='http://gdata.youtube.com/schemas/2007#uploader' type='application/atom+xml' href='" GDATA "/feeds/api/users/");
	buf_xml(b, cid[0] ? cid : "unknown"); buf_puts(b, "?v=2'/>");
	if (favorite_id) {
		buf_puts(b, "<link rel='edit' type='application/atom+xml' href='" GDATA "/feeds/api/users/default/favorites/"); buf_xml(b, favorite_id); buf_puts(b, "?v=2'/>");
	}
	buf_puts(b, "<link rel='self' type='application/atom+xml' href='" GDATA "/feeds/api/videos/"); buf_puts(b, vid); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<author>"); tag(b, "name", author);
	buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, cid[0] ? cid : "unknown"); buf_puts(b, "</uri>");
	tag(b, "yt:userId", uid_of(cid)); buf_puts(b, "</author>");
	/* same set as the bridge server; 'syndicate' allows playback outside the website (devices) */
	buf_puts(b, "<yt:accessControl action='comment' permission='allowed'/><yt:accessControl action='commentVote' permission='allowed'/>"
	            "<yt:accessControl action='rate' permission='allowed'/><yt:accessControl action='embed' permission='allowed'/>"
	            "<yt:accessControl action='list' permission='allowed'/><yt:accessControl action='syndicate' permission='allowed'/>");
	buf_puts(b, "<gd:comments><gd:feedLink rel='http://gdata.youtube.com/schemas/2007#comments' href='" GDATA "/feeds/api/videos/");
	buf_puts(b, vid); buf_puts(b, "/comments?v=2' countHint='0'/></gd:comments>");
	buf_puts(b, "<media:group>");
	buf_puts(b, "<media:category scheme='http://gdata.youtube.com/schemas/2007/categories.cat'"); attr(b, "label", cat); buf_putc(b, '>');
	buf_xml(b, cat); buf_puts(b, "</media:category>");
	if (!v->live && (ytc_cfg.play || ytc_cfg.server[0])) {
		for (int i = 0; i < (ytc_cfg.hd ? 2 : 1); i++) {
			int itag = i ? 22 : 18;
			buf_puts(b, "<media:content url='"); { buf u; buf_init(&u); gd_media_url(&u, vid, itag); buf_xml(b, u.p); buf_free(&u); }
			buf_puts(b, "' type='video/mp4' medium='video' isDefault='"); buf_puts(b, i ? "false" : "true");
			buf_puts(b, "' expression='full' duration='"); buf_putll(b, v->duration); buf_puts(b, "' yt:format='"); buf_puts(b, i ? "8" : "3"); buf_puts(b, "'/>");
		}
	}
	buf_puts(b, "<media:credit role='uploader' scheme='urn:youtube'"); attr(b, "yt:display", author); buf_putc(b, '>'); buf_xml(b, cid); buf_puts(b, "</media:credit>");
	buf_puts(b, "<media:description type='plain'>"); buf_xml(b, v->desc); buf_puts(b, "</media:description>");
	buf_puts(b, "<media:keywords></media:keywords>");
	buf_puts(b, "<media:license type='text/html' href='http://www.youtube.com/t/terms'>youtube</media:license>");
	buf_puts(b, "<media:player url='http://www.youtube.com/watch?v="); buf_puts(b, vid); buf_puts(b, "&amp;feature=youtube_gdata_player'/>");
	static const struct { const char *n; int w, h; } th[] = {{"default", 120, 90}, {"mqdefault", 320, 180}, {"hqdefault", 480, 360}, {"sddefault", 640, 480}};
	for (int i = 0; i < 4; i++) {
		buf_puts(b, "<media:thumbnail url='http://i.ytimg.com/vi/"); buf_puts(b, vid); buf_putc(b, '/'); buf_puts(b, th[i].n);
		buf_puts(b, ".jpg' height='"); buf_putll(b, th[i].h); buf_puts(b, "' width='"); buf_putll(b, th[i].w);
		buf_puts(b, "' yt:name='"); buf_puts(b, th[i].n); buf_puts(b, "'/>");
	}
	buf_puts(b, "<media:title type='plain'>"); buf_xml(b, v->title); buf_puts(b, "</media:title>");
	buf_puts(b, "<yt:duration seconds='"); buf_putll(b, v->duration); buf_puts(b, "'/>");
	buf_puts(b, "<yt:uploaded>"); gd_iso(b, v->published); buf_puts(b, "</yt:uploaded>");
	tag(b, "yt:uploaderId", cid); tag(b, "yt:videoid", vid);
	buf_puts(b, "</media:group>");
	if (raters) {
		long long avg_milli = 1000 + 4000 * v->likes / raters; /* 1..5 scale */
		buf_puts(b, "<gd:rating average='"); buf_putll(b, avg_milli / 1000); buf_putc(b, '.');
		buf_putll(b, (avg_milli % 1000) / 100); buf_putll(b, (avg_milli % 100) / 10); buf_putll(b, avg_milli % 10);
		buf_puts(b, "' max='5' min='1' numRaters='"); buf_putll(b, raters); buf_puts(b, "' rel='http://schemas.google.com/g/2005#overall'/>");
	}
	buf_puts(b, "<yt:statistics favoriteCount='0' viewCount='"); buf_putll(b, v->views); buf_puts(b, "'/>");
	buf_puts(b, "<yt:rating numDislikes='"); buf_putll(b, v->dislikes); buf_puts(b, "' numLikes='"); buf_putll(b, v->likes); buf_puts(b, "'/>");
	buf_puts(b, "</entry>");
}

void gd_comment_entry(buf *b, const gd_comment *c, const char *video_id) {
	const char *cid = c->channel_id;
	buf_puts(b, "<entry><id>tag:youtube.com,2008:video:"); buf_puts(b, video_id); buf_puts(b, ":comment:"); buf_xml(b, c->id); buf_puts(b, "</id>");
	buf_puts(b, "<published>"); gd_iso(b, c->published); buf_puts(b, "</published><updated>"); gd_iso(b, c->published); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#comment'/>");
	/* title: first line, up to ~40 bytes, cut on a UTF-8 boundary */
	int n = 0;
	const char *t = c->text ? c->text : "";
	while (t[n] && t[n] != '\n' && n < 40) n++;
	while (n > 0 && t[n] && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
	char *title = ytc_strndup(t, n);
	tag(b, "title", title);
	ytc_free(title);
	tag(b, "content", t);
	buf_puts(b, "<author>"); tag(b, "name", c->author && *c->author ? c->author : "YouTube user");
	buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, uid_of(cid)); buf_puts(b, "</uri>");
	tag(b, "yt:userId", uid_of(cid)); buf_puts(b, "</author>");
	tag(b, "yt:channelId", cid);
	buf_puts(b, "<yt:replyCount>"); buf_putll(b, c->replies); buf_puts(b, "</yt:replyCount>");
	buf_puts(b, "<yt:statistics viewCount='0' likeCount='"); buf_putll(b, c->likes); buf_puts(b, "'/>");
	buf_puts(b, "</entry>");
}

void gd_page_url(buf *b, const char *path, const char *query_wo_paging, int start, int per) {
	buf_puts(b, GDATA); buf_puts(b, path); buf_putc(b, '?');
	if (query_wo_paging && *query_wo_paging) { buf_puts(b, query_wo_paging); buf_putc(b, '&'); }
	buf_puts(b, "start-index="); buf_putll(b, start); buf_puts(b, "&max-results="); buf_putll(b, per);
}

void gd_feed_begin(buf *b, const char *title, const char *feed_id, const char *kind, const char *path,
                   const char *query, int start, int per, long long total, int has_next) {
	buf_puts(b, "<?xml version='1.0' encoding='UTF-8'?><feed "); buf_puts(b, GD_NS); buf_putc(b, '>');
	tag(b, "id", feed_id);
	buf_puts(b, "<updated>"); gd_iso(b, ytc_now()); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#");
	buf_puts(b, kind); buf_puts(b, "'/>");
	tag(b, "title", title);
	buf_puts(b, "<logo>http://www.gstatic.com/youtube/img/logo.png</logo>");
	buf u; buf_init(&u);
	gd_page_url(&u, path, query, start, per);
	buf_puts(b, "<link rel='self' type='application/atom+xml' href='"); buf_xml(b, u.p); buf_puts(b, "'/>");
	if (start > 1) {
		u.len = 0; gd_page_url(&u, path, query, start - per > 1 ? start - per : 1, per);
		buf_puts(b, "<link rel='previous' type='application/atom+xml' href='"); buf_xml(b, u.p); buf_puts(b, "'/>");
		buf_puts(b, "<link rel='prev' type='application/atom+xml' href='"); buf_xml(b, u.p); buf_puts(b, "'/>");
	}
	if (has_next) {
		u.len = 0; gd_page_url(&u, path, query, start + per, per);
		buf_puts(b, "<link rel='next' type='application/atom+xml' href='"); buf_xml(b, u.p); buf_puts(b, "'/>");
	}
	buf_free(&u);
	buf_puts(b, "<author><name>YouTube</name><uri>http://www.youtube.com/</uri></author>");
	buf_puts(b, "<generator version='2.1' uri='http://gdata.youtube.com'>YouTube data API</generator>");
	const char *n1[] = {"totalResults", "total_results"}, *n2[] = {"startIndex", "start_index"}, *n3[] = {"itemsPerPage", "items_per_page"};
	for (int i = 0; i < 2; i++) {
		buf_puts(b, "<openSearch:"); buf_puts(b, n1[i]); buf_putc(b, '>'); buf_putll(b, total); buf_puts(b, "</openSearch:"); buf_puts(b, n1[i]); buf_putc(b, '>');
		buf_puts(b, "<openSearch:"); buf_puts(b, n2[i]); buf_putc(b, '>'); buf_putll(b, start); buf_puts(b, "</openSearch:"); buf_puts(b, n2[i]); buf_putc(b, '>');
		buf_puts(b, "<openSearch:"); buf_puts(b, n3[i]); buf_putc(b, '>'); buf_putll(b, per); buf_puts(b, "</openSearch:"); buf_puts(b, n3[i]); buf_putc(b, '>');
	}
}
void gd_feed_end(buf *b) { buf_puts(b, "</feed>"); }

void gd_profile_entry(buf *b, const gd_channel *c) {
	const char *uid = uid_of(c->channel_id);
	const char *name = c->name && *c->name ? c->name : "YouTube user";
	buf_puts(b, "<?xml version='1.0' encoding='UTF-8'?><entry "); buf_puts(b, GD_NS); buf_putc(b, '>');
	buf_puts(b, "<id>tag:youtube.com,2008:user:"); buf_xml(b, uid); buf_puts(b, "</id>");
	buf_puts(b, "<published>"); gd_iso(b, ytc_now()); buf_puts(b, "</published><updated>"); gd_iso(b, ytc_now()); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#userProfile'/>");
	tag(b, "title", name);
	tag(b, "summary", c->description);
	buf_puts(b, "<content type='text'>"); buf_xml(b, c->description); buf_puts(b, "</content>");
	buf_puts(b, "<link rel='self' type='application/atom+xml' href='" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<author>"); tag(b, "name", name); buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "</uri>");
	tag(b, "yt:userId", uid); buf_puts(b, "</author>");
	tag(b, "yt:channelId", c->channel_id);
	tag(b, "yt:description", c->description);
	tag(b, "yt:aboutMe", c->description);
	buf_puts(b, "<gd:feedLink rel='http://gdata.youtube.com/schemas/2007#user.uploads' href='" GDATA "/feeds/api/users/"); buf_xml(b, uid);
	buf_puts(b, "/uploads?v=2' countHint='"); buf_putll(b, c->videos); buf_puts(b, "'/>");
	buf_puts(b, "<yt:statistics lastWebAccess='"); gd_iso(b, ytc_now()); buf_puts(b, "' subscriberCount='"); buf_putll(b, c->subscribers);
	buf_puts(b, "' videoWatchCount='0' viewCount='"); buf_putll(b, c->views);
	buf_puts(b, "' totalUploadViews='"); buf_putll(b, c->views); buf_puts(b, "'/>");
	buf_puts(b, "<media:thumbnail url='"); buf_xml(b, c->avatar); buf_puts(b, "'/>");
	buf_puts(b, "<yt:username"); attr(b, "display", name); buf_putc(b, '>'); buf_xml(b, uid); buf_puts(b, "</yt:username>");
	buf_puts(b, "</entry>");
}

void gd_playlist_entry(buf *b, const gd_playlist *p) {
	const char *uid = uid_of(p->channel_id);
	buf_puts(b, "<entry><id>tag:youtube.com,2008:user:"); buf_xml(b, uid); buf_puts(b, ":playlist:"); buf_xml(b, p->id); buf_puts(b, "</id>");
	buf_puts(b, "<published>"); gd_iso(b, ytc_now()); buf_puts(b, "</published><updated>"); gd_iso(b, ytc_now()); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#playlistLink'/>");
	tag(b, "title", p->title); buf_puts(b, "<summary/>");
	buf_puts(b, "<content type='application/atom+xml;type=feed' src='" GDATA "/feeds/api/playlists/"); buf_xml(b, p->id); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<link rel='edit' type='application/atom+xml' href='" GDATA "/feeds/api/users/"); buf_xml(b, uid);
	buf_puts(b, "/playlists/"); buf_xml(b, p->id); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<author>"); tag(b, "name", uid); buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "</uri></author>");
	buf_puts(b, "<yt:countHint>"); buf_putll(b, p->count); buf_puts(b, "</yt:countHint><media:group>");
	if (p->thumb_video[0]) {
		static const char *names[] = {"default", "mqdefault", "hqdefault"};
		for (int i = 0; i < 3; i++) {
			buf_puts(b, "<media:thumbnail url='http://i.ytimg.com/vi/"); buf_puts(b, p->thumb_video); buf_putc(b, '/');
			buf_puts(b, names[i]); buf_puts(b, ".jpg' yt:name='"); buf_puts(b, names[i]); buf_puts(b, "'/>");
		}
	}
	buf_puts(b, "<yt:duration seconds='0'/>"); tag(b, "yt:videoid", p->thumb_video); buf_puts(b, "</media:group>");
	tag(b, "yt:playlistId", p->id);
	buf_puts(b, "</entry>");
}

void gd_error(buf *b, const char *code, const char *reason) {
	buf_puts(b, "<?xml version='1.0' encoding='UTF-8'?><errors xmlns='http://schemas.google.com/g/2005'><error><domain>yt:service</domain>");
	tag(b, "code", code); tag(b, "internalReason", reason);
	buf_puts(b, "</error></errors>");
}

void gd_subscription_entry(buf *b, const gd_channel *c) {
	const char *uid = uid_of(c->channel_id);
	const char *name = c->name && *c->name ? c->name : uid;
	buf_puts(b, "<entry><id>tag:youtube.com,2008:user:default:subscription:"); buf_xml(b, c->channel_id); buf_puts(b, "</id>");
	buf_puts(b, "<published>"); gd_iso(b, ytc_now()); buf_puts(b, "</published><updated>"); gd_iso(b, ytc_now()); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#subscription'/>");
	buf_puts(b, "<category scheme='http://gdata.youtube.com/schemas/2007/subscriptiontypes.cat' term='channel'/>");
	buf_puts(b, "<title>Activity of: "); buf_xml(b, name); buf_puts(b, "</title>");
	buf_puts(b, "<content type='application/atom+xml;type=feed' src='" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "/uploads?v=2'/>");
	buf_puts(b, "<link rel='related' type='application/atom+xml' href='" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<link rel='alternate' type='text/html' href='http://www.youtube.com/channel/"); buf_xml(b, c->channel_id); buf_puts(b, "'/>");
	buf_puts(b, "<link rel='self' type='application/atom+xml' href='" GDATA "/feeds/api/users/default/subscriptions/"); buf_xml(b, c->channel_id); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<link rel='edit' type='application/atom+xml' href='" GDATA "/feeds/api/users/default/subscriptions/"); buf_xml(b, c->channel_id); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<author>"); tag(b, "name", name); buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "</uri>");
	tag(b, "yt:userId", uid); buf_puts(b, "</author>");
	tag(b, "yt:channelId", c->channel_id);
	buf_puts(b, "<yt:countHint>"); buf_putll(b, c->videos); buf_puts(b, "</yt:countHint>");
	buf_puts(b, "<media:thumbnail url='"); buf_xml(b, c->avatar); buf_puts(b, "'/>");
	buf_puts(b, "<yt:username"); attr(b, "display", name); buf_putc(b, '>'); buf_xml(b, uid); buf_puts(b, "</yt:username>");
	buf_puts(b, "<yt:unreadCount>0</yt:unreadCount></entry>");
}

/* an entry of a channel feed (channel search, channelstandardfeeds) */
void gd_channel_entry(buf *b, const gd_channel *c) {
	const char *uid = uid_of(c->channel_id);
	const char *name = c->name && *c->name ? c->name : uid;
	buf_puts(b, "<entry><id>tag:youtube.com,2008:channel:"); buf_xml(b, uid); buf_puts(b, "</id>");
	buf_puts(b, "<updated>"); gd_iso(b, ytc_now()); buf_puts(b, "</updated>");
	buf_puts(b, "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#channel'/>");
	tag(b, "title", name);
	tag(b, "summary", c->description ? c->description : "");
	buf_puts(b, "<link rel='alternate' type='text/html' href='http://www.youtube.com/channel/"); buf_xml(b, c->channel_id); buf_puts(b, "'/>");
	buf_puts(b, "<link rel='self' type='application/atom+xml' href='" GDATA "/feeds/api/channels/"); buf_xml(b, uid); buf_puts(b, "?v=2'/>");
	buf_puts(b, "<author>"); tag(b, "name", name); buf_puts(b, "<uri>" GDATA "/feeds/api/users/"); buf_xml(b, uid); buf_puts(b, "</uri>");
	tag(b, "yt:userId", uid); buf_puts(b, "</author>");
	tag(b, "yt:channelId", c->channel_id);
	buf_puts(b, "<gd:feedLink rel='http://gdata.youtube.com/schemas/2007#user.uploads' href='" GDATA "/feeds/api/users/"); buf_xml(b, uid);
	buf_puts(b, "/uploads?v=2' countHint='"); buf_putll(b, c->videos); buf_puts(b, "'/>");
	buf_puts(b, "<yt:channelStatistics subscriberCount='"); buf_putll(b, c->subscribers); buf_puts(b, "' viewCount='"); buf_putll(b, c->views); buf_puts(b, "'/>");
	buf_puts(b, "<media:thumbnail url='"); buf_xml(b, c->avatar); buf_puts(b, "'/>");
	buf_puts(b, "<media:group><media:thumbnail url='"); buf_xml(b, c->avatar); buf_puts(b, "' height='88' width='88'/></media:group>");
	buf_puts(b, "</entry>");
}
