/* InnerTube client + renderer extractors (port of server/ytrevive/innertube.py) */
#include <string.h>
#include "yt.h"

/* ------------------------------------------------------------------ vlist */
void video_free(ytc_video *v) {
	ytc_free(v->title); ytc_free(v->author); ytc_free(v->desc); ytc_free(v->category);
	memset(v, 0, sizeof(*v));
}
void video_copy(ytc_video *d, const ytc_video *s) {
	*d = *s;
	d->title = ytc_strdup(s->title); d->author = ytc_strdup(s->author);
	d->desc = ytc_strdup(s->desc); d->category = ytc_strdup(s->category);
	d->favorite_id = 0;
}
void vlist_init(vlist *l) { l->v = 0; l->n = l->cap = 0; }
void vlist_free(vlist *l) {
	for (int i = 0; i < l->n; i++) video_free(&l->v[i]);
	ytc_free(l->v);
	vlist_init(l);
}
void vlist_push(vlist *l, const ytc_video *v) {
	if (l->n == l->cap) {
		int nc = l->cap ? l->cap * 2 : 32;
		ytc_video *nv = (ytc_video *)ytc_realloc(l->v, nc * sizeof(ytc_video));
		if (!nv) return;
		l->v = nv; l->cap = nc;
	}
	video_copy(&l->v[l->n++], v);
}
int vlist_has(const vlist *l, const char *id) {
	for (int i = 0; i < l->n; i++) if (!strcmp(l->v[i].id, id)) return 1;
	return 0;
}

/* ------------------------------------------------------------------ json helpers */
cJSON *J(const cJSON *o, const char *key) { return o ? cJSON_GetObjectItemCaseSensitive(o, key) : 0; }
const char *jstr(const cJSON *o, const char *key) {
	cJSON *v = J(o, key);
	return cJSON_IsString(v) ? v->valuestring : 0;
}

char *jtext(const cJSON *o) {
	buf b; buf_init(&b);
	if (cJSON_IsString(o)) buf_puts(&b, o->valuestring);
	else if (o) {
		const char *s = jstr(o, "simpleText");
		if (s) buf_puts(&b, s);
		else if (J(o, "runs")) {
			cJSON *r;
			cJSON_ArrayForEach(r, J(o, "runs")) buf_puts(&b, jstr(r, "text"));
		} else if ((s = jstr(o, "content"))) buf_puts(&b, s);
	}
	return buf_take(&b);
}

void jfind_all(const cJSON *o, const char *key, void (*cb)(const cJSON *, void *), void *ctx) {
	if (!o) return;
	const cJSON *c;
	for (c = o->child; c; c = c->next) {
		if (c->string && !strcmp(c->string, key)) cb(c, ctx);
		if (c->child) jfind_all(c, key, cb, ctx);
	}
}

static const cJSON *jfind_rec(const cJSON *o, const char *key) {
	for (const cJSON *c = o->child; c; c = c->next) {
		if (c->string && !strcmp(c->string, key)) return c;
		if (c->child) { const cJSON *r = jfind_rec(c, key); if (r) return r; }
	}
	return 0;
}
const cJSON *jfind(const cJSON *o, const char *key) { return o ? jfind_rec(o, key) : 0; }

static int first_cid_rec(const cJSON *o, char out[25]) {
	for (const cJSON *c = o->child; c; c = c->next) {
		if (c->string && !strcmp(c->string, "browseId") && cJSON_IsString(c) &&
		    !strncmp(c->valuestring, "UC", 2) && strlen(c->valuestring) == 24) {
			memcpy(out, c->valuestring, 25);
			return 1;
		}
		if (c->child && first_cid_rec(c, out)) return 1;
	}
	return 0;
}
int first_channel_id(const cJSON *o, char out[25]) { out[0] = 0; return o ? first_cid_rec(o, out) : 0; }

/* ------------------------------------------------------------------ parsing helpers */
static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int ci_has(const char *s, const char *w) { /* case-insensitive substring */
	if (!s) return 0;
	int n = (int)strlen(w);
	for (; *s; s++) {
		int i = 0;
		while (i < n && s[i] && ((s[i] | 32) == (w[i] | 32))) i++;
		if (i == n) return 1;
	}
	return 0;
}

