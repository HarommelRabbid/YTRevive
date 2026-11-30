/* Request router (port of the phase-1 part of server/ytrevive/app.py) */
#include <string.h>
#include "gdata.h"

ytc_config ytc_cfg = {"", "", 1, 1, 1, 4, 1, "cars,car review,technology,tech review", 3};

/* ------------------------------------------------------------------ url helpers */
typedef struct { char path[512]; char query[1024]; } req_url;

static int hexv(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}
static void url_decode(char *s, int plus) {
	char *o = s;
	for (; *s; s++) {
		if (*s == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) { *o++ = (char)(hexv(s[1]) * 16 + hexv(s[2])); s += 2; }
		else if (plus && *s == '+') *o++ = ' ';
		else *o++ = *s;
	}
	*o = 0;
}

static void parse_url(const char *url, req_url *u) {
	const char *p = url;
	if (!strncmp(p, "http://", 7)) p += 7;
	else if (!strncmp(p, "https://", 8)) p += 8;
	while (*p && *p != '/') p++;
	const char *q = strchr(p, '?');
	int pl = q ? (int)(q - p) : (int)strlen(p);
	if (pl >= (int)sizeof(u->path)) pl = sizeof(u->path) - 1;
	memcpy(u->path, p, pl);
	u->path[pl] = 0;
	url_decode(u->path, 0);
	u->query[0] = 0;
	if (q) { strncpy(u->query, q + 1, sizeof(u->query) - 1); u->query[sizeof(u->query) - 1] = 0; }
}

/* value of query parameter (decoded) into out; returns 1 if present */
static int qget(const char *query, const char *key, char *out, int max) {
	int kl = (int)strlen(key);
	const char *p = query;
	while (p && *p) {
		const char *amp = strchr(p, '&');
		int sl = amp ? (int)(amp - p) : (int)strlen(p);
		if (sl > kl && p[kl] == '=' && !strncmp(p, key, kl)) {
			int vl = sl - kl - 1;
			if (vl >= max) vl = max - 1;
			memcpy(out, p + kl + 1, vl);
			out[vl] = 0;
			url_decode(out, 1);
			return 1;
		}
		p = amp ? amp + 1 : 0;
	}
	out[0] = 0;
	return 0;
}

/* query without start-index / max-results, kept raw */
static void query_wo_paging(const char *query, buf *out) {
	const char *p = query;
	while (p && *p) {
		const char *amp = strchr(p, '&');
		int sl = amp ? (int)(amp - p) : (int)strlen(p);
		if (strncmp(p, "start-index=", 12) && strncmp(p, "max-results=", 12) && sl) {
			if (out->len) buf_putc(out, '&');
			buf_put(out, p, sl);
		}
		p = amp ? amp + 1 : 0;
	}
	if (!out->p) buf_puts(out, "");
}

static void paging(const char *query, int *start, int *per) {
	char v[16];
	*start = qget(query, "start-index", v, sizeof(v)) ? (int)ytc_atoll(v) : 1;
	*per = qget(query, "max-results", v, sizeof(v)) ? (int)ytc_atoll(v) : 25;
	if (*start < 1) *start = 1;
	if (*per < 1) *per = 1;
	if (*per > 50) *per = 50;
}

/* ------------------------------------------------------------------ responses */
static void resp_xml(ytc_response *r, int status, buf *b) {
	r->handled = 1;
	r->status = status;
	r->content_type = "application/atom+xml; charset=UTF-8";
	r->body_len = b->len;
	r->body = buf_take(b);
}
static void resp_error(ytc_response *r, int status, const char *code, const char *reason) {
	buf b; buf_init(&b);
	gd_error(&b, code, reason);
	resp_xml(r, status, &b);
	r->content_type = "application/vnd.google.gdata.error+xml";
}
void ytc_response_free(ytc_response *r) {
	ytc_free(r->body);
	r->body = 0;
	if (r->media) { media_release(r->media); r->media = 0; }
}

/* ------------------------------------------------------------------ video (/vp/ID/itag) */
static int parse_range(const char *h, long long size, long long *a, long long *b) {
	if (!h || strncmp(h, "bytes=", 6)) return 0;
	const char *p = h + 6, *dash = strchr(p, '-');
	if (!dash) return 0;
	if (dash == p) { long long n = ytc_atoll(dash + 1); if (n <= 0) return 0; *a = size > n ? size - n : 0; *b = size - 1; return 1; }
	*a = ytc_atoll(p);
	*b = dash[1] >= '0' && dash[1] <= '9' ? ytc_atoll(dash + 1) : size - 1;
	if (*b >= size) *b = size - 1;
	return *a <= *b ? 1 : -1;
}

/* RFC 1123 date, e.g. "Mon, 30 Nov 2026 09:05:00 GMT" */
static void http_date(buf *b, long long t) {
	static const char *const D[] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};
	static const char *const M[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	long long days = t / 86400, sec = t % 86400;
	const char *dow = D[days % 7];
	/* civil from days (Howard Hinnant) */
	long long z = days + 719468, era = z / 146097, doe = z - era * 146097;
	long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, y = yoe + era * 400;
	long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	long long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
	if (m <= 2) y++;
	char tmp[40];
	int i = 0;
	const char *p = dow;
	while (*p) tmp[i++] = *p++;
	tmp[i++] = ','; tmp[i++] = ' ';
	tmp[i++] = (char)('0' + d / 10); tmp[i++] = (char)('0' + d % 10); tmp[i++] = ' ';
	for (p = M[m - 1]; *p;) tmp[i++] = *p++;
	tmp[i++] = ' ';
	tmp[i++] = (char)('0' + y / 1000); tmp[i++] = (char)('0' + y / 100 % 10); tmp[i++] = (char)('0' + y / 10 % 10); tmp[i++] = (char)('0' + y % 10);
	tmp[i++] = ' ';
	int hh = (int)(sec / 3600), mm = (int)(sec / 60 % 60), ss = (int)(sec % 60);
	tmp[i++] = (char)('0' + hh / 10); tmp[i++] = (char)('0' + hh % 10); tmp[i++] = ':';
	tmp[i++] = (char)('0' + mm / 10); tmp[i++] = (char)('0' + mm % 10); tmp[i++] = ':';
	tmp[i++] = (char)('0' + ss / 10); tmp[i++] = (char)('0' + ss % 10);
	tmp[i] = 0;
	buf_puts(b, tmp);
	buf_puts(b, " GMT");
}

static void video(ytc_response *resp, const char *id, int itag, int head, const char *range) {
	int hd = ytc_cfg.hd && (itag == 22 || itag == 37 || itag == 38);
	ytc_media *m = media_get(id, hd);
	resp->handled = 1;
	if (!m) {
		static const char msg[] = "video unavailable\n";
		resp->status = 404;
		resp->content_type = "text/plain";
		resp->body = ytc_strdup(msg);
		resp->body_len = (int)sizeof(msg) - 1;
		return;
	}
	long long size = media_size(m), a = 0, b = size - 1;
	int pr = parse_range(range, size, &a, &b);
	if (pr < 0) {
		resp->status = 416;
		resp->content_type = "text/plain";
		resp->body = ytc_strdup("");
		buf h; buf_init(&h);
		buf_puts(&h, "Content-Range: bytes */"); buf_putll(&h, size); buf_puts(&h, "\r\n");
		strncpy(resp->headers, h.p, sizeof(resp->headers) - 1);
		buf_free(&h);
		media_release(m);
		return;
	}
	resp->status = pr ? 206 : 200;
	resp->content_type = "video/mp4";
	resp->media_start = a;
	resp->media_len = b - a + 1;
	/* PAF's HttpFile fails with 0x80AF5053 without Last-Modified */
	buf h; buf_init(&h);
	/* the same set of headers the bridge server sent */
	buf_puts(&h, "Date: "); http_date(&h, ytc_now()); buf_puts(&h, "\r\nServer: YTRevive\r\nCache-Control: no-cache\r\n");
	buf_puts(&h, "Last-Modified: Mon, 01 Jan 2024 00:00:00 GMT\r\nAccept-Ranges: bytes\r\nETag: \"");
	buf_puts(&h, id); buf_putc(&h, '-'); buf_putll(&h, size); buf_puts(&h, "\"\r\n");
	if (pr) { buf_puts(&h, "Content-Range: bytes "); buf_putll(&h, a); buf_putc(&h, '-'); buf_putll(&h, b); buf_putc(&h, '/'); buf_putll(&h, size); buf_puts(&h, "\r\n"); }
	strncpy(resp->headers, h.p, sizeof(resp->headers) - 1);
	buf_free(&h);
	if (head) media_release(m);
	else resp->media = m;
}

/* ------------------------------------------------------------------ pagers */
enum { PG_SEARCH, PG_RELATED, PG_UPLOADS, PG_PLAYLIST, PG_STATIC, PG_AUTH };
static const char *g_tok; /* OAuth access token of the current request (signed-in feeds), or NULL */
static void tok_key(char out[12]);
typedef struct {
	char key[300];
	int kind, started, done;
	char arg1[256], arg2[64];
	char *token;
	vlist items;
	long long ts;
} pager;

#define PAGERS 6
static pager *g_pagers[PAGERS];

static pager *pager_get(const char *key, int kind, const char *a1, const char *a2) {
	pager *oldest = 0;
	int oi = 0;
	for (int i = 0; i < PAGERS; i++) {
		pager *p = g_pagers[i];
		if (p && !strcmp(p->key, key) && ytc_now() - p->ts < 20 * 60) { p->ts = ytc_now(); return p; }
		if (!p) { oi = i; oldest = 0; break; }
		if (!oldest || p->ts < oldest->ts) { oldest = p; oi = i; }
	}
	if (g_pagers[oi]) { vlist_free(&g_pagers[oi]->items); ytc_free(g_pagers[oi]->token); ytc_free(g_pagers[oi]); }
	pager *p = (pager *)ytc_malloc(sizeof(pager));
	memset(p, 0, sizeof(*p));
	strncpy(p->key, key, sizeof(p->key) - 1);
	p->kind = kind;
	if (a1) strncpy(p->arg1, a1, sizeof(p->arg1) - 1);
	if (a2) strncpy(p->arg2, a2, sizeof(p->arg2) - 1);
	vlist_init(&p->items);
	p->ts = ytc_now();
	g_pagers[oi] = p;
	return p;
}

static void add_items(pager *p, cJSON *r, const char *fill_author, const char *fill_cid) {
	vlist tmp;
	vlist_init(&tmp);
	extract_videos(r, &tmp);
	int added = 0;
	for (int i = 0; i < tmp.n; i++) {
		ytc_video *v = &tmp.v[i];
		if (!strcmp(v->id, p->arg1) && p->kind == PG_RELATED) continue;
		if (vlist_has(&p->items, v->id)) continue;
		if (fill_author && (!v->author || !*v->author)) { ytc_free(v->author); v->author = ytc_strdup(fill_author); }
		if (fill_cid && !v->channel_id[0]) strcpy(v->channel_id, fill_cid);
		vlist_push(&p->items, v);
		added++;
	}
	vlist_free(&tmp);
	ytc_free(p->token);
	p->token = continuation_token(r);
	if (!p->token || !added) p->done = 1;
}

static void pager_ensure(pager *p, int n) {
	int guard = 0;
	while (p->items.n < n && !p->done && guard++ < 8) {
		cJSON *r = 0;
		if (!p->started) {
			p->started = 1;
			switch (p->kind) {
			case PG_SEARCH: r = it_search(p->arg1, p->arg2[0] ? p->arg2 : 0, 0); break;
			/* only the related-videos column (about 60% of the response) */
			case PG_RELATED: r = it_next_mask(p->arg1, "contents.twoColumnWatchNextResults.secondaryResults"); break;
			case PG_UPLOADS: r = it_browse(p->arg1, "EgZ2aWRlb3PyBgQKAjoA", 0); break;
			case PG_PLAYLIST: { /* signed in: as the account first (private and unlisted playlists), then anonymously */
				char id[200] = "VL"; strncat(id, p->arg1, sizeof(id) - 3);
				if (g_tok) {
					buf b; buf_init(&b);
					buf_puts(&b, "\"browseId\":\""); buf_puts(&b, id); buf_putc(&b, '"');
					int st = 0;
					cJSON *x = it_call(CLIENT_TV, "browse", b.p, g_tok, &st);
					buf_free(&b);
					vlist t; vlist_init(&t); extract_videos(x, &t);
					int n = t.n; vlist_free(&t);
					if (n) { r = x; strcpy(p->arg2, "tv"); break; }
					cJSON_Delete(x);
				}
				r = it_browse(id, 0, 0);
				break;
			}
			case PG_AUTH: { /* signed-in browse: the TV client first, WEB if it gives no videos */
				buf b; buf_init(&b);
				buf_puts(&b, "\"browseId\":\""); buf_puts(&b, p->arg1); buf_putc(&b, '"');
				for (int c = 0; c < 2 && !r; c++) {
					int st = 0;
					cJSON *x = it_call(c ? CLIENT_WEB : CLIENT_TV, "browse", b.p, g_tok, &st);
					vlist t; vlist_init(&t); extract_videos(x, &t);
					int n = t.n; vlist_free(&t);
					if (n || c) { r = x; strcpy(p->arg2, c ? "web" : "tv"); } else cJSON_Delete(x);
				}
				buf_free(&b);
				break;
			}
			default: p->done = 1; return;
			}
			if (!r) { p->done = 1; return; }
			if (p->kind == PG_RELATED) {
				const cJSON *sec = jfind(r, "secondaryResults");
				add_items(p, (cJSON *)(sec ? sec : r), 0, 0);
			} else if (p->kind == PG_UPLOADS) {
				const char *name = jstr(J(J(r, "metadata"), "channelMetadataRenderer"), "title");
				if (name) strncpy(p->arg2, name, sizeof(p->arg2) - 1);
				add_items(p, r, p->arg2, p->arg1);
			} else add_items(p, r, 0, 0);
		} else if (p->token) {
			const char *ep = p->kind == PG_SEARCH ? "search" : p->kind == PG_RELATED ? "next" : "browse";
			if (p->kind == PG_AUTH || (p->kind == PG_PLAYLIST && !strcmp(p->arg2, "tv") && g_tok)) {
				buf b; buf_init(&b);
				buf_puts(&b, "\"continuation\":\""); buf_puts(&b, p->token); buf_putc(&b, '"');
				r = it_call(strcmp(p->arg2, "web") ? CLIENT_TV : CLIENT_WEB, "browse", b.p, g_tok, 0);
				buf_free(&b);
			} else r = it_continue(ep, p->token);
			if (!r) { p->done = 1; return; }
			add_items(p, r, p->kind == PG_UPLOADS ? p->arg2 : 0, p->kind == PG_UPLOADS ? p->arg1 : 0);
		} else p->done = 1;
		cJSON_Delete(r);
	}
}

static void render_page(ytc_response *resp, const req_url *u, pager *p, const char *title, const char *feed_id,
                        long long unknown_total) {
	int start, per;
	paging(u->query, &start, &per);
	pager_ensure(p, start - 1 + per + 1);
	vlist page;
	vlist_init(&page);
	for (int i = start - 1; i < p->items.n && i < start - 1 + per; i++) vlist_push(&page, &p->items.v[i]);
	enrich(&page);
	/* write enriched data back so later pages/requests don't redo it */
	for (int i = 0; i < page.n; i++) {
		ytc_video *dst = &p->items.v[start - 1 + i];
		video_free(dst);
		video_copy(dst, &page.v[i]);
	}
	int more = p->items.n > start - 1 + per || !p->done;
	long long total = p->done ? p->items.n : (unknown_total ? unknown_total : p->items.n + per);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, title, feed_id, "video", u->path, q.p, start, per, total, more && page.n);
	for (int i = 0; i < page.n; i++) gd_video_entry(&b, &page.v[i], 0, 0, 0);
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	buf_free(&q);
	vlist_free(&page);
}

/* ------------------------------------------------------------------ search params */
static void sp_param(int sort, int upload_date, char out[32]) {
	unsigned char msg[16];
	int n = 0;
	if (sort) { msg[n++] = 0x08; msg[n++] = (unsigned char)sort; }
	unsigned char filt[8];
	int fn = 0;
	if (upload_date) { filt[fn++] = 0x08; filt[fn++] = (unsigned char)upload_date; }
	filt[fn++] = 0x10; filt[fn++] = 0x01; /* type = video */
	msg[n++] = 0x12; msg[n++] = (unsigned char)fn;
	memcpy(msg + n, filt, fn); n += fn;
	static const char *b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	int o = 0;
	for (int i = 0; i < n; i += 3) {
		unsigned v = msg[i] << 16 | (i + 1 < n ? msg[i + 1] << 8 : 0) | (i + 2 < n ? msg[i + 2] : 0);
		out[o++] = b64[v >> 18 & 63]; out[o++] = b64[v >> 12 & 63];
		out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
		out[o++] = i + 2 < n ? b64[v & 63] : '=';
	}
	out[o] = 0;
}

static void search_feed(ytc_response *resp, const req_url *u, const char *q, int sort, int upload, const char *title) {
	char sp[32], key[300];
	sp_param(sort, upload, sp);
	buf k; buf_init(&k);
	buf_puts(&k, "search:"); buf_puts(&k, q); buf_putc(&k, ':'); buf_puts(&k, sp);
	strncpy(key, k.p, sizeof(key) - 1); key[sizeof(key) - 1] = 0;
	buf_free(&k);
	pager *p = pager_get(key, PG_SEARCH, q, sp);
	render_page(resp, u, p, title, "tag:youtube.com,2008:videos", 1000000);
}

/* ------------------------------------------------------------------ standard feeds */
static const struct { const char *term, *label; } CATEGORIES[] = {
	{"Film", "Film & Animation"}, {"Autos", "Autos & Vehicles"}, {"Music", "Music"}, {"Animals", "Pets & Animals"},
	{"Sports", "Sports"}, {"Travel", "Travel & Events"}, {"Games", "Gaming"}, {"People", "People & Blogs"},
	{"Comedy", "Comedy"}, {"Entertainment", "Entertainment"}, {"News", "News & Politics"}, {"Howto", "Howto & Style"},
	{"Education", "Education"}, {"Tech", "Science & Technology"},
};
#define NCAT (int)(sizeof(CATEGORIES) / sizeof(CATEGORIES[0]))

static pager *destination(const char *name, const char *cid) {
	char key[64] = "dest:";
	strcat(key, name);
	pager *p = pager_get(key, PG_STATIC, cid, 0);
	if (!p->started) {
		p->started = p->done = 1;
		cJSON *r;
		if (!strncmp(cid, "q:", 2) || !strncmp(cid, "w:", 2)) { /* a search: today's (q:) or this week's (w:) uploads by views */
			char sp[32];
			sp_param(3, cid[0] == 'w' ? 3 : 2, sp);
			r = it_search(cid + 2, sp, 0);
		} else r = it_browse(cid, 0, 0);
		if (r) { vlist tmp; vlist_init(&tmp); extract_videos(r, &tmp); for (int i = 0; i < tmp.n; i++) vlist_push(&p->items, &tmp.v[i]); vlist_free(&tmp); }
		cJSON_Delete(r);
	}
	return p;
}

static int cmp_views(const ytc_video *a, const ytc_video *b) { return a->views < b->views; }
static int cmp_date(const ytc_video *a, const ytc_video *b) { return a->published < b->published; }
static void sort_videos(vlist *l, int (*less)(const ytc_video *, const ytc_video *)) {
	for (int i = 1; i < l->n; i++) { /* insertion sort, lists are ~300 items */
		ytc_video t = l->v[i];
		int j = i - 1;
		while (j >= 0 && less(&l->v[j], &t)) { l->v[j + 1] = l->v[j]; j--; }
		l->v[j + 1] = t;
	}
}

static void standard_feed(ytc_response *resp, const req_url *u, const char *feed) {
	for (int i = 0; i < NCAT; i++) {
		const char *us = strrchr(feed, '_');
		if (us && !strcmp(us + 1, CATEGORIES[i].term)) {
			char q[40];
			strncpy(q, CATEGORIES[i].label, sizeof(q) - 1); q[sizeof(q) - 1] = 0;
			char *amp = strstr(q, " &");
			if (amp) *amp = 0;
			search_feed(resp, u, q, 3, 3, CATEGORIES[i].label);
			return;
		}
	}
	char when[16];
	qget(u->query, "time", when, sizeof(when));
	char key[96] = "std:";
	strncat(key, feed, 40); strcat(key, ":"); strncat(key, when, 15);
	pager *p = pager_get(key, PG_STATIC, 0, 0);
	if (!p->started) {
		p->started = p->done = 1;
		/* sources: the configured topics (default: cars and technology) */
		enum { MAXT = 4 };
		vlist src[MAXT];
		int nsrc = 0;
		const char *t = ytc_cfg.topics;
		while (*t && nsrc < MAXT) {
			while (*t == ',' || *t == ' ') t++;
			int n = 0;
			while (t[n] && t[n] != ',') n++;
			while (n && t[n - 1] == ' ') n--;
			if (n > 0 && n < 50) {
				char name[56] = "t:", cid[56] = "w:";
				strncat(name, t, n); strncat(cid, t, n);
				vlist_init(&src[nsrc]);
				pager *d = destination(name, cid); /* copy right away: a later pager_get may evict this pager */
				for (int i = 0; i < d->items.n; i++) vlist_push(&src[nsrc], &d->items.v[i]);
				nsrc++;
			}
			t += n;
			while (*t && *t != ',') t++;
		}
		p = pager_get(key, PG_STATIC, 0, 0); /* re-fetch: may have been evicted meanwhile */
		p->started = p->done = 1;
		vlist all;
		vlist_init(&all);
		int maxn = 0;
		for (int s = 0; s < nsrc; s++) if (src[s].n > maxn) maxn = src[s].n;
		for (int i = 0; i < maxn; i++)
			for (int s = 0; s < nsrc; s++)
				if (i < src[s].n && !vlist_has(&all, src[s].v[i].id)) vlist_push(&all, &src[s].v[i]);
		for (int s = 0; s < nsrc; s++) vlist_free(&src[s]);
		if (!strcmp(feed, "most_viewed") || !strcmp(feed, "top_rated") || !strcmp(feed, "top_favorites")) sort_videos(&all, cmp_views);
		else if (!strcmp(feed, "most_recent")) sort_videos(&all, cmp_date);
		int days = !strcmp(when, "today") ? 1 : !strcmp(when, "this_week") ? 7 : !strcmp(when, "this_month") ? 31 : 0;
		int kept = 0;
		if (days) for (int i = 0; i < all.n; i++) if (all.v[i].published >= ytc_now() - days * 86400LL) kept++;
		for (int i = 0; i < all.n; i++)
			if (!days || kept < 10 || all.v[i].published >= ytc_now() - days * 86400LL) vlist_push(&p->items, &all.v[i]);
		vlist_free(&all);
	}
	const char *title = !strcmp(feed, "most_popular") ? "Most Popular" : !strcmp(feed, "top_rated") ? "Top Rated" :
	                    !strcmp(feed, "most_viewed") ? "Most Viewed" : !strcmp(feed, "most_recent") ? "Most Recent" : "Featured";
	buf fid; buf_init(&fid);
	buf_puts(&fid, "tag:youtube.com,2008:standardfeed:"); buf_puts(&fid, feed);
	render_page(resp, u, p, title, fid.p, 0);
	buf_free(&fid);
}