long long parse_count(const char *s) {
	if (!s) return 0;
	while (*s && !is_digit(*s)) s++;
	if (!*s) return 0;
	long long ip = 0, frac = 0, fdiv = 1;
	int seen_dot = 0, seen_comma = 0;
	const char *p = s;
	for (; *p; p++) {
		if (is_digit(*p)) {
			if (seen_dot) { frac = frac * 10 + (*p - '0'); fdiv *= 10; }
			else ip = ip * 10 + (*p - '0');
		} else if (*p == ',') seen_comma = 1;
		else if (*p == '.' && !seen_dot) seen_dot = 1;
		else break;
	}
	(void)seen_comma;
	while (*p == ' ' || (unsigned char)*p == 0xC2 || (unsigned char)*p == 0xA0) p++;
	long long mult = 1;
	if (*p == 'K' || *p == 'k' || !strncmp(p, "thousand", 8)) mult = 1000;
	else if (*p == 'M' || !strncmp(p, "million", 7)) mult = 1000000;
	else if (*p == 'B' || !strncmp(p, "billion", 7)) mult = 1000000000LL;
	if (mult == 1) return ip;
	return ip * mult + frac * mult / fdiv;
}

int parse_duration(const char *s) {
	if (!s || !strchr(s, ':')) return 0;
	int parts[3] = {0, 0, 0}, n = 0;
	const char *p = s;
	while (*p && n < 3) {
		while (*p && !is_digit(*p)) p++;
		if (!*p) break;
		int v = 0;
		while (is_digit(*p)) v = v * 10 + (*p++ - '0');
		parts[n++] = v;
	}
	int secs = 0;
	for (int i = 0; i < n; i++) secs = secs * 60 + parts[i];
	return secs;
}

long long parse_ago(const char *s) {
	if (!s) return 0;
	const char *p = s;
	while (*p && !is_digit(*p)) p++;
	if (!*p) return 0;
	long long n = 0;
	while (is_digit(*p)) n = n * 10 + (*p++ - '0');
	while (*p == ' ') p++;
	long long unit;
	if (!strncmp(p, "sec", 3) || (*p == 's' && p[1] != 'e')) unit = 1;
	else if (!strncmp(p, "min", 3)) unit = 60;
	else if (*p == 'h') unit = 3600;
	else if (*p == 'd') unit = 86400;
	else if (*p == 'w') unit = 7 * 86400;
	else if (!strncmp(p, "mo", 2)) unit = 30 * 86400;
	else if (*p == 'y') unit = 365 * 86400;
	else return 0;
	return ytc_now() - n * unit;
}

static long long days_from_civil(int y, int m, int d) {
	y -= m <= 2;
	long long era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (long long)doe - 719468;
}

long long parse_date_text(const char *s) {
	static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	if (!s) return 0;
	for (const char *p = s; *p; p++) {
		for (int m = 0; m < 12; m++) {
			if (!strncmp(p, mon[m], 3)) {
				const char *q = p + 3;
				while (*q && !is_digit(*q)) q++;
				int d = 0, y = 0;
				while (is_digit(*q)) d = d * 10 + (*q++ - '0');
				while (*q && !is_digit(*q)) q++;
				while (is_digit(*q)) y = y * 10 + (*q++ - '0');
				if (d && y > 1990) return days_from_civil(y, m + 1, d) * 86400;
			}
		}
	}
	return parse_ago(s);
}

/* parses ISO "2009-10-24T23:57:33-07:00" or "2009-10-24" */
static long long parse_iso(const char *s) {
	if (!s || strlen(s) < 10) return 0;
	int y = (int)ytc_atoll(s), m = (int)ytc_atoll(s + 5), d = (int)ytc_atoll(s + 8);
	long long t = days_from_civil(y, m, d) * 86400;
	if (strlen(s) >= 19 && s[10] == 'T') t += ytc_atoll(s + 11) * 3600 + ytc_atoll(s + 14) * 60 + ytc_atoll(s + 17);
	return t;
}

/* ------------------------------------------------------------------ InnerTube */
static char g_visitor[160];
int it_has_visitor(void) { return g_visitor[0] != 0; }
cJSON *it_search(const char *q, const char *params, const char *gl);
/* the player endpoints answer {} without visitorData; any response hands one out */
void it_ensure_visitor(void) { if (!g_visitor[0]) cJSON_Delete(it_search("music", 0, 0)); }

void json_escape(buf *b, const char *s) {
	buf_putc(b, '"');
	for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
		if (*p == '"' || *p == '\\') { buf_putc(b, '\\'); buf_putc(b, (char)*p); }
		else if (*p < 0x20) buf_putc(b, ' ');
		else buf_putc(b, (char)*p);
	}
	buf_putc(b, '"');
}

static const char WEB_UA[] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
static const char TV_UA[] = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version";
static const char VOS_UA[] = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
const char *it_vos_ua(void) { return VOS_UA; }
static const char VR_UA[] = "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
const char *it_vr_ua(void) { return VR_UA; }

static cJSON *it_call_ex(int client, const char *endpoint, const char *body_inner, const char *token, int *http_status,
                         const char *fieldmask) {
	buf url, body, authv;
	buf_init(&url); buf_init(&body); buf_init(&authv);
	buf_puts(&url, "https://www.youtube.com/youtubei/v1/");
	buf_puts(&url, endpoint);
	buf_puts(&url, "?prettyPrint=false");
	const char *ua, *cname, *cver;
	buf_puts(&body, "{\"context\":{\"client\":{");
	if (client == CLIENT_TV) {
		ua = TV_UA; cname = "7"; cver = "7.20251120.10.00";
		buf_puts(&body, "\"clientName\":\"TVHTML5\",\"clientVersion\":\"7.20251120.10.00\"");
	} else if (client == CLIENT_VISIONOS) {
		ua = VOS_UA; cname = "101"; cver = "1.02";
		buf_puts(&body, "\"clientName\":\"VISIONOS\",\"clientVersion\":\"1.02\",\"deviceMake\":\"Apple\","
		                "\"deviceModel\":\"RealityDevice17,1\",\"osName\":\"visionOS\",\"osVersion\":\"26.5.23O471\"");
	} else if (client == CLIENT_ANDROID_VR) {
		ua = VR_UA; cname = "28"; cver = "1.65.10";
		buf_puts(&body, "\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.65.10\",\"deviceMake\":\"Oculus\","
		                "\"deviceModel\":\"Quest 3\",\"androidSdkVersion\":32,\"osName\":\"Android\",\"osVersion\":\"12L\"");
	} else {
		ua = WEB_UA; cname = "1"; cver = "2.20251120.01.00";
		buf_puts(&body, "\"clientName\":\"WEB\",\"clientVersion\":\"2.20251120.01.00\"");
	}
	buf_puts(&body, ",\"hl\":\"en\",\"gl\":\"");
	{
		extern char g_app_region[3];
		char gl[3] = "US";
		ytc_lock();
		if (ytc_cfg.region[0]) memcpy(gl, ytc_cfg.region, 3);
		else if (g_app_region[0]) memcpy(gl, g_app_region, 3);
		ytc_unlock();
		buf_puts(&body, gl);
	}
	buf_puts(&body, "\"");
	ytc_lock();
	if (g_visitor[0]) { buf_puts(&body, ",\"visitorData\":"); json_escape(&body, g_visitor); }
	ytc_unlock();
	buf_puts(&body, "}}");
	if (body_inner && *body_inner) { buf_putc(&body, ','); buf_puts(&body, body_inner); }
	buf_putc(&body, '}');

	ytc_header h[8];
	int nh = 0;
	char visitor[160];
	ytc_lock(); memcpy(visitor, g_visitor, sizeof(visitor)); ytc_unlock();
	h[nh].name = "Content-Type"; h[nh++].value = "application/json";
	h[nh].name = "User-Agent"; h[nh++].value = ua;
	h[nh].name = "X-Youtube-Client-Name"; h[nh++].value = cname;
	h[nh].name = "X-Youtube-Client-Version"; h[nh++].value = cver;
	h[nh].name = "Origin"; h[nh++].value = "https://www.youtube.com";
	if (visitor[0]) { h[nh].name = "X-Goog-Visitor-Id"; h[nh++].value = visitor; }
	if (fieldmask) { h[nh].name = "X-Goog-FieldMask"; h[nh++].value = fieldmask; }
	if (token) { buf_puts(&authv, "Bearer "); buf_puts(&authv, token); h[nh].name = "Authorization"; h[nh++].value = authv.p; }

	int status = 0, len = 0;
	char *out = 0;
	cJSON *root = 0;
	int r = ytc_http("POST", url.p, h, nh, body.p, body.len, &status, &out, &len);
	if (http_status) *http_status = r < 0 ? -1 : status;
	if (r >= 0 && out) {
		if (status == 200) {
			root = cJSON_ParseWithLength(out, len);
			if (root && !g_visitor[0]) {
				const char *vd = jstr(J(root, "responseContext"), "visitorData");
				if (vd && strlen(vd) < sizeof(g_visitor)) { ytc_lock(); strcpy(g_visitor, vd); ytc_unlock(); }
			}
		} else {
			buf m; buf_init(&m);
			buf_puts(&m, "innertube "); buf_puts(&m, endpoint); buf_puts(&m, " HTTP "); buf_putll(&m, status);
			/* YouTube's own reason ("error":{"message":...}), to see what it disliked */
			cJSON *e = out ? cJSON_ParseWithLength(out, len) : 0;
			const char *msg = jstr(J(e, "error"), "message");
			if (msg) { buf_puts(&m, ": "); buf_put(&m, msg, (int)strlen(msg) < 160 ? (int)strlen(msg) : 160); }
			cJSON_Delete(e);
			ytc_log(m.p); buf_free(&m);
		}
	}
	ytc_free(out);
	buf_free(&url); buf_free(&body); buf_free(&authv);
	return root;
}