/* ------------------------------------------------------------------ comments */
typedef struct { gd_comment *c; int n, cap; char *token; int started, done; char vid[12]; long long ts; } clist;
static clist g_comments[3];
static int g_comments_next;

static void clist_clear(clist *l) {
	for (int i = 0; i < l->n; i++) { ytc_free(l->c[i].id); ytc_free(l->c[i].text); ytc_free(l->c[i].author); }
	ytc_free(l->c); ytc_free(l->token);
	memset(l, 0, sizeof(*l));
}

static void collect_comment(const cJSON *p, void *ctx) {
	clist *l = (clist *)ctx;
	const cJSON *pr = J(p, "properties");
	if (cJSON_GetNumberValue(J(pr, "replyLevel")) > 0) return;
	if (l->n == l->cap) {
		int nc = l->cap ? l->cap * 2 : 32;
		gd_comment *n = (gd_comment *)ytc_realloc(l->c, nc * sizeof(gd_comment));
		if (!n) return;
		l->c = n; l->cap = nc;
	}
	gd_comment *c = &l->c[l->n];
	memset(c, 0, sizeof(*c));
	c->id = ytc_strdup(jstr(pr, "commentId"));
	if (!c->id) c->id = ytc_strdup("");
	c->text = jtext(J(pr, "content"));
	const cJSON *au = J(p, "author");
	c->author = ytc_strdup(jstr(au, "displayName"));
	const char *cid = jstr(au, "channelId");
	if (cid && strlen(cid) == 24) strcpy(c->channel_id, cid);
	c->published = parse_ago(jstr(pr, "publishedTime"));
	const cJSON *tb = J(p, "toolbar");
	c->likes = parse_count(jstr(tb, "likeCountNotliked"));
	c->replies = parse_count(jstr(tb, "replyCount"));
	l->n++;
}

typedef struct { const char *tok; } tokctx;
static void find_comment_section(const cJSON *s, void *ctx) {
	tokctx *t = (tokctx *)ctx;
	const char *id = jstr(s, "sectionIdentifier");
	if (t->tok || !id || strcmp(id, "comment-item-section")) return;
	const cJSON *contents = J(s, "contents");
	int n = cJSON_GetArraySize(contents);
	const cJSON *last = cJSON_GetArrayItem(contents, n - 1);
	t->tok = jstr(J(J(J(last, "continuationItemRenderer"), "continuationEndpoint"), "continuationCommand"), "token");
}

static void comments_ensure(clist *l, int n) {
	int guard = 0;
	while (l->n < n && !l->done && guard++ < 6) {
		if (!l->started) {
			l->started = 1;
			/* only the comment section header with its token: ~1 KB instead of ~400 KB */
			cJSON *r = it_next_mask(l->vid, "contents.twoColumnWatchNextResults.results.results.contents.itemSectionRenderer");
			tokctx t = {0};
			jfind_all(r, "itemSectionRenderer", find_comment_section, &t);
			l->token = t.tok ? ytc_strdup(t.tok) : 0;
			cJSON_Delete(r);
			if (!l->token) { l->done = 1; return; }
		}
		if (!l->token) { l->done = 1; return; }
		cJSON *r = it_continue("next", l->token);
		int before = l->n;
		jfind_all(r, "commentEntityPayload", collect_comment, l);
		ytc_free(l->token);
		l->token = continuation_token(r);
		cJSON_Delete(r);
		if (!l->token || l->n == before) l->done = 1;
	}
}

static void comments_feed(ytc_response *resp, const req_url *u, const char *vid) {
	int start, per;
	paging(u->query, &start, &per);
	clist *l = 0;
	for (int i = 0; i < 3; i++) if (!strcmp(g_comments[i].vid, vid) && ytc_now() - g_comments[i].ts < 1200) l = &g_comments[i];
	if (!l) {
		l = &g_comments[g_comments_next++ % 3];
		clist_clear(l);
		strncpy(l->vid, vid, 11);
		l->ts = ytc_now();
	}
	comments_ensure(l, start - 1 + per + 1);
	int more = l->n > start - 1 + per || !l->done;
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	buf fid; buf_init(&fid);
	buf_puts(&fid, "tag:youtube.com,2008:video:"); buf_puts(&fid, vid); buf_puts(&fid, ":comments");
	int shown = 0;
	for (int i = start - 1; i < l->n && i < start - 1 + per; i++) shown++;
	gd_feed_begin(&b, "Comments", fid.p, "comment", u->path, q.p, start, per, l->done ? l->n : l->n + per, more && shown);
	for (int i = start - 1; i < l->n && i < start - 1 + per; i++) gd_comment_entry(&b, &l->c[i], vid);
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	buf_free(&q); buf_free(&fid);
}

/* ------------------------------------------------------------------ channels */
static void avatar_url(const char *src, buf *out) {
	/* custom avatars: plain-HTTP JPEG from yt3.ggpht.com; auto-generated (/ytc/) ones are HTTPS-only */
	if (!src || !*src) return;
	const char *p = strstr(src, "yt3.");
	if (!p) { buf_puts(out, src); return; }
	p = strchr(p, '/');
	if (!p) return;
	const char *eq = strrchr(p, '=');
	int pl = eq ? (int)(eq - p) : (int)strlen(p);
	if (strstr(p, "/ytc/")) buf_puts(out, YTC_MEDIA_ORIGIN "/yt3"); /* fetched over HTTPS by avatar_proxy() */
	else buf_puts(out, "http://yt3.ggpht.com");
	buf_put(out, p, pl);
	buf_puts(out, "=s176-c-k-c0x00ffffff-no-rj");
}

static void channel_info(const char *cid, gd_channel *c) {
	memset(c, 0, sizeof(*c));
	strcpy(c->channel_id, cid);
	/* only the header and metadata: the whole channel page is ~1 MB of JSON, more
	 * than the Vita has free while a video plays */
	cJSON *r = it_browse_mask(cid, "metadata.channelMetadataRenderer(title,description,avatar),header");
	if (!r) r = it_browse(cid, 0, 0);
	const cJSON *md = J(J(r, "metadata"), "channelMetadataRenderer");
	c->name = ytc_strdup(jstr(md, "title"));
	c->description = ytc_strdup(jstr(md, "description"));
	const cJSON *th = J(J(md, "avatar"), "thumbnails");
	const char *av = jstr(cJSON_GetArrayItem(th, cJSON_GetArraySize(th) - 1), "url");
	buf a; buf_init(&a);
	avatar_url(av, &a);
	c->avatar = buf_take(&a);
	/* "40 subscribers", "43 videos" in the page header */
	const cJSON *stack[96];
	int sp = 0;
	const cJSON *hdr = J(r, "header");
	if (hdr) stack[sp++] = hdr;
	while (sp) {
		const cJSON *o = stack[--sp];
		for (const cJSON *x = o->child; x; x = x->next) {
			if (x->string && !strcmp(x->string, "content") && cJSON_IsString(x)) {
				if (!c->subscribers && strstr(x->valuestring, "subscriber")) c->subscribers = parse_count(x->valuestring);
				else if (!c->videos && strstr(x->valuestring, " video")) c->videos = parse_count(x->valuestring);
			}
			if (x->child && sp < 96) stack[sp++] = x;
		}
	}
	/* views (and exact counts) are only in the "about" panel: the header's continuation */
	const cJSON *cc = jfind(J(r, "header"), "continuationCommand");
	const char *tok = jstr(cc, "token");
	if (tok) {
		buf b; buf_init(&b);
		buf_puts(&b, "\"continuation\":"); json_escape(&b, tok);
		cJSON *a = it_call(CLIENT_WEB, "browse", b.p, 0, 0);
		buf_free(&b);
		const cJSON *ab = jfind(a, "aboutChannelViewModel");
		const char *v = jstr(ab, "viewCountText");
		if (v) c->views = parse_count(v);
		const char *sc = jstr(ab, "subscriberCountText");
		if (sc && !c->subscribers) c->subscribers = parse_count(sc);
		const char *vc = jstr(ab, "videoCountText");
		if (vc && !c->videos) c->videos = parse_count(vc);
		cJSON_Delete(a);
	}
	if (c->name) remember_name(c->name, cid);
	cJSON_Delete(r);
}
static void channel_free(gd_channel *c) { ytc_free(c->name); ytc_free(c->description); ytc_free(c->avatar); }

typedef struct { gd_playlist *p; int n, cap; } plist;
static void collect_playlist(const cJSON *lk, void *ctx) {
	plist *l = (plist *)ctx;
	const char *ct = jstr(lk, "contentType");
	if (!ct || strcmp(ct, "LOCKUP_CONTENT_TYPE_PLAYLIST")) return;
	if (l->n == l->cap) {
		int nc = l->cap ? l->cap * 2 : 16;
		gd_playlist *n = (gd_playlist *)ytc_realloc(l->p, nc * sizeof(gd_playlist));
		if (!n) return;
		l->p = n; l->cap = nc;
	}
	gd_playlist *p = &l->p[l->n++];
	memset(p, 0, sizeof(*p));
	p->id = ytc_strdup(jstr(lk, "contentId"));
	p->title = jtext(J(J(J(lk, "metadata"), "lockupMetadataViewModel"), "title"));
	const cJSON *vid = jfind(lk, "videoId");
	if (cJSON_IsString(vid) && strlen(vid->valuestring) == 11) strcpy(p->thumb_video, vid->valuestring);
	const cJSON *stack[64];
	int sp = 0;
	const cJSON *img = J(lk, "contentImage");
	if (img) stack[sp++] = img;
	while (sp && !p->count) {
		const cJSON *o = stack[--sp];
		for (const cJSON *x = o->child; x; x = x->next) {
			if (x->string && !strcmp(x->string, "text") && cJSON_IsString(x) && strstr(x->valuestring, "video")) p->count = parse_count(x->valuestring);
			if (x->child && sp < 64) stack[sp++] = x;
		}
	}
}

static void playlists_feed(ytc_response *resp, const req_url *u, const char *cid) {
	int start, per;
	paging(u->query, &start, &per);
	plist l = {0, 0, 0};
	cJSON *r = it_browse(cid, "EglwbGF5bGlzdHPyBgQKAkIA", 0);
	jfind_all(r, "lockupViewModel", collect_playlist, &l);
	cJSON_Delete(r);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, "Playlists", "tag:youtube.com,2008:playlists", "playlistLink", u->path, q.p, start, per, l.n, l.n > start - 1 + per);
	for (int i = start - 1; i < l.n && i < start - 1 + per; i++) { strcpy(l.p[i].channel_id, cid); gd_playlist_entry(&b, &l.p[i]); }
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	for (int i = 0; i < l.n; i++) { ytc_free(l.p[i].id); ytc_free(l.p[i].title); }
	ytc_free(l.p);
	buf_free(&q);
}

static void empty_feed(ytc_response *resp, const req_url *u, const char *kind) {
	int start, per;
	paging(u->query, &start, &per);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, "", "tag:youtube.com,2008:empty", kind, u->path, q.p, start, per, 0, 0);
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	buf_free(&q);
}