cJSON *it_call(int client, const char *endpoint, const char *body_inner, const char *token, int *http_status) {
	return it_call_ex(client, endpoint, body_inner, token, http_status, 0);
}

static cJSON *it_simple(int client, const char *endpoint, const char *k1, const char *v1, const char *k2, const char *v2) {
	buf b; buf_init(&b);
	if (k1 && v1) { json_escape(&b, k1); buf_putc(&b, ':'); json_escape(&b, v1); }
	if (k2 && v2) { if (b.len) buf_putc(&b, ','); json_escape(&b, k2); buf_putc(&b, ':'); json_escape(&b, v2); }
	cJSON *r = it_call(client, endpoint, b.p, 0, 0);
	buf_free(&b);
	return r;
}

cJSON *it_search(const char *q, const char *params, const char *gl) { (void)gl; return it_simple(CLIENT_WEB, "search", "query", q, "params", params); }
cJSON *it_browse(const char *id, const char *params, const char *gl) { (void)gl; return it_simple(CLIENT_WEB, "browse", "browseId", id, "params", params); }
cJSON *it_continue(const char *endpoint, const char *token) { return it_simple(CLIENT_WEB, endpoint, "continuation", token, 0, 0); }
cJSON *it_next(const char *video_id) { return it_simple(CLIENT_WEB, "next", "videoId", video_id, 0, 0); }
/* only the parts named by mask (X-Goog-FieldMask): the full response is ~400 KB */
cJSON *it_browse_mask(const char *id, const char *mask) {
	buf b;
	buf_init(&b);
	buf_puts(&b, "\"browseId\":\""); buf_puts(&b, id); buf_putc(&b, '"');
	cJSON *r = it_call_ex(CLIENT_WEB, "browse", b.p, 0, 0, mask);
	buf_free(&b);
	return r;
}

cJSON *it_next_mask(const char *video_id, const char *mask) {
	buf b;
	buf_init(&b);
	buf_puts(&b, "\"videoId\":\""); buf_puts(&b, video_id); buf_putc(&b, '"');
	cJSON *r = it_call_ex(CLIENT_WEB, "next", b.p, 0, 0, mask);
	buf_free(&b);
	return r;
}

/* ------------------------------------------------------------------ extractors */
static void set_str(char **dst, char *s) { ytc_free(*dst); *dst = s; }

static int from_video_renderer(const cJSON *r, ytc_video *v) {
	const char *id = jstr(r, "videoId");
	if (!id || strlen(id) != 11) return 0;
	strcpy(v->id, id);
	set_str(&v->title, jtext(J(r, "title")));
	if (!v->title[0]) set_str(&v->title, jtext(J(r, "headline")));
	const cJSON *owner = J(r, "ownerText");
	if (!owner) owner = J(r, "shortBylineText");
	if (!owner) owner = J(r, "longBylineText");
	set_str(&v->author, jtext(owner));
	if (!first_channel_id(owner, v->channel_id)) first_channel_id(J(r, "channelThumbnailSupportedRenderers"), v->channel_id);
	char *len = jtext(J(r, "lengthText"));
	if (!len[0]) {
		const cJSON *ov = jfind(J(r, "thumbnailOverlays"), "thumbnailOverlayTimeStatusRenderer");
		if (ov) set_str(&len, jtext(J(ov, "text")));
	}
	v->duration = parse_duration(len);
	ytc_free(len);
	char *desc = jtext(J(r, "descriptionSnippet"));
	if (!desc[0]) {
		const cJSON *sn = jfind(J(r, "detailedMetadataSnippets"), "snippetText");
		if (sn) set_str(&desc, jtext(sn));
	}
	set_str(&v->desc, desc);
	char *views = jtext(J(r, "viewCountText"));
	if (!views[0]) set_str(&views, jtext(J(r, "shortViewCountText")));
	v->views = parse_count(views);
	ytc_free(views);
	char *pub = jtext(J(r, "publishedTimeText"));
	v->published = parse_ago(pub);
	ytc_free(pub);
	return 1;
}

typedef struct { char **parts; int n; } parts_ctx;
static void collect_part(const cJSON *o, void *ctx) {
	parts_ctx *pc = (parts_ctx *)ctx;
	if (pc->n < 8) pc->parts[pc->n++] = jtext(J(o, "text"));
}

static int from_lockup(const cJSON *r, ytc_video *v) {
	const char *ct = jstr(r, "contentType");
	if (ct && strcmp(ct, "LOCKUP_CONTENT_TYPE_VIDEO")) return 0;
	const char *id = jstr(r, "contentId");
	if (!id || strlen(id) != 11) return 0;
	strcpy(v->id, id);
	const cJSON *md = J(J(r, "metadata"), "lockupMetadataViewModel");
	set_str(&v->title, jtext(J(md, "title")));
	char *parts[8];
	parts_ctx pc = {parts, 0};
	const cJSON *rows = J(J(J(md, "metadata"), "contentMetadataViewModel"), "metadataRows");
	const cJSON *row;
	cJSON_ArrayForEach(row, rows) {
		const cJSON *p;
		cJSON_ArrayForEach(p, J(row, "metadataParts")) collect_part(p, &pc);
	}
	int first_is_author = pc.n > 0 && !ci_has(parts[0], "view") && !ci_has(parts[0], "watching") && !ci_has(parts[0], "ago");
	set_str(&v->author, ytc_strdup(first_is_author ? parts[0] : ""));
	for (int i = 0; i < pc.n; i++) {
		if (!v->views && (ci_has(parts[i], "view") || ci_has(parts[i], "watching"))) v->views = parse_count(parts[i]);
		if (!v->published && ci_has(parts[i], "ago")) v->published = parse_ago(parts[i]);
	}
	for (int i = 0; i < pc.n; i++) ytc_free(parts[i]);
	first_channel_id(md, v->channel_id);
	/* duration badge: "4:04" */
	const cJSON *img = J(r, "contentImage");
	const cJSON *stack[64];
	int sp = 0;
	if (img) stack[sp++] = img;
	while (sp && !v->duration) {
		const cJSON *o = stack[--sp];
		for (const cJSON *c = o->child; c; c = c->next) {
			if (c->string && !strcmp(c->string, "thumbnailBadgeViewModel")) {
				const char *t = jstr(c, "text");
				if (t && strchr(t, ':') && is_digit(t[0])) { v->duration = parse_duration(t); break; }
			}
			if (c->child && sp < 64) stack[sp++] = c;
		}
	}
	return 1;
}

static int from_tile(const cJSON *r, ytc_video *v) {
	const char *ct = jstr(r, "contentType");
	if (!ct || strcmp(ct, "TILE_CONTENT_TYPE_VIDEO")) return 0;
	const char *id = jstr(r, "contentId");
	if (!id || strlen(id) != 11) return 0;
	strcpy(v->id, id);
	const cJSON *md = J(J(r, "metadata"), "tileMetadataRenderer");
	set_str(&v->title, jtext(J(md, "title")));
	const cJSON *ln;
	int idx = 0;
	cJSON_ArrayForEach(ln, J(md, "lines")) {
		const cJSON *it;
		cJSON_ArrayForEach(it, J(J(ln, "lineRenderer"), "items")) {
			char *t = jtext(J(J(it, "lineItemRenderer"), "text"));
			if (t[0] && strcmp(t, "•") && strcmp(t, "·")) {
				if (idx == 0) set_str(&v->author, ytc_strdup(t));
				if (ci_has(t, "view")) v->views = parse_count(t);
				if (ci_has(t, "ago")) v->published = parse_ago(t);
				idx++;
			}
			ytc_free(t);
		}
	}
	const cJSON *ov = jfind(J(J(r, "header"), "tileHeaderRenderer"), "thumbnailOverlayTimeStatusRenderer");
	if (ov) { char *t = jtext(J(ov, "text")); v->duration = parse_duration(t); ytc_free(t); }
	first_channel_id(md, v->channel_id);
	return 1;
}