/* ------------------------------------------------------------------ misc endpoints */
static void categories(ytc_response *resp) {
	buf b; buf_init(&b);
	buf_puts(&b, "<?xml version='1.0' encoding='UTF-8'?><app:categories xmlns:app='http://www.w3.org/2007/app' "
	             "xmlns:atom='http://www.w3.org/2005/Atom' xmlns:yt='http://gdata.youtube.com/schemas/2007' fixed='yes' "
	             "scheme='http://gdata.youtube.com/schemas/2007/categories.cat'>");
	for (int i = 0; i < NCAT; i++) {
		buf_puts(&b, "<atom:category term='"); buf_puts(&b, CATEGORIES[i].term); buf_puts(&b, "' label='"); buf_xml(&b, CATEGORIES[i].label);
		buf_puts(&b, "' xml:lang='en-US'><yt:assignable/><yt:browsable regions='AR AU BR CA CZ DE ES FR GB HK HU IE IN IT JP KR MX NL NZ PL RO RU SE TW US'/></atom:category>");
	}
	buf_puts(&b, "</app:categories>");
	resp_xml(resp, 200, &b);
	resp->content_type = "application/atomcat+xml; charset=UTF-8";
}

static void batch(ytc_response *resp, const char *body) {
	vlist l;
	vlist_init(&l);
	const char *p = body;
	while (p && (p = strstr(p, "/feeds/api/videos/"))) {
		p += 18;
		if ((int)strlen(p) >= 11) {
			ytc_video v;
			memset(&v, 0, sizeof(v));
			memcpy(v.id, p, 11);
			if (!vlist_has(&l, v.id)) { v.title = ytc_strdup(""); v.author = ytc_strdup(""); vlist_push(&l, &v); }
			video_free(&v);
		}
	}
	enrich(&l);
	buf b; buf_init(&b);
	buf_puts(&b, "<?xml version='1.0' encoding='UTF-8'?><feed "); buf_puts(&b, GD_NS);
	buf_puts(&b, "><id>tag:youtube.com,2008:batch</id><title>Batch results</title>");
	for (int i = 0; i < l.n; i++) {
		if (l.v[i].title && *l.v[i].title) gd_video_entry(&b, &l.v[i], 0, 0, 200);
		else {
			buf_puts(&b, "<entry><id>http://gdata.youtube.com/feeds/api/videos/"); buf_puts(&b, l.v[i].id);
			buf_puts(&b, "</id><batch:status code='404' reason='Video not found'/><batch:operation type='query'/></entry>");
		}
	}
	buf_puts(&b, "</feed>");
	resp_xml(resp, 200, &b);
	vlist_free(&l);
}

/* Frees the list, comment and metadata caches. Called before a video is remuxed:
 * after a video plays, the app keeps most of the memory, and a second build (e.g.
 * coming back from the comments) failed half-way with the caches still held. */
void ytc_purge_caches(void) {
	for (int i = 0; i < PAGERS; i++)
		if (g_pagers[i]) { vlist_free(&g_pagers[i]->items); ytc_free(g_pagers[i]->token); ytc_free(g_pagers[i]); g_pagers[i] = 0; }
	for (int i = 0; i < 3; i++) clist_clear(&g_comments[i]);
	meta_clear();
}


/* ------------------------------------------------------------------ signed-in (phase 3) */
static void need_auth(ytc_response *resp) { resp_error(resp, 401, "AuthenticationException", "User authentication required."); }

/* short key for the token so different accounts / refreshed tokens don't share pagers */
static void tok_key(char out[12]) {
	unsigned h = 2166136261u;
	for (const char *p = g_tok ? g_tok : ""; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
	for (int i = 0; i < 8; i++) out[i] = "0123456789abcdef"[(h >> (i * 4)) & 15];
	out[8] = 0;
}

static void auth_feed(ytc_response *resp, const req_url *u, const char *browse_id, const char *title, const char *feed_id) {
	if (!g_tok) { need_auth(resp); return; }
	char k[12], key[96] = "auth:";
	tok_key(k);
	strcat(key, browse_id); strcat(key, ":"); strcat(key, k);
	render_page(resp, u, pager_get(key, PG_AUTH, browse_id, 0), title, feed_id, 0);
}

static void account_profile(ytc_response *resp) {
	if (!g_tok) { need_auth(resp); return; }
	gd_channel c;
	memset(&c, 0, sizeof(c));
	char *name = 0, *photo = 0;
	for (int cl = 0; cl < 2 && !name; cl++) {
		int st = 0;
		cJSON *r = it_call(cl ? CLIENT_WEB : CLIENT_TV, "account/accounts_list", "", g_tok, &st);
		if (st == 401) { cJSON_Delete(r); need_auth(resp); return; }
		const cJSON *ai = jfind(r, "accountItem");
		if (ai) {
			char *n = jtext(J(ai, "accountName"));
			if (n && *n) name = n; else ytc_free(n);
			const cJSON *th = J(J(ai, "accountPhoto"), "thumbnails");
			const char *pu = jstr(cJSON_GetArrayItem(th, cJSON_GetArraySize(th) - 1), "url");
			if (pu) photo = ytc_strdup(pu);
			first_channel_id(ai, c.channel_id);
		}
		if (!c.channel_id[0]) first_channel_id(r, c.channel_id);
		cJSON_Delete(r);
	}
	if (c.channel_id[0]) {
		gd_channel ci;
		channel_info(c.channel_id, &ci);
		c.description = ci.description; ci.description = 0;
		c.subscribers = ci.subscribers; c.videos = ci.videos; c.views = ci.views;
		if (!name && ci.name) { name = ci.name; ci.name = 0; }
		if (!photo && ci.avatar) { photo = ci.avatar; ci.avatar = 0; }
		channel_free(&ci);
	}
	c.name = name;
	if (photo) { buf a; buf_init(&a); avatar_url(photo, &a); c.avatar = buf_take(&a); ytc_free(photo); }
	if (name) remember_name(name, c.channel_id);
	buf b; buf_init(&b);
	gd_profile_entry(&b, &c);
	resp_xml(resp, 200, &b);
	channel_free(&c);
}

typedef struct { gd_channel *c; int n, cap; } chlist;
static void chlist_free(chlist *l) { for (int i = 0; i < l->n; i++) channel_free(&l->c[i]); ytc_free(l->c); memset(l, 0, sizeof(*l)); }

/* any renderer that stands for a channel: channelRenderer / gridChannelRenderer (WEB),
 * guideEntryRenderer (WEB guide), tileRenderer of a channel (TV) */
static void collect_channel(const cJSON *o, void *ctx) {
	chlist *l = (chlist *)ctx;
	char cid[25];
	const char *direct = jstr(o, "channelId");
	if (direct && strlen(direct) == 24) strcpy(cid, direct);
	else {
		const char *ct = jstr(o, "contentType");
		if (ct && strcmp(ct, "TILE_CONTENT_TYPE_CHANNEL")) return; /* a video tile */
		if (!first_channel_id(o, cid)) return;
	}
	if (strncmp(cid, "UC", 2)) return;
	for (int i = 0; i < l->n; i++) if (!strcmp(l->c[i].channel_id, cid)) return;
	char *name = jtext(J(o, "title"));
	if (!name || !*name) { ytc_free(name); name = jtext(J(o, "formattedTitle")); }
	if (!name || !*name) { ytc_free(name); name = jtext(J(J(J(o, "metadata"), "tileMetadataRenderer"), "title")); }
	if (!name || !*name) { ytc_free(name); return; }
	if (l->n == l->cap) {
		int nc = l->cap ? l->cap * 2 : 32;
		gd_channel *nn = (gd_channel *)ytc_realloc(l->c, nc * sizeof(gd_channel));
		if (!nn) { ytc_free(name); return; }
		l->c = nn; l->cap = nc;
	}
	gd_channel *c = &l->c[l->n++];
	memset(c, 0, sizeof(*c));
	strcpy(c->channel_id, cid);
	c->name = name;
	c->description = jtext(J(o, "descriptionSnippet"));
	/* "1.2M subscribers" is in subscriberCountText or (newer layout) videoCountText */
	const char *keys[2] = {"subscriberCountText", "videoCountText"};
	for (int k = 0; k < 2 && !c->subscribers; k++) {
		char *t = jtext(J(o, keys[k]));
		if (t && strstr(t, "subscriber")) c->subscribers = parse_count(t);
		ytc_free(t);
	}
	/* the channel's own picture: thumbnail.thumbnails (WEB), the tile header (TV); a
	 * depth-first search for any "thumbnails" could pick a badge or a video instead */
	const cJSON *th = J(J(o, "thumbnail"), "thumbnails");
	if (!th) th = J(J(J(J(o, "header"), "tileHeaderRenderer"), "thumbnail"), "thumbnails");
	if (!th) th = jfind(o, "thumbnails");
	buf a; buf_init(&a);
	avatar_url(jstr(cJSON_GetArrayItem(th, cJSON_GetArraySize(th) - 1), "url"), &a);
	c->avatar = buf_take(&a);
	remember_name(name, cid);
}
static void collect_channels(const cJSON *r, chlist *l) {
	static const char *const kinds[] = {"channelRenderer", "gridChannelRenderer", "guideEntryRenderer", "tileRenderer"};
	for (int i = 0; i < 4; i++) jfind_all(r, kinds[i], collect_channel, l);
}

static void channel_feed(ytc_response *resp, const req_url *u, chlist *l, const char *title, const char *feed_id) {
	int start, per;
	paging(u->query, &start, &per);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, title, feed_id, "channel", u->path, q.p, start, per, l->n, l->n > start - 1 + per);
	for (int i = start - 1; i < l->n && i < start - 1 + per; i++) gd_channel_entry(&b, &l->c[i]);
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	buf_free(&q);
}

static void subscriptions_list(ytc_response *resp, const req_url *u) {
	if (!g_tok) { need_auth(resp); return; }
	/* the bridge server's order: each works for some accounts only */
	static const struct { int client; const char *ep, *body; } T[] = {
		{CLIENT_TV, "browse", "\"browseId\":\"FEchannels\""}, {CLIENT_TV, "browse", "\"browseId\":\"FEsubscriptions\""},
		{CLIENT_WEB, "guide", ""}, {CLIENT_WEB, "browse", "\"browseId\":\"FEchannels\""},
	};
	chlist l = {0, 0, 0};
	int unauthorized = 0;
	for (int t = 0; t < 4 && !l.n; t++) {
		int st = 0;
		cJSON *r = it_call(T[t].client, T[t].ep, T[t].body, g_tok, &st);
		if (st == 401) unauthorized = 1;
		for (int guard = 0; r && guard < 10; guard++) {
			int before = l.n;
			collect_channels(r, &l);
			char *tk = strcmp(T[t].ep, "browse") ? 0 : continuation_token(r);
			cJSON_Delete(r);
			r = 0;
			if (!tk || l.n == before) { ytc_free(tk); break; }
			buf b; buf_init(&b);
			buf_puts(&b, "\"continuation\":\""); buf_puts(&b, tk); buf_putc(&b, '"');
			ytc_free(tk);
			r = it_call(T[t].client, "browse", b.p, g_tok, 0);
			buf_free(&b);
		}
		cJSON_Delete(r);
		buf m; buf_init(&m);
		buf_puts(&m, "[core] subscriptions via "); buf_puts(&m, T[t].ep); buf_putc(&m, '/'); buf_puts(&m, T[t].client == CLIENT_TV ? "TV" : "WEB");
		buf_puts(&m, ": "); buf_putll(&m, l.n); buf_puts(&m, " channels, HTTP "); buf_putll(&m, st);
		ytc_log(m.p); buf_free(&m);
	}
	if (!l.n && unauthorized) { need_auth(resp); return; }
	int start, per;
	paging(u->query, &start, &per);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, "Subscriptions", "tag:youtube.com,2008:user:default:subscriptions", "subscription", u->path, q.p, start, per, l.n,
	              l.n > start - 1 + per);
	for (int i = start - 1; i < l.n && i < start - 1 + per; i++) gd_subscription_entry(&b, &l.c[i]);
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	buf_free(&q);
	chlist_free(&l);
}