typedef int (*extractor)(const cJSON *, ytc_video *);
static const struct { const char *key; extractor fn; } EXTRACTORS[] = {
	{"videoRenderer", from_video_renderer}, {"compactVideoRenderer", from_video_renderer},
	{"gridVideoRenderer", from_video_renderer}, {"playlistVideoRenderer", from_video_renderer},
	{"playlistPanelVideoRenderer", from_video_renderer}, {"videoWithContextRenderer", from_video_renderer},
	{"lockupViewModel", from_lockup}, {"tileRenderer", from_tile},
};

static void extract_rec(const cJSON *o, vlist *out) {
	for (const cJSON *c = o->child; c; c = c->next) {
		int matched = 0;
		if (c->string && cJSON_IsObject(c)) {
			for (unsigned i = 0; i < sizeof(EXTRACTORS) / sizeof(EXTRACTORS[0]); i++) {
				if (!strcmp(c->string, EXTRACTORS[i].key)) {
					ytc_video v;
					memset(&v, 0, sizeof(v));
					if (EXTRACTORS[i].fn(c, &v) && !vlist_has(out, v.id)) {
						if (!v.title) v.title = ytc_strdup("");
						if (!v.author) v.author = ytc_strdup("");
						vlist_push(out, &v);
					}
					video_free(&v);
					matched = 1;
					break;
				}
			}
			if (!matched && (!strcmp(c->string, "reelItemRenderer") || !strcmp(c->string, "shortsLockupViewModel"))) matched = 1;
		}
		if (!matched && c->child) extract_rec(c, out);
	}
}
void extract_videos(const cJSON *root, vlist *out) { if (root) extract_rec(root, out); }

/* trailing continuationItemRenderer of an item list, skipping comment reply threads */
static const char *SKIP_KEYS[] = {"commentThreadRenderer", "commentRepliesRenderer", "replies",
                                  "commentsHeaderRenderer", "engagementPanels", "frameworkUpdates", 0};
static const char *tok_of_list(const cJSON *lst) {
	if (!cJSON_IsArray(lst)) return 0;
	int n = cJSON_GetArraySize(lst);
	if (!n) return 0;
	const cJSON *last = cJSON_GetArrayItem(lst, n - 1);
	const cJSON *cir = J(last, "continuationItemRenderer");
	if (!cir) return 0;
	const char *t = jstr(J(J(cir, "continuationEndpoint"), "continuationCommand"), "token");
	if (!t) t = jstr(J(J(J(J(cir, "button"), "buttonRenderer"), "command"), "continuationCommand"), "token");
	return t;
}
static void cont_rec(const cJSON *o, const char **found) {
	for (const cJSON *c = o->child; c; c = c->next) {
		if (c->string) {
			int skip = 0;
			for (int i = 0; SKIP_KEYS[i]; i++) if (!strcmp(c->string, SKIP_KEYS[i])) skip = 1;
			if (skip) continue;
			if (!strcmp(c->string, "continuationItems") || !strcmp(c->string, "results") ||
			    !strcmp(c->string, "contents") || !strcmp(c->string, "items")) {
				const char *t = tok_of_list(c);
				if (t) *found = t;
			}
			if (!strcmp(c->string, "nextContinuationData")) {
				const char *t = jstr(c, "continuation");
				if (t) *found = t;
			}
		}
		if (c->child) cont_rec(c, found);
	}
}
char *continuation_token(const cJSON *root) {
	const char *t = 0;
	if (root) cont_rec(root, &t);
	return t ? ytc_strdup(t) : 0;
}

/* ------------------------------------------------------------------ names -> channel ids */
#define NAME_SLOTS 512
static struct { char *name; char cid[25]; } g_names[NAME_SLOTS];
static int g_names_next;

static int ci_eq(const char *a, const char *b) {
	for (; *a && *b; a++, b++) if ((*a | 32) != (*b | 32)) return 0;
	return *a == *b;
}
void remember_name(const char *name, const char *cid) {
	if (!name || !*name || !cid || strlen(cid) != 24) return;
	ytc_lock();
	for (int i = 0; i < NAME_SLOTS; i++)
		if (g_names[i].name && ci_eq(g_names[i].name, name)) { strcpy(g_names[i].cid, cid); ytc_unlock(); return; }
	int i = g_names_next++ % NAME_SLOTS;
	ytc_free(g_names[i].name);
	g_names[i].name = ytc_strdup(name);
	strcpy(g_names[i].cid, cid);
	ytc_unlock();
}