/* channel search (/feeds/api/channels?q=) and the channel lists
 * (/feeds/api/channelstandardfeeds/...: channels for the home-feed topics) */
static void channel_search_into(const char *q, chlist *l) {
	cJSON *r = it_search(q, "EgIQAg%3D%3D" /* type: channel */, 0);
	collect_channels(r, l);
	cJSON_Delete(r);
}
static void channels_search(ytc_response *resp, const req_url *u) {
	char q[200];
	qget(u->query, "q", q, sizeof(q));
	chlist l = {0, 0, 0};
	if (q[0]) channel_search_into(q, &l);
	buf t; buf_init(&t); buf_puts(&t, "Channels matching: "); buf_puts(&t, q);
	channel_feed(resp, u, &l, t.p, "tag:youtube.com,2008:channels");
	buf_free(&t);
	chlist_free(&l);
}
static void channel_standard_feed(ytc_response *resp, const req_url *u, const char *feed) {
	chlist l = {0, 0, 0};
	const char *t = ytc_cfg.topics;
	for (int n = 0; *t && n < 4; n++) {
		while (*t == ',' || *t == ' ') t++;
		int k = 0;
		while (t[k] && t[k] != ',') k++;
		if (k > 0 && k < 60) { char one[64]; memcpy(one, t, k); one[k] = 0; channel_search_into(one, &l); }
		t += k;
	}
	if (!l.n) channel_search_into("popular", &l);
	buf fid; buf_init(&fid); buf_puts(&fid, "tag:youtube.com,2008:channelstandardfeed:"); buf_puts(&fid, feed);
	channel_feed(resp, u, &l, "Channels", fid.p);
	buf_free(&fid);
	chlist_free(&l);
}

/* tiny helpers for the app's Atom POST bodies */
static int xml_value(const char *body, const char *tag, char *out, int max) { /* <tag ...>value< */
	const char *p = body ? strstr(body, tag) : 0;
	out[0] = 0;
	if (!p) return 0;
	p = strchr(p, '>');
	if (!p) return 0;
	p++;
	int n = 0;
	while (p[n] && p[n] != '<' && n < max - 1) { out[n] = p[n]; n++; }
	out[n] = 0;
	return n > 0;
}

static void simple_ok(ytc_response *resp, int status, const char *xml) {
	buf b; buf_init(&b);
	buf_puts(&b, "<?xml version='1.0' encoding='UTF-8'?>");
	buf_puts(&b, xml);
	resp_xml(resp, status, &b);
}

/* The app has no "remove rating" request: tapping Like (or Dislike) again just posts
 * the same value again. So a rating equal to the current one removes it. The current
 * rating comes from YouTube (likeStatus in the TV client's watch page), or from what
 * this session last set when YouTube doesn't say. */
static struct { char vid[12]; char val; } g_rated[16];
static int g_rated_next;

static char current_rating(const char *vid) { /* 'L', 'D', 'N' (none) or 0 (unknown) */
	buf b; buf_init(&b);
	buf_puts(&b, "\"videoId\":\""); buf_puts(&b, vid); buf_putc(&b, '"');
	cJSON *r = it_call(CLIENT_TV, "next", b.p, g_tok, 0);
	buf_free(&b);
	const cJSON *ls = jfind(r, "likeStatus");
	char c = 0;
	if (cJSON_IsString(ls)) c = !strcmp(ls->valuestring, "LIKE") ? 'L' : !strcmp(ls->valuestring, "DISLIKE") ? 'D' : 'N';
	cJSON_Delete(r);
	if (!c)
		for (int i = 0; i < 16; i++) if (!strcmp(g_rated[i].vid, vid)) c = g_rated[i].val;
	return c;
}

volatile int ytc_rate_cleared;

static void rate_video(ytc_response *resp, const char *vid, const char *body) {
	if (!g_tok) { need_auth(resp); return; }
	const char *v = body ? strstr(body, "value=") : 0;
	char want = 'L';
	if (v && strstr(v, "dislike") == v + 7) want = 'D';
	else if (v && (strstr(v, "none") == v + 7 || strstr(v, "indifferent") == v + 7)) want = 'N';
	char cur = want == 'N' ? 0 : current_rating(vid);
	char set = (cur == want) ? 'N' : want; /* the same button again: remove the rating */
	ytc_rate_cleared = set == 'N'; /* the plugin puts the app's buttons back */
	const char *ep = set == 'L' ? "like/like" : set == 'D' ? "like/dislike" : "like/removelike";
	{ buf m; buf_init(&m); buf_puts(&m, "[core] rating "); buf_puts(&m, vid); buf_puts(&m, ": now ");
	  buf_putc(&m, cur ? cur : '?'); buf_puts(&m, ", tapped "); buf_putc(&m, want); buf_puts(&m, " -> "); buf_puts(&m, ep); ytc_log(m.p); buf_free(&m); }
	buf b; buf_init(&b);
	buf_puts(&b, "\"target\":{\"videoId\":\""); buf_puts(&b, vid); buf_puts(&b, "\"}");
	int st = 0;
	cJSON *r = it_call(CLIENT_TV, ep, b.p, g_tok, &st);
	if (st != 200) { cJSON_Delete(r); r = it_call(CLIENT_WEB, ep, b.p, g_tok, &st); }
	cJSON_Delete(r);
	buf_free(&b);
	if (st == 401) { need_auth(resp); return; }
	int slot = -1;
	for (int i = 0; i < 16; i++) if (!strcmp(g_rated[i].vid, vid)) slot = i;
	if (slot < 0) { slot = g_rated_next++ % 16; strncpy(g_rated[slot].vid, vid, 11); g_rated[slot].vid[11] = 0; }
	g_rated[slot].val = set;
	buf x; buf_init(&x);
	buf_puts(&x, "<entry "); buf_puts(&x, GD_NS); buf_puts(&x, "><id>tag:youtube.com,2008:video:"); buf_puts(&x, vid);
	buf_puts(&x, ":rating</id><yt:rating value='"); buf_puts(&x, set == 'D' ? "dislike" : set == 'L' ? "like" : "none"); buf_puts(&x, "'/></entry>");
	simple_ok(resp, 201, x.p);
	buf_free(&x);
}

static int account_cid(char out[25]);
static void subscribe(ytc_response *resp, const char *body, const char *unsub_id) {
	if (!g_tok) { need_auth(resp); return; }
	char who[64], cid[25];
	if (unsub_id) strncpy(who, unsub_id, sizeof(who) - 1), who[sizeof(who) - 1] = 0;
	else if (!xml_value(body, "<yt:channelId", who, sizeof(who)) && !xml_value(body, "<yt:username", who, sizeof(who))) {
		resp_error(resp, 400, "InvalidEntryException", "unknown channel"); return;
	}
	if (!resolve_channel(who, cid)) { resp_error(resp, 400, "InvalidEntryException", "unknown channel"); return; }
	char me[25];
	int have_me = account_cid(me);
	{ buf m; buf_init(&m); buf_puts(&m, unsub_id ? "[core] unsubscribe " : "[core] subscribe "); buf_puts(&m, cid);
	  buf_puts(&m, " (your channel: "); buf_puts(&m, have_me ? me : "unknown"); buf_putc(&m, ')'); ytc_log(m.p); buf_free(&m); }
	if (!unsub_id && have_me && !strcmp(me, cid)) { /* YouTube ignores it, the app showed "subscribed" until a restart */
		resp_error(resp, 400, "InvalidEntryException", "You can't subscribe to your own channel"); return;
	}
	buf b; buf_init(&b);
	buf_puts(&b, "\"channelIds\":[\""); buf_puts(&b, cid); buf_puts(&b, "\"]");
	int st = 0;
	cJSON *r = it_call(CLIENT_TV, unsub_id ? "subscription/unsubscribe" : "subscription/subscribe", b.p, g_tok, &st);
	cJSON_Delete(r);
	buf_free(&b);
	if (st == 401) { need_auth(resp); return; }
	if (unsub_id) { simple_ok(resp, 200, "<ok/>"); return; }
	gd_channel c;
	channel_info(cid, &c);
	buf x; buf_init(&x);
	buf_puts(&x, "<?xml version='1.0' encoding='UTF-8'?>");
	gd_subscription_entry(&x, &c);
	/* the root entry needs the namespaces */
	char *p = strstr(x.p, "<entry>");
	if (p) {
		buf y; buf_init(&y);
		buf_put(&y, x.p, (int)(p - x.p)); buf_puts(&y, "<entry "); buf_puts(&y, GD_NS); buf_putc(&y, '>'); buf_puts(&y, p + 7);
		buf_free(&x); x = y;
	}
	resp_xml(resp, 201, &x);
	channel_free(&c);
}

/* playlist edits for favorites (Liked videos) and Watch later */
static void edit_list(ytc_response *resp, const char *list, const char *body, const char *remove_id) {
	if (!g_tok) { need_auth(resp); return; }
	char vid[16];
	if (remove_id) { strncpy(vid, remove_id, 15); vid[15] = 0; }
	else if (!xml_value(body, "<id", vid, sizeof(vid))) { resp_error(resp, 400, "InvalidEntryException", "missing video id"); return; }
	if (strlen(vid) > 11) memmove(vid, vid + strlen(vid) - 11, 12); /* "...video:ID" */
	buf b; buf_init(&b);
	int st = 0;
	cJSON *r;
	if (!strcmp(list, "LL")) {
		buf_puts(&b, "\"target\":{\"videoId\":\""); buf_puts(&b, vid); buf_puts(&b, "\"}");
		r = it_call(CLIENT_TV, remove_id ? "like/removelike" : "like/like", b.p, g_tok, &st);
	} else {
		buf_puts(&b, "\"playlistId\":\""); buf_puts(&b, list); buf_puts(&b, "\",\"actions\":[{");
		if (remove_id) { buf_puts(&b, "\"action\":\"ACTION_REMOVE_VIDEO_BY_VIDEO_ID\",\"removedVideoId\":\""); }
		else buf_puts(&b, "\"action\":\"ACTION_ADD_VIDEO\",\"addedVideoId\":\"");
		buf_puts(&b, vid); buf_puts(&b, "\"}]");
		r = it_call(CLIENT_TV, "browse/edit_playlist", b.p, g_tok, &st);
	}
	cJSON_Delete(r);
	buf_free(&b);
	if (st == 401) { need_auth(resp); return; }
	/* the list changed: drop its pager */
	for (int i = 0; i < PAGERS; i++)
		if (g_pagers[i] && g_pagers[i]->kind == PG_AUTH && !strncmp(g_pagers[i]->arg1 + 2, list, strlen(list)))
			{ vlist_free(&g_pagers[i]->items); ytc_free(g_pagers[i]->token); ytc_free(g_pagers[i]); g_pagers[i] = 0; }
	if (remove_id) { simple_ok(resp, 200, "<ok/>"); return; }
	ytc_video v;
	meta_get(vid, &v);
	buf x; buf_init(&x);
	buf_puts(&x, "<?xml version='1.0' encoding='UTF-8'?>");
	gd_video_entry(&x, &v, 1, vid, 0);
	resp_xml(resp, 201, &x);
	video_free(&v);
}