int resolve_channel(const char *user, char out[25]) {
	int n = (int)strlen(user);
	out[0] = 0;
	if (n == 24 && !strncmp(user, "UC", 2)) { strcpy(out, user); return 1; }
	if (n == 22) { strcpy(out, "UC"); strcat(out, user); return 1; } /* yt:userId = id without UC */
	ytc_lock();
	for (int i = 0; i < NAME_SLOTS; i++)
		if (g_names[i].name && ci_eq(g_names[i].name, user)) { strcpy(out, g_names[i].cid); ytc_unlock(); return 1; }
	ytc_unlock();
	if (!strchr(user, ' ')) {
		buf u; buf_init(&u);
		buf_puts(&u, "https://www.youtube.com/");
		if (user[0] != '@') buf_putc(&u, '@');
		buf_puts(&u, user);
		cJSON *r = it_simple(CLIENT_WEB, "navigation/resolve_url", "url", u.p, 0, 0);
		buf_free(&u);
		const char *cid = jstr(J(J(r, "endpoint"), "browseEndpoint"), "browseId");
		if (cid && strlen(cid) == 24 && !strncmp(cid, "UC", 2)) strcpy(out, cid);
		cJSON_Delete(r);
		if (out[0]) { remember_name(user, out); return 1; }
	}
	cJSON *r = it_search(user, "EgIQAg==", 0);
	const cJSON *ch = jfind(r, "channelRenderer");
	const char *cid = jstr(ch, "channelId");
	if (cid && strlen(cid) == 24) strcpy(out, cid);
	cJSON_Delete(r);
	if (out[0]) remember_name(user, out);
	return out[0] != 0;
}

/* ------------------------------------------------------------------ enrichment */
#define META_SLOTS 150 /* kept small: the cache stays in memory while videos play */
static ytc_video g_meta[META_SLOTS];
static long long g_meta_ts[META_SLOTS];
static int g_meta_next;

void meta_clear(void) {
	ytc_lock();
	for (int i = 0; i < META_SLOTS; i++) { video_free(&g_meta[i]); memset(&g_meta[i], 0, sizeof(g_meta[i])); g_meta_ts[i] = 0; }
	ytc_unlock();
}

static int meta_find(const char *id) {
	for (int i = 0; i < META_SLOTS; i++)
		if (g_meta[i].id[0] && !strcmp(g_meta[i].id, id) && ytc_now() - g_meta_ts[i] < 6 * 3600) return i;
	return -1;
}

static void merge_str(char **dst, const char *src) {
	if (src && *src && (!*dst || !**dst)) { ytc_free(*dst); *dst = ytc_strdup(src); }
}
static void merge_into(ytc_video *v, const ytc_video *m) {
	if (m->title && *m->title) { ytc_free(v->title); v->title = ytc_strdup(m->title); }
	merge_str(&v->author, m->author);
	if (m->desc && *m->desc) { ytc_free(v->desc); v->desc = ytc_strdup(m->desc); }
	merge_str(&v->category, m->category);
	if (!v->channel_id[0]) strcpy(v->channel_id, m->channel_id);
	if (m->duration) v->duration = m->duration;
	if (m->views) v->views = m->views;
	if (m->published) v->published = m->published;
	if (m->likes || m->dislikes) { v->likes = m->likes; v->dislikes = m->dislikes; }
	v->live = v->live || m->live;
	v->enriched = 1;
}

static void fetch_meta(void *arg) {
	ytc_video *v = (ytc_video *)arg;
	ytc_video m;
	memset(&m, 0, sizeof(m));
	strcpy(m.id, v->id);
	if (ytc_cfg.enrich) {
		buf b; buf_init(&b);
		buf_puts(&b, "\"videoId\":\""); buf_puts(&b, v->id); buf_puts(&b, "\",\"contentCheckOk\":true,\"racyCheckOk\":true");
		/* Metadata only, from the WEB client: unlike visionos it includes the microformat
		 * (upload date, category). Its streams are unusable without a PO token, but the
		 * field mask leaves them out anyway, so the response is only a few KB. */
		cJSON *p = it_call_ex(CLIENT_WEB, "player", b.p, 0, 0, "videoDetails,microformat.playerMicroformatRenderer(publishDate,uploadDate,category)");
		buf_free(&b);
		const cJSON *vd = J(p, "videoDetails");
		if (!vd) {
			char *dump = p ? cJSON_PrintUnformatted(p) : 0;
			buf lb; buf_init(&lb);
			buf_puts(&lb, "[core] no metadata for "); buf_puts(&lb, v->id); buf_puts(&lb, ": ");
			if (dump) buf_put(&lb, dump, (int)strlen(dump) < 160 ? (int)strlen(dump) : 160); else buf_puts(&lb, "no response");
			ytc_log(lb.p);
			buf_free(&lb);
			ytc_free(dump);
		}
		if (vd) {
			m.title = ytc_strdup(jstr(vd, "title"));
			m.author = ytc_strdup(jstr(vd, "author"));
			const char *cid = jstr(vd, "channelId");
			if (cid && strlen(cid) == 24) strcpy(m.channel_id, cid);
			m.duration = (int)ytc_atoll(jstr(vd, "lengthSeconds"));
			m.views = ytc_atoll(jstr(vd, "viewCount"));
			m.desc = ytc_strdup(jstr(vd, "shortDescription"));
			const cJSON *live = J(vd, "isLive");
			m.live = cJSON_IsTrue(live);
			const cJSON *mf = J(J(p, "microformat"), "playerMicroformatRenderer");
			if (mf) {
				m.published = parse_iso(jstr(mf, "publishDate"));
				if (!m.published) m.published = parse_iso(jstr(mf, "uploadDate"));
				m.category = ytc_strdup(jstr(mf, "category"));
			}
		}
		cJSON_Delete(p);
	}
	/* plain HTTP: the API answers without redirecting, and the Vita's TLS stack
	 * can't talk to it. After repeated failures, skip it for 10 minutes. */
	static int ryd_fails;
	static long long ryd_off_until;
	if (ytc_cfg.ryd && ytc_now() >= ryd_off_until) {
		buf u; buf_init(&u);
		buf_puts(&u, "http://returnyoutubedislikeapi.com/votes?videoId="); buf_puts(&u, v->id);
		int st = 0, len = 0;
		char *out = 0;
		ytc_header h[] = {{"User-Agent", WEB_UA}, {"Accept", "application/json"}};
		int ok = ytc_http("GET", u.p, h, 2, 0, 0, &st, &out, &len) >= 0 && st == 200 && out;
		ytc_lock();
		if (ok) ryd_fails = 0;
		else if (++ryd_fails >= 3) { ryd_off_until = ytc_now() + 600; ryd_fails = 0; ytc_log("[core] dislike API unreachable, pausing it for 10 minutes"); }
		ytc_unlock();
		if (ok) {
			cJSON *r = cJSON_ParseWithLength(out, len);
			m.likes = (long long)cJSON_GetNumberValue(J(r, "likes"));
			m.dislikes = (long long)cJSON_GetNumberValue(J(r, "dislikes"));
			if (!m.views) m.views = (long long)cJSON_GetNumberValue(J(r, "viewCount"));
			cJSON_Delete(r);
		}
		ytc_free(out);
		buf_free(&u);
	}
	merge_into(v, &m);
	if (!m.title || !*m.title) { video_free(&m); return; } /* lookup failed: don't cache it, try again next time */
	ytc_lock();
	int slot = meta_find(v->id);
	if (slot < 0) slot = g_meta_next++ % META_SLOTS;
	video_free(&g_meta[slot]);
	video_copy(&g_meta[slot], v);
	g_meta_ts[slot] = ytc_now();
	ytc_unlock();
	video_free(&m);
}

void enrich(vlist *l) {
	void *todo[64];
	int n = 0;
	for (int i = 0; i < l->n && n < 64; i++) {
		ytc_video *v = &l->v[i];
		ytc_lock();
		int slot = meta_find(v->id);
		if (slot >= 0) { merge_into(v, &g_meta[slot]); ytc_unlock(); continue; }
		ytc_unlock();
		todo[n++] = v;
	}
	if (n) {
		it_ensure_visitor();
		ytc_parallel(fetch_meta, todo, n, ytc_cfg.workers > 0 ? ytc_cfg.workers : 4);
	}
	for (int i = 0; i < l->n; i++) remember_name(l->v[i].author, l->v[i].channel_id);
}

void meta_get(const char *id, ytc_video *out) {
	vlist l;
	vlist_init(&l);
	ytc_video v;
	memset(&v, 0, sizeof(v));
	strncpy(v.id, id, 11);
	v.title = ytc_strdup(""); v.author = ytc_strdup("");
	vlist_push(&l, &v);
	video_free(&v);
	enrich(&l);
	video_copy(out, &l.v[0]);
	vlist_free(&l);
}