/* the signed-in account's channel id (cached per token) */
static int account_cid(char out[25]) {
	static char key[12], cid[25];
	char k[12];
	tok_key(k);
	if (cid[0] && !strcmp(key, k)) { strcpy(out, cid); return 1; }
	out[0] = 0;
	for (int cl = 0; cl < 2 && !out[0]; cl++) {
		cJSON *r = it_call(cl ? CLIENT_WEB : CLIENT_TV, "account/accounts_list", "", g_tok, 0);
		const cJSON *ai = jfind(r, "accountItem");
		if (ai) first_channel_id(ai, out);
		if (!out[0]) first_channel_id(r, out);
		if (!out[0]) { /* the TV list has the channel id without "UC" as the offline cache key */
			const char *ck = jstr(jfind(ai, "offlineCacheKeyToken"), "clientCacheKey");
			if (ck && strlen(ck) == 22) { strcpy(out, "UC"); strcat(out, ck); }
		}
		static int dumped;
		if (!out[0] && r && !cl && !dumped++) { /* what YouTube says about the account (once per run) */
			char *js = cJSON_PrintUnformatted(ai ? ai : r);
			if (js) {
				int n = (int)strlen(js);
				for (int o = 0; o < n && o < 3000; o += 250) {
					buf m; buf_init(&m); buf_puts(&m, "[core] account: "); buf_put(&m, js + o, n - o < 250 ? n - o : 250);
					ytc_log(m.p); buf_free(&m);
				}
				ytc_free(js);
			}
		}
		cJSON_Delete(r);
	}
	if (out[0]) { strcpy(cid, out); strcpy(key, k); }
	{ buf m; buf_init(&m); buf_puts(&m, "[core] your channel: "); buf_puts(&m, out[0] ? out : "not found"); ytc_log(m.p); buf_free(&m); }
	return out[0] != 0;
}

/* <content ...>text</content> of the app's Atom entry, XML entities decoded */
static char *atom_content(const char *body) {
	const char *p = body ? strstr(body, "<content") : 0;
	if (!p || !(p = strchr(p, '>'))) return 0;
	p++;
	const char *e = strstr(p, "</content>");
	if (!e) return 0;
	buf b; buf_init(&b);
	while (p < e) {
		if (*p == '&') {
			static const struct { const char *ent; char c; } E[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
			int done = 0;
			for (int i = 0; i < 5 && !done; i++) { int n = (int)strlen(E[i].ent); if (!strncmp(p, E[i].ent, n)) { buf_putc(&b, E[i].c); p += n; done = 1; } }
			if (done) continue;
		}
		buf_putc(&b, *p++);
	}
	return buf_take(&b);
}

static void post_comment(ytc_response *resp, const char *vid, const char *body) {
	if (!g_tok) { need_auth(resp); return; }
	char *msg = atom_content(body);
	if (!msg || !*msg) { ytc_free(msg); resp_error(resp, 400, "InvalidEntryException", "empty comment"); return; }
	/* the comment section's token, then its first page as this user: it carries createCommentParams */
	cJSON *r = it_next_mask(vid, "contents.twoColumnWatchNextResults.results.results.contents.itemSectionRenderer");
	tokctx t = {0};
	jfind_all(r, "itemSectionRenderer", find_comment_section, &t);
	char *ctok = t.tok ? ytc_strdup(t.tok) : 0;
	cJSON_Delete(r);
	char *params = 0;
	int client = CLIENT_WEB;
	/* the sign-in is the TV client's: WEB may refuse its token (HTTP 400), so TV too */
	static const int tries[4] = {CLIENT_WEB, CLIENT_TV, CLIENT_ANDROID_VR, CLIENT_VISIONOS};
	static const char *const names[4] = {"WEB", "TV", "android_vr", "visionOS"};
	for (int c = 0; c < 4 && !params; c++) {
		client = tries[c];
		buf b; buf_init(&b);
		if (ctok && !c) { buf_puts(&b, "\"continuation\":"); json_escape(&b, ctok); }
		else { buf_puts(&b, "\"videoId\":"); json_escape(&b, vid); }
		int st = 0;
		r = it_call(client, "next", b.p, g_tok, &st);
		buf_free(&b);
		const char *cp = jstr(jfind(r, "createCommentEndpoint"), "createCommentParams");
		if (cp) params = ytc_strdup(cp);
		buf m; buf_init(&m);
		buf_puts(&m, "[core] comment form via "); buf_puts(&m, names[c]); buf_puts(&m, ": HTTP "); buf_putll(&m, st);
		buf_puts(&m, params ? ", found" : ", none"); ytc_log(m.p); buf_free(&m);
		cJSON_Delete(r);
	}
	ytc_free(ctok);
	if (!params) { ytc_free(msg); resp_error(resp, 403, "ServiceForbiddenException", "Commenting is not available with this sign-in (YouTube's TV sign-in) or for this video"); return; }
	buf b; buf_init(&b);
	buf_puts(&b, "\"commentText\":"); json_escape(&b, msg); buf_puts(&b, ",\"createCommentParams\":"); json_escape(&b, params);
	int st = 0;
	r = it_call(client, "comment/create_comment", b.p, g_tok, &st);
	{ buf m; buf_init(&m); buf_puts(&m, "[core] create_comment: HTTP "); buf_putll(&m, st); ytc_log(m.p); buf_free(&m); }
	buf_free(&b);
	ytc_free(params);
	cJSON_Delete(r);
	if (st == 401) { ytc_free(msg); need_auth(resp); return; }
	if (st != 200) { ytc_free(msg); resp_error(resp, 403, "ServiceForbiddenException", "YouTube refused the comment"); return; }
	for (int i = 0; i < 3; i++) if (!strcmp(g_comments[i].vid, vid)) clist_clear(&g_comments[i]); /* show it on reload */
	gd_comment c;
	memset(&c, 0, sizeof(c));
	c.id = ytc_strdup("new");
	c.text = msg;
	c.author = ytc_strdup("You");
	c.published = ytc_now();
	buf x; buf_init(&x);
	gd_comment_entry(&x, &c, vid);
	buf y; buf_init(&y);
	buf_puts(&y, "<?xml version='1.0' encoding='UTF-8'?><entry "); buf_puts(&y, GD_NS); buf_putc(&y, '>');
	buf_puts(&y, x.p + 7); /* after "<entry>" */
	resp_xml(resp, 201, &y);
	buf_free(&x);
	ytc_free(c.id); ytc_free(c.text); ytc_free(c.author);
}

static void complaint(ytc_response *resp) {
	/* YouTube has no public reporting endpoint for this client: accept it like the bridge server did */
	simple_ok(resp, 201, "<entry xmlns='http://www.w3.org/2005/Atom'><id>tag:youtube.com,2008:complaint</id></entry>");
}

/* POST users/default/subscriptions/batch: the app unsubscribes this way */
static void subscriptions_batch(ytc_response *resp, const char *body) {
	if (!g_tok) { need_auth(resp); return; }
	buf out; buf_init(&out);
	buf_puts(&out, "<?xml version='1.0' encoding='UTF-8'?><feed "); buf_puts(&out, GD_NS); buf_putc(&out, '>');
	const char *p = body ? body : "";
	char done[40][25];
	int nd = 0;
	while ((p = strstr(p, "UC")) && nd < 40) {
		int n = 0;
		while (p[n] == '-' || p[n] == '_' || (p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'z') || (p[n] >= 'A' && p[n] <= 'Z')) n++;
		if (n != 24) { p += 2; continue; }
		char cid[25]; memcpy(cid, p, 24); cid[24] = 0;
		p += 24;
		int dup = 0;
		for (int i = 0; i < nd; i++) if (!strcmp(done[i], cid)) dup = 1;
		if (dup) continue;
		strcpy(done[nd++], cid);
		buf b; buf_init(&b);
		buf_puts(&b, "\"channelIds\":[\""); buf_puts(&b, cid); buf_puts(&b, "\"]");
		int st = 0;
		cJSON *r = it_call(CLIENT_TV, "subscription/unsubscribe", b.p, g_tok, &st);
		cJSON_Delete(r);
		buf_free(&b);
		{ buf m; buf_init(&m); buf_puts(&m, "[core] unsubscribe "); buf_puts(&m, cid); buf_puts(&m, " (batch): HTTP "); buf_putll(&m, st); ytc_log(m.p); buf_free(&m); }
		buf_puts(&out, "<entry><id>tag:youtube.com,2008:user:default:subscription:"); buf_puts(&out, cid);
		buf_puts(&out, "</id><batch:operation type='delete'/><batch:status code='200' reason='Success'/></entry>");
	}
	if (!nd) ytc_log("[core] subscriptions batch: no channel ids in the request");
	buf_puts(&out, "</feed>");
	resp_xml(resp, 200, &out);
}

/* POST users/default/{favorites,watch_later}/batch: deletes */
static void list_batch(ytc_response *resp, const char *list, const char *body) {
	if (!g_tok) { need_auth(resp); return; }
	buf out; buf_init(&out);
	buf_puts(&out, "<?xml version='1.0' encoding='UTF-8'?><feed "); buf_puts(&out, GD_NS); buf_putc(&out, '>');
	const char *p = body ? body : "";
	char done[40][12];
	int nd = 0;
	while ((p = strpbrk(p, ":/")) && nd < 40) {
		p++;
		int n = 0;
		while (p[n] && (p[n] == '-' || p[n] == '_' || (p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'z') || (p[n] >= 'A' && p[n] <= 'Z'))) n++;
		if (n != 11 || (p[n] && p[n] != '<' && p[n] != '?' && p[n] != '\'' && p[n] != '"')) continue;
		char id[12]; memcpy(id, p, 11); id[11] = 0;
		int dup = 0;
		for (int i = 0; i < nd; i++) if (!strcmp(done[i], id)) dup = 1;
		if (dup) continue;
		strcpy(done[nd++], id);
		ytc_response r; memset(&r, 0, sizeof(r));
		edit_list(&r, list, 0, id);
		ytc_response_free(&r);
		buf_puts(&out, "<entry><id>tag:youtube.com,2008:favorite:"); buf_puts(&out, id);
		buf_puts(&out, "</id><batch:status code='200'/></entry>");
	}
	buf_puts(&out, "</feed>");
	resp_xml(resp, 200, &out);
}

/* GET /yt3/...: auto-generated avatars are HTTPS-only, the app fetches over HTTP */
static void avatar_proxy(ytc_response *resp, const char *path) {
	buf u; buf_init(&u);
	buf_puts(&u, "https://yt3.ggpht.com"); buf_puts(&u, path + 4);
	char *out = 0;
	int n = 0, st = 0;
	int r = ytc_http("GET", u.p, 0, 0, 0, 0, &st, &out, &n);
	buf_free(&u);
	resp->handled = 1;
	if (r < 0 || st != 200) { ytc_free(out); resp->status = 404; resp->content_type = "text/plain"; resp->body = ytc_strdup(""); return; }
	resp->status = 200;
	resp->content_type = "image/jpeg";
	resp->body = out;
	resp->body_len = n;
}

/* ------------------------------------------------------------------ own playlists */
static void collect_playlist_tile(const cJSON *t, void *ctx) { /* TV library tiles */
	plist *l = (plist *)ctx;
	const char *ct = jstr(t, "contentType");
	const char *id = jstr(t, "contentId");
	if (!ct || strcmp(ct, "TILE_CONTENT_TYPE_PLAYLIST") || !id) return;
	for (int i = 0; i < l->n; i++) if (l->p[i].id && !strcmp(l->p[i].id, id)) return;
	if (l->n == l->cap) {
		int nc = l->cap ? l->cap * 2 : 16;
		gd_playlist *n = (gd_playlist *)ytc_realloc(l->p, nc * sizeof(gd_playlist));
		if (!n) return;
		l->p = n; l->cap = nc;
	}
	gd_playlist *p = &l->p[l->n++];
	memset(p, 0, sizeof(*p));
	p->id = ytc_strdup(id);
	p->title = jtext(J(J(J(t, "metadata"), "tileMetadataRenderer"), "title"));
	const cJSON *vid = jfind(J(t, "onSelectCommand"), "videoId");
	if (cJSON_IsString(vid) && strlen(vid->valuestring) == 11) strcpy(p->thumb_video, vid->valuestring);
	char *cnt = jtext(jfind(J(t, "header"), "thumbnailOverlayTimeStatusRenderer"));
	if (cnt) { p->count = parse_count(cnt); ytc_free(cnt); }
}

static void my_playlists(ytc_response *resp, const req_url *u) {
	if (!g_tok) { need_auth(resp); return; }
	char cid[25] = "";
	account_cid(cid);
	plist l = {0, 0, 0};
	static const char *const ids[] = {"FEplaylist_aggregation", "FElibrary"};
	for (int i = 0; i < 2 && !l.n; i++) {
		buf b; buf_init(&b);
		buf_puts(&b, "\"browseId\":\""); buf_puts(&b, ids[i]); buf_putc(&b, '"');
		int st = 0;
		cJSON *r = it_call(CLIENT_TV, "browse", b.p, g_tok, &st);
		buf_free(&b);
		jfind_all(r, "tileRenderer", collect_playlist_tile, &l);
		jfind_all(r, "lockupViewModel", collect_playlist, &l);
		cJSON_Delete(r);
		buf m; buf_init(&m);
		buf_puts(&m, "[core] playlists via "); buf_puts(&m, ids[i]); buf_puts(&m, ": HTTP "); buf_putll(&m, st);
		buf_puts(&m, ", "); buf_putll(&m, l.n); ytc_log(m.p); buf_free(&m);
	}
	/* drop the automatic lists (Liked videos, Watch later): they have their own pages */
	int k = 0;
	for (int i = 0; i < l.n; i++) {
		if (l.p[i].id && (!strcmp(l.p[i].id, "LL") || !strcmp(l.p[i].id, "WL") || !strncmp(l.p[i].id, "VLLL", 4) || !strncmp(l.p[i].id, "VLWL", 4)))
			{ ytc_free(l.p[i].id); ytc_free(l.p[i].title); continue; }
		if (l.p[i].id && !strncmp(l.p[i].id, "VL", 2)) memmove(l.p[i].id, l.p[i].id + 2, strlen(l.p[i].id) - 1);
		l.p[k++] = l.p[i];
	}
	l.n = k;
	if (!l.n && cid[0]) { ytc_free(l.p); playlists_feed(resp, u, cid); return; }
	int start, per;
	paging(u->query, &start, &per);
	buf q; buf_init(&q);
	query_wo_paging(u->query, &q);
	buf b; buf_init(&b);
	gd_feed_begin(&b, "Playlists", "tag:youtube.com,2008:user:default:playlists", "playlistLink", u->path, q.p, start, per, l.n, l.n > start - 1 + per);
	for (int i = start - 1; i < l.n && i < start - 1 + per; i++) { strcpy(l.p[i].channel_id, cid); gd_playlist_entry(&b, &l.p[i]); }
	gd_feed_end(&b);
	resp_xml(resp, 200, &b);
	for (int i = 0; i < l.n; i++) { ytc_free(l.p[i].id); ytc_free(l.p[i].title); }
	ytc_free(l.p);
	buf_free(&q);
}

static void drop_playlist_pagers(void) {
	for (int i = 0; i < PAGERS; i++)
		if (g_pagers[i] && g_pagers[i]->kind == PG_PLAYLIST)
			{ vlist_free(&g_pagers[i]->items); ytc_free(g_pagers[i]->token); ytc_free(g_pagers[i]); g_pagers[i] = 0; }
}

/* POST users/default/playlists: <entry><title>..</title><summary>..</summary>[<yt:private/>]</entry> */
static void create_playlist(ytc_response *resp, const char *body) {
	if (!g_tok) { need_auth(resp); return; }
	char title[160], desc[400];
	xml_value(body, "<title", title, sizeof(title));
	xml_value(body, "<summary", desc, sizeof(desc));
	if (!title[0]) { resp_error(resp, 400, "InvalidEntryException", "missing title"); return; }
	int priv = body && strstr(body, "yt:private");
	buf b; buf_init(&b);
	buf_puts(&b, "\"title\":"); json_escape(&b, title);
	buf_puts(&b, ",\"privacyStatus\":\""); buf_puts(&b, priv ? "PRIVATE" : "PUBLIC"); buf_putc(&b, '"');
	int st = 0;
	cJSON *r = it_call(CLIENT_TV, "playlist/create", b.p, g_tok, &st);
	if (st == 400) { /* some versions want a video list, even an empty one */
		cJSON_Delete(r);
		buf_puts(&b, ",\"videoIds\":[]");
		r = it_call(CLIENT_TV, "playlist/create", b.p, g_tok, &st);
	}
	buf_free(&b);
	const char *id = jstr(r, "playlistId");
	if (id && desc[0]) { /* the description is set afterwards: playlist/create has no field for it */
		buf d; buf_init(&d);
		buf_puts(&d, "\"playlistId\":"); json_escape(&d, id);
		buf_puts(&d, ",\"actions\":[{\"action\":\"ACTION_SET_PLAYLIST_DESCRIPTION\",\"playlistDescription\":"); json_escape(&d, desc); buf_puts(&d, "}]");
		cJSON *x = it_call(CLIENT_TV, "browse/edit_playlist", d.p, g_tok, 0);
		cJSON_Delete(x);
		buf_free(&d);
	}
	{ buf m; buf_init(&m); buf_puts(&m, "[core] playlist/create: HTTP "); buf_putll(&m, st); buf_puts(&m, id ? " ok" : " no id"); ytc_log(m.p); buf_free(&m); }
	if (st == 401) { cJSON_Delete(r); need_auth(resp); return; }
	/* not 403: the app takes a 403 for "signed out" and asks to sign in again */
	/* YouTube answers "Precondition check failed" for the TV sign-in, with or without
	 * videos (the TV app can't create playlists either). Not 403 (the app asks to sign
	 * in again) and not 400 (the app says the name is taken): a plain error */
	if (!id) { cJSON_Delete(r); resp_error(resp, 500, "InternalServerError", "YouTube does not allow creating playlists with this sign-in"); return; }
	gd_playlist p;
	memset(&p, 0, sizeof(p));
	p.id = ytc_strdup(id);
	p.title = ytc_strdup(title);
	account_cid(p.channel_id);
	cJSON_Delete(r);
	buf x; buf_init(&x);
	gd_playlist_entry(&x, &p);
	buf y; buf_init(&y);
	buf_puts(&y, "<?xml version='1.0' encoding='UTF-8'?><entry "); buf_puts(&y, GD_NS); buf_putc(&y, '>');
	buf_puts(&y, x.p + 7);
	resp_xml(resp, 201, &y);
	buf_free(&x);
	ytc_free(p.id); ytc_free(p.title);
}

static void delete_playlist(ytc_response *resp, const char *plid) {
	if (!g_tok) { need_auth(resp); return; }
	buf b; buf_init(&b);
	buf_puts(&b, "\"playlistId\":"); json_escape(&b, plid);
	int st = 0;
	cJSON *r = it_call(CLIENT_TV, "playlist/delete", b.p, g_tok, &st);
	cJSON_Delete(r);
	buf_free(&b);
	if (st == 401) { need_auth(resp); return; }
	drop_playlist_pagers();
	simple_ok(resp, 200, "<ok/>");
}

/* POST /feeds/api/playlists/ID (add a video), DELETE /feeds/api/playlists/ID/ENTRY (remove) */
static void playlist_edit(ytc_response *resp, const char *plid, const char *body, const char *remove_entry) {
	if (!g_tok) { need_auth(resp); return; }
	char vid[64];
	if (remove_entry) { strncpy(vid, remove_entry, sizeof(vid) - 1); vid[sizeof(vid) - 1] = 0; }
	else if (!xml_value(body, "<id", vid, sizeof(vid)) && !xml_value(body, "<yt:videoid", vid, sizeof(vid))) {
		resp_error(resp, 400, "InvalidEntryException", "missing video id"); return;
	}
	int vl = (int)strlen(vid);
	if (vl > 11) memmove(vid, vid + vl - 11, 12);
	buf b; buf_init(&b);
	buf_puts(&b, "\"playlistId\":"); json_escape(&b, plid); buf_puts(&b, ",\"actions\":[{");
	if (remove_entry) buf_puts(&b, "\"action\":\"ACTION_REMOVE_VIDEO_BY_VIDEO_ID\",\"removedVideoId\":\"");
	else buf_puts(&b, "\"action\":\"ACTION_ADD_VIDEO\",\"addedVideoId\":\"");
	buf_puts(&b, vid); buf_puts(&b, "\"}]");
	int st = 0;
	cJSON *r = it_call(CLIENT_TV, "browse/edit_playlist", b.p, g_tok, &st);
	cJSON_Delete(r);
	buf_free(&b);
	if (st == 401) { need_auth(resp); return; }
	drop_playlist_pagers();
	if (remove_entry) { simple_ok(resp, 200, "<ok/>"); return; }
	ytc_video v;
	meta_get(vid, &v);
	buf x; buf_init(&x);
	buf_puts(&x, "<?xml version='1.0' encoding='UTF-8'?>");
	gd_video_entry(&x, &v, 1, 0, 0);
	resp_xml(resp, 201, &x);
	video_free(&v);
}

char g_app_region[3];
/* ------------------------------------------------------------------ dispatcher */
static int seg(const char *path, int idx, char *out, int max) { /* idx-th path segment */
	const char *p = path;
	for (int i = 0; i <= idx; i++) {
		while (*p == '/') p++;
		if (!*p) { out[0] = 0; return 0; }
		const char *e = strchr(p, '/');
		int l = e ? (int)(e - p) : (int)strlen(p);
		if (i == idx) {
			if (l >= max) l = max - 1;
			memcpy(out, p, l);
			out[l] = 0;
			return 1;
		}
		p += l;
	}
	return 0;
}

void ytc_init(void) {
	cJSON_Hooks h = {ytc_json_malloc, ytc_free}; /* parse trees in their own pool on the Vita */
	cJSON_InitHooks(&h);
	media_init();
}

/* dry = 1: only report whether the request would be handled (no network, no side effects) */
/* The URL and its path segments live on the heap: ytc_wants() runs on the app's own
 * threads (e.g. the player's SceVideoCoreNetFileSource), whose stacks are small, and
 * a ~4 KB frame overflowed one (data abort when a video started, 1.9.2). */
static int dispatch_impl(const char *method, const char *url, const char *range, const char *body, ytc_response *resp, int dry,
                         req_url *up, char (*s)[128]) {
	(void)url;
	int get = !strcmp(method, "GET");
	if (!dry) { /* region=auto: follow the country the app asks for (its restriction= parameter) */
		char r[8];
		qget(up->query, "restriction", r, sizeof(r));
		if (strlen(r) == 2) { ytc_lock(); g_app_region[0] = r[0] & ~0x20; g_app_region[1] = r[1] & ~0x20; g_app_region[2] = 0; ytc_unlock(); }
	}
	for (int i = 0; i < 8; i++) seg(up->path, i, s[i], sizeof(s[i]));

	if (!strcmp(up->path, "/youtube/accounts/registerDevice")) {
		if (dry) return 1;
		buf b; buf_init(&b);
		buf_puts(&b, "DeviceId=59747265766976650\nDeviceKey=WVRSZXZpdmVEZXZpY2VLZXk=\n");
		resp->handled = 1; resp->status = 200; resp->content_type = "text/plain";
		resp->body_len = b.len; resp->body = buf_take(&b);
		return 1;
	}
	if (!strcmp(up->path, "/accounts/ClientLogin")) {
		if (dry) return 1;
		buf b; buf_init(&b);
		buf_puts(&b, "Error=BadAuthentication\nInfo=WebLoginRequired\n");
		resp->handled = 1; resp->status = 403; resp->content_type = "text/plain";
		resp->body_len = b.len; resp->body = buf_take(&b);
		return 1;
	}
	if (get && !strcmp(up->path, "/schemas/2007/categories.cat")) { if (!dry) categories(resp); return 1; }
	if ((get || !strcmp(method, "HEAD")) && !strcmp(s[0], "yt3") && s[1][0]) { if (!dry) avatar_proxy(resp, up->path); return 1; }
	/* sign-in (auth.c) */
	if (get && !strcmp(up->path, "/signin/start")) { if (!dry) auth_start(resp); return 1; }
	if (get && !strcmp(up->path, "/signin/poll")) {
		if (!dry) { char sid[24]; qget(up->query, "sid", sid, sizeof(sid)); auth_poll(resp, sid); }
		return 1;
	}
	if (!get && !strcmp(up->path, "/o/oauth2/token")) { if (!dry) auth_token(resp, body); return 1; }
	if (ytc_cfg.play && (get || !strcmp(method, "HEAD")) && !strcmp(s[0], "vp") && strlen(s[1]) == 11 && s[2][0]) {
		if (!dry) video(resp, s[1], (int)ytc_atoll(s[2]), !get, range);
		return 1;
	}
	if (strcmp(s[0], "feeds") || strcmp(s[1], "api")) return 0;

	if (get && !strcmp(s[2], "channelstandardfeeds")) { if (!dry) channel_standard_feed(resp, up, s[4][0] ? s[4] : s[3]); return 1; }
	if (get && !strcmp(s[2], "channels") && !s[3][0]) { if (!dry) channels_search(resp, up); return 1; }
	if (get && !strcmp(s[2], "standardfeeds")) { if (!dry) standard_feed(resp, up, s[4][0] ? s[4] : s[3]); return 1; }
	if (!strcmp(s[2], "videos")) {
		if (!s[3][0] && get) {
			if (dry) return 1;
			char q[256], v[32];
			qget(up->query, "q", q, sizeof(q));
			if (!q[0]) { standard_feed(resp, up, "most_popular"); return 1; }
			qget(up->query, "orderby", v, sizeof(v));
			int sort = !strcmp(v, "published") ? 2 : !strcmp(v, "viewCount") ? 3 : !strcmp(v, "rating") ? 1 : 0;
			qget(up->query, "time", v, sizeof(v));
			int upl = !strcmp(v, "today") ? 2 : !strcmp(v, "this_week") ? 3 : !strcmp(v, "this_month") ? 4 : 0;
			buf t; buf_init(&t); buf_puts(&t, "Videos matching: "); buf_puts(&t, q);
			search_feed(resp, up, q, sort, upl, t.p);
			buf_free(&t);
			return 1;
		}
		if (!strcmp(s[3], "batch") && !get) { if (!dry) batch(resp, body); return 1; }
		if (strlen(s[3]) == 11 && get) {
			if (!s[4][0]) {
				if (dry) return 1;
				ytc_video v;
				meta_get(s[3], &v);
				if (!v.title || !*v.title) { video_free(&v); resp_error(resp, 404, "ResourceNotFoundException", "Video not found"); return 1; }
				buf b; buf_init(&b);
				buf_puts(&b, "<?xml version='1.0' encoding='UTF-8'?>");
				gd_video_entry(&b, &v, 1, 0, 0);
				resp_xml(resp, 200, &b);
				video_free(&v);
				return 1;
			}
			if (!strcmp(s[4], "related")) {
				if (dry) return 1;
				char key[64] = "related:"; strcat(key, s[3]);
				render_page(resp, up, pager_get(key, PG_RELATED, s[3], 0), "Related videos", "tag:youtube.com,2008:related", 0);
				return 1;
			}
			if (!strcmp(s[4], "comments")) { if (!dry) comments_feed(resp, up, s[3]); return 1; }
		}
		if (strlen(s[3]) == 11 && !strcmp(s[4], "ratings") && !strcmp(method, "POST")) { if (!dry) rate_video(resp, s[3], body); return 1; }
		if (strlen(s[3]) == 11 && !strcmp(s[4], "comments") && !s[5][0] && !strcmp(method, "POST")) { if (!dry) post_comment(resp, s[3], body); return 1; }
		if (strlen(s[3]) == 11 && !strcmp(s[4], "complaints") && !strcmp(method, "POST")) { if (!dry) complaint(resp); return 1; }
		return 0; /* complaints, posting comments -> forwarded */
	}
	if (!strcmp(s[2], "playlists") && s[3][0] && !s[4][0] && !strcmp(method, "POST")) { if (!dry) playlist_edit(resp, s[3], body, 0); return 1; }
	if (!strcmp(s[2], "playlists") && s[3][0] && s[4][0] && !strcmp(method, "DELETE")) { if (!dry) playlist_edit(resp, s[3], body, s[4]); return 1; }
	if (!strcmp(s[2], "playlists") && s[3][0] && !s[4][0] && get) {
		if (dry) return 1;
		char key[256] = "playlist:"; strncat(key, s[3], 200);
		if (g_tok) { char k[12]; tok_key(k); strcat(key, ":"); strcat(key, k); } /* private playlists are per account */
		render_page(resp, up, pager_get(key, PG_PLAYLIST, s[3], 0), "Playlist", "tag:youtube.com,2008:playlist", 0);
		return 1;
	}
	if (!strcmp(s[2], "users") && !strcmp(s[3], "default")) {
		const char *f = s[4];
		if (get && !f[0]) { if (!dry) account_profile(resp); return 1; }
		if (get && !strcmp(f, "recommendations") && !s[5][0]) {
			if (!dry) auth_feed(resp, up, "FEwhat_to_watch", "Recommended for you", "tag:youtube.com,2008:user:default:recommendations");
			return 1;
		}
		if (get && !strcmp(f, "newsubscriptionvideos") && !s[5][0]) {
			if (!dry) auth_feed(resp, up, "FEsubscriptions", "New subscription videos", "tag:youtube.com,2008:user:default:newsubscriptionvideos");
			return 1;
		}
		if (get && (!strcmp(f, "favorites") || !strcmp(f, "watch_later")) && !s[5][0]) {
			if (!dry) auth_feed(resp, up, f[0] == 'f' ? "VLLL" : "VLWL", f[0] == 'f' ? "Favorites" : "Watch Later",
			                   f[0] == 'f' ? "tag:youtube.com,2008:user:default:favorites" : "tag:youtube.com,2008:user:default:watch_later");
			return 1;
		}
		if ((!strcmp(f, "favorites") || !strcmp(f, "watch_later"))) {
			const char *list = f[0] == 'f' ? "LL" : "WL";
			if (!strcmp(method, "POST") && !s[5][0]) { if (!dry) edit_list(resp, list, body, 0); return 1; }
			if (!strcmp(method, "POST") && !strcmp(s[5], "batch")) { if (!dry) list_batch(resp, list, body); return 1; }
			if (!strcmp(method, "DELETE") && s[5][0]) { if (!dry) edit_list(resp, list, body, s[5]); return 1; }
		}
		if (!strcmp(f, "subscriptions")) {
			if (get && !s[5][0]) { if (!dry) subscriptions_list(resp, up); return 1; }
			if (!strcmp(method, "POST") && !s[5][0]) { if (!dry) subscribe(resp, body, 0); return 1; }
			if (!strcmp(method, "POST") && !strcmp(s[5], "batch")) { if (!dry) subscriptions_batch(resp, body); return 1; }
			if (!strcmp(method, "DELETE") && s[5][0]) { if (!dry) subscribe(resp, body, s[5]); return 1; }
		}
		if (get && (!strcmp(f, "playlists") || !strcmp(f, "uploads")) && !s[5][0]) {
			if (dry) return 1;
			char cid[25];
			if (!g_tok) { need_auth(resp); return 1; }
			if (!account_cid(cid)) { empty_feed(resp, up, f[0] == 'p' ? "playlistLink" : "video"); return 1; }
			if (f[0] == 'p') my_playlists(resp, up);
			else {
				char key[64] = "uploads:"; strcat(key, cid);
				render_page(resp, up, pager_get(key, PG_UPLOADS, cid, 0), "Uploads", "tag:youtube.com,2008:uploads", 0);
			}
			return 1;
		}
		if (get && !strcmp(f, "events") && !s[5][0]) { if (!dry) empty_feed(resp, up, "video"); return 1; }
		if (!strcmp(f, "playlists") && !strcmp(method, "POST") && !s[5][0]) { if (!dry) create_playlist(resp, body); return 1; }
		if (!strcmp(f, "playlists") && !strcmp(method, "DELETE") && s[5][0]) { if (!dry) delete_playlist(resp, s[5]); return 1; }
		return 0;
	}
	if (!strcmp(s[2], "users") && s[3][0] && strcmp(s[3], "default") && get &&
	    (!s[4][0] || !strcmp(s[4], "events") || !strcmp(s[4], "subscriptions") || !strcmp(s[4], "uploads") || !strcmp(s[4], "playlists")) &&
	    !s[5][0]) {
		if (dry) return 1;
		char cid[25];
		if (!strcmp(s[4], "events") || !strcmp(s[4], "subscriptions")) { empty_feed(resp, up, "video"); return 1; }
		if (!resolve_channel(s[3], cid)) { resp_error(resp, 404, "ResourceNotFoundException", "unknown user"); return 1; }
		if (!s[4][0]) {
			gd_channel c;
			channel_info(cid, &c);
			buf b; buf_init(&b);
			gd_profile_entry(&b, &c);
			resp_xml(resp, 200, &b);
			channel_free(&c);
			return 1;
		}
		if (!strcmp(s[4], "uploads")) {
			char key[64] = "uploads:"; strcat(key, cid);
			render_page(resp, up, pager_get(key, PG_UPLOADS, cid, 0), "Uploads", "tag:youtube.com,2008:uploads", 0);
			return 1;
		}
		playlists_feed(resp, up, cid);
		return 1;
	}
	/* everything else (signed-in feeds, POSTs) is not handled yet */
	return 0;
}


static int dispatch(const char *method, const char *url, const char *range, const char *body, ytc_response *resp, int dry) {
	struct dframe { req_url u; char s[8][128]; } *f = (struct dframe *)ytc_malloc(sizeof(struct dframe));
	if (!f) return 0;
	parse_url(url, &f->u);
	int r = dispatch_impl(method, url, range, body, resp, dry, &f->u, f->s);
	ytc_free(f);
	return r;
}

int ytc_wants(const char *method, const char *url) { return dispatch(method, url, 0, 0, 0, 1); }

void ytc_handle(const char *method, const char *url, const char *auth, const char *range, const char *body, int body_len,
                ytc_response *resp) {
	(void)body_len;
	memset(resp, 0, sizeof(*resp));
	g_tok = 0;
	if (auth && (!strncmp(auth, "Bearer ", 7) || !strncmp(auth, "bearer ", 7)) && auth[7]) g_tok = auth + 7;
	dispatch(method, url, range, body, resp, 0);
	g_tok = 0;
}
