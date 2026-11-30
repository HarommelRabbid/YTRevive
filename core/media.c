/* On-the-fly remux of YouTube's DASH streams into one progressive MP4.
 *
 * The app's player wants a plain MP4 (ftyp, moov before mdat, no fragments),
 * like the old itag 18/22 files. YouTube now only serves separate fragmented
 * video and audio streams, so for /vp/ID/itag the core:
 *   1. asks the visionos player for the stream URLs (no PO token needed),
 *   2. reads each stream's init segment + segment index (sidx),
 *   3. reads the moof header of every fragment (in parallel), which gives the
 *      sample sizes, durations, composition offsets and keyframes,
 *   4. writes a normal moov for both tracks, with one chunk per fragment,
 *      interleaved by time,
 * and then serves ftyp + moov + mdat, mapping every byte the player reads
 * after the header to a byte range of one of the two upstream streams.
 */
#include <string.h>
#include "yt.h"
#ifdef YTC_HOST_TEST
#include <stdio.h>
#include <stdlib.h>
#endif

#define MOOF_PROBE 4096
#define WINDOW (256 * 1024)
#define MAX_FRAGS 6000

typedef struct { unsigned size; int cts; unsigned dur; } msample; /* top bit of size = keyframe */
#define SYNC 0x80000000u

typedef struct {
	long long off;               /* upstream offset of the fragment (moof) */
	unsigned size;               /* moof + mdat, from sidx */
	long long data_off;          /* upstream offset of the first sample */
	unsigned data_len;
	msample *s;
	int ns, ok;
} mfrag;

typedef struct {
	char *url;
	const char *ua; /* User-Agent the stream URL expects (the client that gave it) */
	int itag, video;
	unsigned timescale, width, height, track_id;
	char *stsd;
	int stsd_len;
	unsigned trex_dur, trex_size, trex_flags;
	mfrag *f;
	int nf;
	long long nsamples;
	unsigned long long duration; /* in timescale */
	/* read cache: one window of upstream bytes */
	void *mu;
	long long win_off;
	char *win;
	int win_len;
} mtrack;

typedef struct { long long out, src; unsigned len, ns; unsigned char t; } mchunk; /* ns = samples */
#define CHUNK_MS 1000 /* interleave granularity, like ffmpeg's muxes (which the app plays fine) */

struct ytc_media {
	char key[20];
	int refs, evicted;
	mtrack t[2]; /* 0 = video, 1 = audio */
	mchunk *c;
	int nc;
	char *head;              /* NULL once it's in the scratch file */
	int head_len;
	long long total;
	long long built;
};

/* ------------------------------------------------------------------ big-endian helpers */
static unsigned be32(const unsigned char *p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static unsigned long long be64(const unsigned char *p) { return (unsigned long long)be32(p) << 32 | be32(p + 4); }
static unsigned be16(const unsigned char *p) { return p[0] << 8 | p[1]; }

/* The moov is written in two kinds of passes: "count" passes compute every box size
 * and table length without keeping the bytes, then one "stream" pass writes the bytes
 * straight to the scratch file in 64 KB pieces, with the sizes already known. A long
 * video's moov is megabytes, and the Vita has no memory to spare for it while a video
 * plays. Placeholders (box sizes, entry counts) are numbered in write order, which is
 * the same in every pass. */
#define WSLOTS 256
static struct {
	int stream;                  /* 0 = count, 1 = write to head.bin */
	long long base;              /* bytes before b->len */
	int slot_n, err;
	unsigned val[WSLOTS];
	long long start[WSLOTS];
} W;
static long long wpos(buf *b) { return W.base + b->len; }
static void wflush(buf *b, int force) {
	if (b->cap < 0) { W.err = 1; return; }
	if (b->len < 64 * 1024 && !force) return;
	if (W.stream && b->len > 0 && ytc_file_append("head.bin", b->p, b->len) < 0) W.err = 1;
	W.base += b->len;
	b->len = 0;
}
static void put32(buf *b, unsigned v) { char c[4] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v}; buf_put(b, c, 4); wflush(b, 0); }
static void put16(buf *b, unsigned v) { char c[2] = {(char)(v >> 8), (char)v}; buf_put(b, c, 2); }
static void put64(buf *b, unsigned long long v) { put32(b, (unsigned)(v >> 32)); put32(b, (unsigned)v); }
static void putz(buf *b, int n) { while (n--) buf_putc(b, 0); }
static int hold32(buf *b) {
	int k = W.slot_n++;
	if (k >= WSLOTS) { W.err = 1; put32(b, 0); return 0; }
	W.start[k] = wpos(b);
	put32(b, W.stream ? W.val[k] : 0);
	return k;
}
static void fill32(buf *b, int k, unsigned v) { (void)b; if (!W.stream && k < WSLOTS) W.val[k] = v; }
static int box_begin(buf *b, const char *type) { int k = hold32(b); buf_put(b, type, 4); return k; }
static int fbox_begin(buf *b, const char *type, int version, unsigned flags) {
	int at = box_begin(b, type);
	put32(b, (unsigned)version << 24 | flags);
	return at;
}
static void box_end(buf *b, int k) { if (k < WSLOTS) fill32(b, k, (unsigned)(wpos(b) - W.start[k])); }

/* iterate child boxes of [p, end): returns pointer to box or 0; *type, *size, *hdr */
static const unsigned char *box_find(const unsigned char *p, const unsigned char *end, const char *type, unsigned long long *size, int *hdr) {
	while (end - p >= 8) {
		unsigned long long sz = be32(p);
		int h = 8;
		if (sz == 1 && end - p >= 16) { sz = be64(p + 8); h = 16; }
		else if (sz == 0) sz = (unsigned long long)(end - p);
		if (sz < (unsigned)h || sz > (unsigned long long)(end - p)) return 0;
		if (!memcmp(p + 4, type, 4)) { *size = sz; *hdr = h; return p; }
		p += sz;
	}
	return 0;
}
#define FIND(parent, pend, type, out, outend) \
	do { unsigned long long _sz; int _h; const unsigned char *_b = box_find(parent, pend, type, &_sz, &_h); \
	     if (_b) { out = _b + _h; outend = _b + _sz; } else { out = outend = 0; } } while (0)

static void mlog(const char *fmt_a, const char *a, long long n) {
	buf b; buf_init(&b);
	buf_puts(&b, "[media] "); buf_puts(&b, fmt_a); if (a) { buf_putc(&b, ' '); buf_puts(&b, a); }
	if (n != -1) { buf_putc(&b, ' '); buf_putll(&b, n); }
	ytc_log(b.p);
	buf_free(&b);
}

/* ------------------------------------------------------------------ upstream */
/* set when googlevideo keeps refusing (401/403/429) during a build: the remaining
 * fragment probes stop at once instead of each retrying (a failing build took 139 s) */
static volatile int g_refused;

static int fetch_range(mtrack *t, long long off, long long len, char **out, int *out_len) {
	if (g_refused) return -403;
	buf rng; buf_init(&rng);
	buf_puts(&rng, "bytes="); buf_putll(&rng, off); buf_putc(&rng, '-'); buf_putll(&rng, off + len - 1);
	ytc_header h[2] = {{"User-Agent", t->ua ? t->ua : it_vos_ua()}, {"Range", rng.p}};
	int st = 0, r = -1, refusals = 0;
	for (int attempt = 0; attempt < 4; attempt++) {
		r = ytc_http("GET", t->url, h, 2, 0, 0, &st, out, out_len);
		if (r >= 0 && (st == 206 || st == 200)) break;
		if (r >= 0) {
			ytc_free(*out); *out = 0;
			if (st == 404) break;
			if (st == 401 || st == 403 || st == 429) {
				/* googlevideo refuses bursts now and then: back off and ask again */
				if (++refusals >= 3) { g_refused = 1; break; }
				ytc_sleep_ms(1500 * refusals);
			}
		}
		r = -1;
	}
	buf_free(&rng);
	if (r >= 0 && st != 206 && st != 200) r = -st;
	if (r < 0) {
		static int logged;
		if (logged++ < 6) mlog("googlevideo request failed: HTTP status or error", 0, r < 0 && st ? st : r);
	}
	return r;
}

/* ------------------------------------------------------------------ init segment + sidx */
static int parse_init(mtrack *t, const unsigned char *d, int n, long long index_end) {
	const unsigned char *end = d + n, *moov, *moov_e, *trak, *trak_e, *x, *xe;
	FIND(d, end, "moov", moov, moov_e);
	if (!moov) return -1;
	FIND(moov, moov_e, "trak", trak, trak_e);
	if (!trak) return -2;
	FIND(trak, trak_e, "tkhd", x, xe);
	if (x) {
		int v = x[0];
		t->track_id = be32(x + 4 + (v ? 16 : 8));
		t->width = be32(xe - 8);
		t->height = be32(xe - 4);
	}
	const unsigned char *mdia, *mdia_e, *minf, *minf_e, *stbl, *stbl_e;
	FIND(trak, trak_e, "mdia", mdia, mdia_e);
	if (!mdia) return -3;
	FIND(mdia, mdia_e, "mdhd", x, xe);
	if (!x) return -4;
	t->timescale = be32(x + 4 + (x[0] ? 16 : 8));
	FIND(mdia, mdia_e, "minf", minf, minf_e);
	if (!minf) return -5;
	FIND(minf, minf_e, "stbl", stbl, stbl_e);
	if (!stbl) return -6;
	unsigned long long sz;
	int h;
	const unsigned char *stsd = box_find(stbl, stbl_e, "stsd", &sz, &h);
	if (!stsd) return -7;
	t->stsd = ytc_malloc(sz);
	if (!t->stsd) return -8;
	memcpy(t->stsd, stsd, sz);
	t->stsd_len = (int)sz;
	const unsigned char *mvex, *mvex_e;
	FIND(moov, moov_e, "mvex", mvex, mvex_e);
	if (mvex) {
		FIND(mvex, mvex_e, "trex", x, xe);
		if (x && xe - x >= 24) { t->trex_dur = be32(x + 12); t->trex_size = be32(x + 16); t->trex_flags = be32(x + 20); }
	}
	/* sidx */
	const unsigned char *sidx = box_find(moov_e, end, "sidx", &sz, &h);
	if (!sidx) return -9;
	x = sidx + h;
	int v = x[0];
	const unsigned char *q = x + 4 + 8; /* version/flags, reference_ID, timescale */
	unsigned long long first_off;
	if (v) { q += 8; first_off = be64(q); q += 8; } else { q += 4; first_off = be32(q); q += 4; }
	unsigned count = be16(q + 2);
	q += 4;
	if (count == 0 || count > MAX_FRAGS) return -10;
	t->f = ytc_malloc(count * sizeof(mfrag));
	if (!t->f) return -11;
	memset(t->f, 0, count * sizeof(mfrag));
	long long off = (long long)((sidx - d) + sz + first_off);
	(void)index_end;
	for (unsigned i = 0; i < count; i++, q += 12) {
		if (q + 12 > end) return -12;
		unsigned ref = be32(q);
		if (ref & 0x80000000u) return -13; /* hierarchical sidx: not used by YouTube */
		t->f[i].off = off;
		t->f[i].size = ref & 0x7FFFFFFF;
		off += t->f[i].size;
	}
	t->nf = (int)count;
	return 0;
}

/* ------------------------------------------------------------------ moof */
static int parse_moof(mtrack *t, mfrag *f, const unsigned char *d, int n) {
	const unsigned char *end = d + n, *moof, *moof_e, *traf, *traf_e, *x, *xe;
	FIND(d, end, "moof", moof, moof_e);
	if (!moof) return -1;
	FIND(moof, moof_e, "traf", traf, traf_e);
	if (!traf) return -2;
	FIND(traf, traf_e, "tfhd", x, xe);
	if (!x) return -3;
	unsigned tf = be32(x) & 0xFFFFFF;
	const unsigned char *q = x + 8;
	long long base = f->off; /* default-base-is-moof, or first traf of the fragment: both the moof start */
	unsigned def_dur = t->trex_dur, def_size = t->trex_size, def_flags = t->trex_flags;
	if (tf & 0x01) { base = (long long)be64(q); q += 8; }
	if (tf & 0x02) q += 4;
	if (tf & 0x08) { def_dur = be32(q); q += 4; }
	if (tf & 0x10) { def_size = be32(q); q += 4; }
	if (tf & 0x20) { def_flags = be32(q); q += 4; }
	FIND(traf, traf_e, "trun", x, xe);
	if (!x) return -4;
	int v = x[0];
	unsigned rf = be32(x) & 0xFFFFFF, count = be32(x + 4);
	q = x + 8;
	int data_off = 0;
	unsigned first_flags = 0;
	if (rf & 0x01) { data_off = (int)be32(q); q += 4; }
	if (rf & 0x04) { first_flags = be32(q); q += 4; }
	int per = ((rf & 0x100) ? 4 : 0) + ((rf & 0x200) ? 4 : 0) + ((rf & 0x400) ? 4 : 0) + ((rf & 0x800) ? 4 : 0);
	if (count > 100000 || q + (size_t)count * per > xe) return -5;
	f->s = ytc_malloc((count ? count : 1) * sizeof(msample));
	if (!f->s) return -6;
	unsigned long long total = 0;
	for (unsigned i = 0; i < count; i++) {
		msample *s = &f->s[i];
		s->dur = (rf & 0x100) ? be32(q) : def_dur; if (rf & 0x100) q += 4;
		unsigned size = (rf & 0x200) ? be32(q) : def_size; if (rf & 0x200) q += 4;
		unsigned flags = (rf & 0x400) ? be32(q) : (i == 0 && (rf & 0x04)) ? first_flags : def_flags; if (rf & 0x400) q += 4;
		s->cts = (rf & 0x800) ? (v ? (int)be32(q) : (int)be32(q)) : 0; if (rf & 0x800) q += 4;
		s->size = (size & 0x7FFFFFFF) | ((flags & 0x10000) ? 0 : SYNC);
		total += size;
	}
	f->ns = (int)count;
	f->data_off = base + data_off;
	f->data_len = (unsigned)total;
	if (!(rf & 0x01)) f->data_off = f->off + (moof_e - (moof - 8)); /* data right after moof (assumes no other boxes) */
	return 0;
}

typedef struct { mtrack *t; mfrag *f; int err; } moof_job;

static void fetch_moof(void *arg) {
	moof_job *j = (moof_job *)arg;
	char *d = 0;
	int n = 0;
	int want = j->f->size < MOOF_PROBE ? (int)j->f->size : MOOF_PROBE;
	for (int attempt = 0; attempt < 2 && n < 8; attempt++) { ytc_free(d); d = 0; n = 0; if (fetch_range(j->t, j->f->off, want, &d, &n) < 0) n = 0; }
	if (n < 8) { ytc_free(d); j->err = 1; return; }
	/* the moof may come after other boxes (styp, emsg, prft...): find it, and fetch
	 * again if it doesn't fit in the probe */
	unsigned long long need = 0;
	for (unsigned long long o = 0; o + 8 <= (unsigned long long)n;) {
		unsigned long long sz = be32((unsigned char *)d + o);
		int h = 8;
		if (sz == 1 && o + 16 <= (unsigned long long)n) { sz = be64((unsigned char *)d + o + 8); h = 16; }
		if (sz < (unsigned long long)h) break;
		if (!memcmp(d + o + 4, "moof", 4)) { need = o + sz; break; }
		o += sz;
		if (o >= (unsigned long long)n) need = o + 4096; /* moof starts after the probe */
	}
	if (need > (unsigned long long)n && need < 8u * 1024 * 1024 && need <= j->f->size) {
		ytc_free(d);
		d = 0;
		if (fetch_range(j->t, j->f->off, (long long)need, &d, &n) < 0) { ytc_free(d); j->err = 2; return; }
	}
	int pr = parse_moof(j->t, j->f, (unsigned char *)d, n);
	j->f->ok = pr == 0;
	if (pr) j->err = 10 - pr; /* 11..16: parse_moof's -1..-6 */
	ytc_free(d);
}

/* ------------------------------------------------------------------ format selection */
static int pick(const cJSON *af, int video, int hd, mtrack *t, int skip) {
	static const int VIDEO_HD[] = {136, 135, 134, 133}, VIDEO_SD[] = {134, 133, 135, 136}, AUDIO[] = {140, 139};
	const int *pref = video ? (hd ? VIDEO_HD : VIDEO_SD) : AUDIO;
	int np = video ? 4 : 2;
	for (int i = 0; i < np; i++)
		for (const cJSON *f = af ? af->child : 0; f; f = f->next) {
			if ((int)cJSON_GetNumberValue(J(f, "itag")) != pref[i] || !jstr(f, "url") || !J(f, "indexRange")) continue;
			if (pref[i] == skip) continue;
			const char *mt = jstr(f, "mimeType");
			if (!mt || !strstr(mt, video ? "avc1" : "mp4a")) continue;
			/* The app sets its decoder up for at most 1280x720: a vertical "720p" (720x1280)
			 * or even "480p" (480x854) is too tall and the player gives up. */
			if (video) {
				int w = (int)cJSON_GetNumberValue(J(f, "width")), h = (int)cJSON_GetNumberValue(J(f, "height"));
				if (w > 1280 || h > 720) continue;
			}
			/* drm/dubbed variants share itags; prefer the original audio track */
			const cJSON *at = J(f, "audioTrack");
			if (at && cJSON_IsFalse(J(at, "audioIsDefault"))) continue;
			t->itag = pref[i];
			t->video = video;
			t->url = ytc_strdup(jstr(f, "url"));
			return (int)ytc_atoll(jstr(J(f, "indexRange"), "end"));
		}
	return -1;
}

/* ------------------------------------------------------------------ moov */
static void write_stbl(buf *b, mtrack *t, const mchunk *c, int nc, int ti, int co64) {
	int stbl = box_begin(b, "stbl");
	buf_put(b, t->stsd, t->stsd_len);
	/* stts */
	int at = fbox_begin(b, "stts", 0, 0), cnt_at = hold32(b);
	unsigned entries = 0, run = 0, last = 0;
	for (int i = 0; i < t->nf; i++)
		for (int k = 0; k < t->f[i].ns; k++) {
			unsigned d = t->f[i].s[k].dur;
			if (run && d == last) { run++; continue; }
			if (run) { put32(b, run); put32(b, last); entries++; }
			run = 1; last = d;
		}
	if (run) { put32(b, run); put32(b, last); entries++; }
	fill32(b, cnt_at, entries);
	box_end(b, at);
	/* ctts (shifted so all offsets are >= 0) */
	int min_cts = 0, any_cts = 0;
	for (int i = 0; i < t->nf; i++)
		for (int k = 0; k < t->f[i].ns; k++) { int o = t->f[i].s[k].cts; if (o) any_cts = 1; if (o < min_cts) min_cts = o; }
	if (any_cts) {
		at = fbox_begin(b, "ctts", 0, 0); cnt_at = hold32(b);
		entries = 0; run = 0; int lastc = 0;
		for (int i = 0; i < t->nf; i++)
			for (int k = 0; k < t->f[i].ns; k++) {
				int o = t->f[i].s[k].cts - min_cts;
				if (run && o == lastc) { run++; continue; }
				if (run) { put32(b, run); put32(b, (unsigned)lastc); entries++; }
				run = 1; lastc = o;
			}
		if (run) { put32(b, run); put32(b, (unsigned)lastc); entries++; }
		fill32(b, cnt_at, entries);
		box_end(b, at);
	}
	/* stss (video only; omitted when every sample is a keyframe) */
	if (t->video) {
		long long nsync = 0;
		for (int i = 0; i < t->nf; i++) for (int k = 0; k < t->f[i].ns; k++) if (t->f[i].s[k].size & SYNC) nsync++;
		if (nsync != t->nsamples) {
			at = fbox_begin(b, "stss", 0, 0); put32(b, (unsigned)nsync);
			unsigned idx = 1;
			for (int i = 0; i < t->nf; i++) for (int k = 0; k < t->f[i].ns; k++, idx++) if (t->f[i].s[k].size & SYNC) put32(b, idx);
			box_end(b, at);
		}
	}
	/* stsc */
	at = fbox_begin(b, "stsc", 0, 0); cnt_at = hold32(b);
	entries = 0;
	unsigned chunk_no = 0, prev = 0;
	for (int i = 0; i < nc; i++) {
		if (c[i].t != ti) continue;
		chunk_no++;
		if (c[i].ns != prev) { put32(b, chunk_no); put32(b, c[i].ns); put32(b, 1); entries++; prev = c[i].ns; }
	}
	fill32(b, cnt_at, entries);
	box_end(b, at);
	/* stsz */
	at = fbox_begin(b, "stsz", 0, 0); put32(b, 0); put32(b, (unsigned)t->nsamples);
	for (int i = 0; i < t->nf; i++) for (int k = 0; k < t->f[i].ns; k++) put32(b, t->f[i].s[k].size & ~SYNC);
	box_end(b, at);
	/* stco / co64: absolute offsets in the output, filled from the chunk list */
	at = fbox_begin(b, co64 ? "co64" : "stco", 0, 0); cnt_at = hold32(b);
	entries = 0;
	for (int i = 0; i < nc; i++) {
		if (c[i].t != ti) continue;
		if (co64) put64(b, (unsigned long long)c[i].out); else put32(b, (unsigned)c[i].out);
		entries++;
	}
	fill32(b, cnt_at, entries);
	box_end(b, at);
	box_end(b, stbl);
}

static const unsigned MATRIX[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};

static void write_trak(buf *b, mtrack *t, int ti, const mchunk *c, int nc, int co64) {
	unsigned long long dur_ms = t->duration * 1000 / (t->timescale ? t->timescale : 1);
	int trak = box_begin(b, "trak");
	int at = fbox_begin(b, "tkhd", 0, 3);
	put32(b, 0); put32(b, 0); put32(b, (unsigned)(ti + 1)); put32(b, 0); put32(b, (unsigned)dur_ms);
	putz(b, 8); put16(b, 0); put16(b, 0); put16(b, t->video ? 0 : 0x0100); put16(b, 0);
	for (int i = 0; i < 9; i++) put32(b, MATRIX[i]);
	put32(b, t->video ? t->width : 0); put32(b, t->video ? t->height : 0);
	box_end(b, at);
	int mdia = box_begin(b, "mdia");
	at = fbox_begin(b, "mdhd", 0, 0);
	put32(b, 0); put32(b, 0); put32(b, t->timescale); put32(b, (unsigned)t->duration); put16(b, 0x55C4); put16(b, 0);
	box_end(b, at);
	at = fbox_begin(b, "hdlr", 0, 0);
	put32(b, 0); buf_put(b, t->video ? "vide" : "soun", 4); putz(b, 12);
	buf_puts(b, t->video ? "VideoHandler" : "SoundHandler"); buf_putc(b, 0);
	box_end(b, at);
	int minf = box_begin(b, "minf");
	if (t->video) { at = fbox_begin(b, "vmhd", 0, 1); putz(b, 8); box_end(b, at); }
	else { at = fbox_begin(b, "smhd", 0, 0); putz(b, 4); box_end(b, at); }
	int dinf = box_begin(b, "dinf");
	at = fbox_begin(b, "dref", 0, 0); put32(b, 1);
	int u = fbox_begin(b, "url ", 0, 1); box_end(b, u);
	box_end(b, at);
	box_end(b, dinf);
	write_stbl(b, t, c, nc, ti, co64);
	box_end(b, minf);
	box_end(b, mdia);
	box_end(b, trak);
}

/* one pass over ftyp + moov + mdat header; returns the moov size */
static long long head_pass(ytc_media *m, buf *b, long long moov_len, int large, unsigned long long mdat_payload) {
	W.base = 0;
	W.slot_n = 0;
	b->len = 0;
	int at = box_begin(b, "ftyp");
	buf_put(b, "mp42", 4); put32(b, 0); buf_put(b, "isommp42avc1", 12);
	box_end(b, at);
	long long data = wpos(b) + moov_len + (large ? 16 : 8);
	int co64 = data + (long long)mdat_payload > 0xFFFFFFFFll;
	for (int i = 0; i < m->nc; i++) { m->c[i].out = data; data += m->c[i].len; }
	int moov = box_begin(b, "moov");
	long long moov_at = W.start[moov];
	unsigned long long dur_ms = 0;
	for (int ti = 0; ti < 2; ti++) {
		unsigned long long d = m->t[ti].duration * 1000 / (m->t[ti].timescale ? m->t[ti].timescale : 1);
		if (d > dur_ms) dur_ms = d;
	}
	at = fbox_begin(b, "mvhd", 0, 0);
	put32(b, 0); put32(b, 0); put32(b, 1000); put32(b, (unsigned)dur_ms); put32(b, 0x10000); put16(b, 0x0100); putz(b, 10);
	for (int i = 0; i < 9; i++) put32(b, MATRIX[i]);
	putz(b, 24); put32(b, 3);
	box_end(b, at);
	for (int ti = 0; ti < 2; ti++) write_trak(b, &m->t[ti], ti, m->c, m->nc, co64);
	box_end(b, moov);
	long long moov_size = wpos(b) - moov_at;
	if (large) { put32(b, 1); buf_put(b, "mdat", 4); put64(b, mdat_payload + 16); }
	else { put32(b, (unsigned)(mdat_payload + 8)); buf_put(b, "mdat", 4); }
	wflush(b, 1);
	return moov_size;
}

/* builds ftyp + moov + mdat header into head.bin; chunk offsets depend on the moov
 * size, so it's counted until that size is stable, then written */
static int build_head(ytc_media *m) {
	unsigned long long mdat_payload = 0;
	for (int i = 0; i < m->nc; i++) mdat_payload += m->c[i].len;
	int large = mdat_payload + 8 > 0xFFFFFFFFull;
	long long moov_len = 0;
	buf b;
	buf_init(&b);
	memset(&W, 0, sizeof(W));
	int ok = 0;
	for (int pass = 0; pass < 4 && !W.err; pass++) {
		long long got = head_pass(m, &b, moov_len, large, mdat_payload);
		if (got == moov_len) { ok = 1; break; }
		moov_len = got;
	}
	if (ok && !W.err && ytc_file_write("head.bin", "", 0) == 0) {
		W.stream = 1;
		long long got = head_pass(m, &b, moov_len, large, mdat_payload);
		if (got != moov_len) W.err = 1;
	} else W.err = 1;
	buf_free(&b);
	if (W.err) return -1;
	m->head = 0;
	m->head_len = (int)W.base;
	m->total = m->head_len + (long long)mdat_payload;
	return 0;
}

/* ------------------------------------------------------------------ build */
static void track_free(mtrack *t) {
	for (int i = 0; i < t->nf; i++) ytc_free(t->f[i].s);
	ytc_free(t->f); ytc_free(t->url); ytc_free(t->stsd); ytc_free(t->win);
	if (t->mu) ytc_mutex_free(t->mu);
	memset(t, 0, sizeof(*t));
}
static void media_free(ytc_media *m) {
	for (int i = 0; i < 2; i++) track_free(&m->t[i]);
	ytc_free(m->c); ytc_free(m->head); ytc_free(m);
}

static ytc_media *build_streams(ytc_media *m, long long idx_end[2], const char *id, long long t0);

static ytc_media *build(const char *id, int hd) {
	long long t0 = ytc_now();
	it_ensure_visitor(); /* the visionos client needs visitorData */
	ytc_media *res = 0;
	int skip = 0;
	/* if a stream can't be read, the player response is fetched again (fresh stream
	 * URLs) and the next quality is tried */
	/* YouTube now refuses (403) some visionos stream URLs part-way through the file;
	 * the android_vr client's URLs are the fallback */
	static const int clients[3] = {CLIENT_VISIONOS, CLIENT_ANDROID_VR, CLIENT_VISIONOS};
	for (int attempt = 0; attempt < 3 && !res; attempt++) {
		int cl = clients[attempt];
		if (attempt == 2 && !skip) break;
		buf body; buf_init(&body);
		buf_puts(&body, "\"videoId\":\""); buf_puts(&body, id); buf_puts(&body, "\",\"contentCheckOk\":true,\"racyCheckOk\":true");
		int st = 0;
		cJSON *r = it_call(cl, "player", body.p, 0, &st);
		buf_free(&body);
		const char *ps = jstr(J(r, "playabilityStatus"), "status");
		if (!r || !ps || strcmp(ps, "OK")) {
			mlog(cl == CLIENT_ANDROID_VR ? "not playable (android_vr):" : "not playable:", ps ? ps : "no response", st);
			cJSON_Delete(r);
			continue;
		}
		const cJSON *af = J(J(r, "streamingData"), "adaptiveFormats");
		ytc_media *m = ytc_malloc(sizeof(ytc_media));
		if (!m) { cJSON_Delete(r); break; }
		memset(m, 0, sizeof(*m));
		long long idx_end[2];
		idx_end[0] = pick(af, 1, hd, &m->t[0], attempt == 2 ? skip : 0);
		idx_end[1] = pick(af, 0, 0, &m->t[1], 0);
		cJSON_Delete(r);
		m->t[0].ua = m->t[1].ua = cl == CLIENT_ANDROID_VR ? it_vr_ua() : it_vos_ua();
		if (idx_end[0] < 0 || idx_end[1] < 0) { mlog("no H.264/AAC streams for", id, -1); media_free(m); continue; }
		int vitag = m->t[0].itag;
		res = build_streams(m, idx_end, id, t0); /* frees m on failure */
		if (!res) { skip = vitag; mlog(attempt == 0 ? "retrying with the android_vr client" : "retrying with a lower quality than itag", 0, attempt == 0 ? -1 : vitag); }
		else if (cl == CLIENT_ANDROID_VR) mlog("streams from the android_vr client", 0, -1);
	}
	return res;
}

/* m->t[0..1].url/itag/video are set; idx_end = last byte of each stream's sidx */
static ytc_media *build_streams(ytc_media *m, long long idx_end[2], const char *id, long long t0) {
	g_refused = 0;
	for (int ti = 0; ti < 2; ti++) {
		mtrack *t = &m->t[ti];
		char *d = 0;
		int n = 0;
		int rr = fetch_range(t, 0, idx_end[ti] + 1, &d, &n);
		int pr = rr < 0 ? rr : parse_init(t, (unsigned char *)d, n, idx_end[ti]);
		ytc_free(d);
		if (pr < 0) { mlog("init/index failed, itag", 0, t->itag * 1000 + (pr < 0 ? -pr : 0)); media_free(m); return 0; }
	}
	/* moof headers of every fragment, both tracks, in parallel */
	int total = m->t[0].nf + m->t[1].nf;
	moof_job *jobs = ytc_malloc(total * sizeof(moof_job));
	void **args = ytc_malloc(total * sizeof(void *));
	if (!jobs || !args) { ytc_free(jobs); ytc_free(args); media_free(m); return 0; }
	int k = 0;
	for (int ti = 0; ti < 2; ti++)
		for (int i = 0; i < m->t[ti].nf; i++) { jobs[k].t = &m->t[ti]; jobs[k].f = &m->t[ti].f[i]; args[k] = &jobs[k]; k++; }
	/* 3 at a time: more parallel requests made googlevideo refuse (401/403) part-way */
	ytc_parallel(fetch_moof, args, total, ytc_cfg.net_conns > 0 && ytc_cfg.net_conns < 3 ? ytc_cfg.net_conns : 3);
	int refused = g_refused;
	g_refused = 0; /* only stops this build's probes, never playback reads */
	if (refused) mlog("googlevideo kept refusing this build's requests", 0, -1);
	for (int i = 0; i < total; i++)
		if (!jobs[i].f->ok) {
			buf lb; buf_init(&lb);
			buf_puts(&lb, "fragment "); buf_putll(&lb, jobs[i].f - jobs[i].t->f); buf_puts(&lb, " of itag "); buf_putll(&lb, jobs[i].t->itag);
			buf_puts(&lb, " at "); buf_putll(&lb, jobs[i].f->off); buf_puts(&lb, ": error");
			mlog(lb.p, 0, jobs[i].err);
			buf_free(&lb);
			break;
		}
	ytc_free(jobs); ytc_free(args);
	for (int ti = 0; ti < 2; ti++) {
		mtrack *t = &m->t[ti];
		for (int i = 0; i < t->nf; i++) {
			if (!t->f[i].ok) { mlog("fragment header failed, itag", 0, t->itag * 100000LL + i); media_free(m); return 0; }
			t->nsamples += t->f[i].ns;
			for (int s = 0; s < t->f[i].ns; s++) t->duration += t->f[i].s[s].dur;
		}
		t->mu = ytc_mutex_new();
	}
	/* Chunks of about CHUNK_MS each (fragments are 5-10 s), interleaved by time with
	 * audio leading: an audio chunk goes before the video chunk it overlaps. The file
	 * then looks like the ffmpeg muxes the bridge server made, which the app plays. */
	int ncap[2] = {0, 0};
	for (int ti = 0; ti < 2; ti++) {
		mtrack *t = &m->t[ti];
		unsigned long long lim = (unsigned long long)t->timescale * CHUNK_MS / 1000, acc = 0;
		for (int i = 0; i < t->nf; i++) {
			if (t->f[i].ns) ncap[ti]++;
			acc = 0;
			for (int s = 0; s < t->f[i].ns; s++) { acc += t->f[i].s[s].dur; if (acc >= lim && s + 1 < t->f[i].ns) { ncap[ti]++; acc = 0; } }
		}
	}
	m->c = ytc_malloc((ncap[0] + ncap[1] + 1) * sizeof(mchunk));
	if (!m->c) { media_free(m); return 0; }
	/* per-track cursors: fragment, sample within it, upstream offset, start time */
	int fi[2] = {0, 0}, si[2] = {0, 0};
	long long src[2] = {0, 0};
	unsigned long long ts[2] = {0, 0};
	for (int ti = 0; ti < 2; ti++) if (m->t[ti].nf) src[ti] = m->t[ti].f[0].data_off;
	for (;;) {
		/* skip empty fragments / move to the next fragment */
		for (int ti = 0; ti < 2; ti++) {
			mtrack *t = &m->t[ti];
			while (fi[ti] < t->nf && si[ti] >= t->f[fi[ti]].ns) { fi[ti]++; si[ti] = 0; if (fi[ti] < t->nf) src[ti] = t->f[fi[ti]].data_off; }
		}
		int have0 = fi[0] < m->t[0].nf, have1 = fi[1] < m->t[1].nf;
		if (!have0 && !have1) break;
		/* the next video chunk: its duration decides the order */
		unsigned long long d0 = 0;
		int n0 = 0;
		if (have0) {
			mtrack *t = &m->t[0];
			unsigned long long lim = (unsigned long long)t->timescale * CHUNK_MS / 1000;
			mfrag *f = &t->f[fi[0]];
			for (int s = si[0]; s < f->ns; s++) { d0 += f->s[s].dur; n0++; if (d0 >= lim) break; }
		}
		int take_video;
		if (!have0) take_video = 0;
		else if (!have1) take_video = 1;
		else /* video first only if it ends before the next audio chunk starts */
			take_video = (ts[0] + d0) * m->t[1].timescale <= ts[1] * m->t[0].timescale;
		int ti = take_video ? 0 : 1;
		mtrack *t = &m->t[ti];
		mfrag *f = &t->f[fi[ti]];
		unsigned long long lim = (unsigned long long)t->timescale * CHUNK_MS / 1000, d = 0;
		unsigned len = 0, ns = 0;
		for (int s = si[ti]; s < f->ns; s++) { d += f->s[s].dur; len += f->s[s].size & ~SYNC; ns++; if (d >= lim) break; }
		mchunk *c = &m->c[m->nc++];
		c->src = src[ti];
		c->len = len;
		c->ns = ns;
		c->t = (unsigned char)ti;
		si[ti] += ns;
		src[ti] += len;
		ts[ti] += d;
	}
	if (build_head(m) < 0) { mlog("moov: out of memory or no scratch file for", id, -1); media_free(m); return 0; }
	/* the per-sample tables are in the moov now */
	for (int ti = 0; ti < 2; ti++) for (int i = 0; i < m->t[ti].nf; i++) { ytc_free(m->t[ti].f[i].s); m->t[ti].f[i].s = 0; }
	buf lb; buf_init(&lb);
	buf_puts(&lb, "[media] "); buf_puts(&lb, id); buf_puts(&lb, " itags "); buf_putll(&lb, m->t[0].itag); buf_putc(&lb, '+');
	buf_putll(&lb, m->t[1].itag); buf_puts(&lb, ", "); buf_putll(&lb, total); buf_puts(&lb, " fragments, moov ");
	buf_putll(&lb, m->head_len / 1024); buf_puts(&lb, " KB, file "); buf_putll(&lb, m->total / (1024 * 1024)); buf_puts(&lb, " MB, ");
	buf_putll(&lb, ytc_now() - t0); buf_puts(&lb, " s");
	ytc_log(lb.p);
	buf_free(&lb);
	return m;
}

/* host tests: build from two DASH URLs directly (not cached) */
ytc_media *media_build_urls(const char *video_url, long long video_index_end, const char *audio_url, long long audio_index_end) {
	ytc_media *m = ytc_malloc(sizeof(ytc_media));
	if (!m) return 0;
	memset(m, 0, sizeof(*m));
	m->t[0].url = ytc_strdup(video_url); m->t[0].video = 1; m->t[0].itag = 136;
	m->t[1].url = ytc_strdup(audio_url); m->t[1].itag = 140;
	long long idx[2] = {video_index_end, audio_index_end};
	m = build_streams(m, idx, "test", ytc_now());
	if (m) m->refs = 1;
	return m;
}

/* ------------------------------------------------------------------ cache + API */
#define MEDIA_CACHE 1 /* one remuxed video at a time: the Vita heap is small */
static ytc_media *g_media[MEDIA_CACHE];
static void *g_build_mu;

void media_init(void) { if (!g_build_mu) g_build_mu = ytc_mutex_new(); }

ytc_media *media_get(const char *id, int hd) {
	char key[20];
	memcpy(key, id, 11);
	key[11] = hd ? 'h' : 's';
	key[12] = 0;
	/* one build at a time: the HEAD and the GET that follows it wait for the same one */
	ytc_mutex_lock(g_build_mu);
	ytc_media *m = 0;
	ytc_lock();
	for (int i = 0; i < MEDIA_CACHE; i++)
		if (g_media[i] && !strcmp(g_media[i]->key, key) && ytc_now() - g_media[i]->built < 4 * 3600) { m = g_media[i]; m->refs++; break; }
	ytc_unlock();
	if (!m) {
		/* make room first: drop the previous video if nothing plays it, and the caches */
		ytc_lock();
		for (int i = 0; i < MEDIA_CACHE; i++)
			if (g_media[i] && g_media[i]->refs == 1) { ytc_media *old = g_media[i]; g_media[i] = 0; old->evicted = 1; old->refs = 0; ytc_unlock(); media_free(old); ytc_lock(); }
		ytc_unlock();
		ytc_purge_caches();
#ifdef YTC_HOST_TEST
		/* host tests: YTC_TEST_MEDIA="video_url vidx_end audio_url aidx_end" replaces YouTube */
		const char *tm = getenv("YTC_TEST_MEDIA");
		char vu[256], au[256];
		long long vi, ai;
		if (tm && sscanf(tm, "%255s %lld %255s %lld", vu, &vi, au, &ai) == 4) m = media_build_urls(vu, vi, au, ai);
		else
#endif
		m = build(id, hd);
		if (m) {
			strcpy(m->key, key);
			m->built = ytc_now();
			m->refs = 1;
			ytc_lock();
			int slot = 0;
			for (int i = 0; i < MEDIA_CACHE; i++) if (!g_media[i] || g_media[i]->built < g_media[slot]->built) { slot = i; if (!g_media[i]) break; }
			ytc_media *old = g_media[slot];
			g_media[slot] = m;
			m->refs++; /* the cache's reference */
			if (old) { old->evicted = 1; if (--old->refs == 0) media_free(old); }
			ytc_unlock();
		}
	}
	ytc_mutex_unlock(g_build_mu);
	return m;
}

void media_release(ytc_media *m) {
	if (!m) return;
	ytc_lock();
	int free_it = --m->refs == 0;
	ytc_unlock();
	if (free_it) media_free(m);
}

long long media_size(ytc_media *m) { return m->total; }

int ytc_media_read(ytc_media *m, long long off, char *dst, int n) {
	if (off >= m->total || n <= 0) return 0;
	if (off + n > m->total) n = (int)(m->total - off);
	if (off < m->head_len) {
		int k = (int)(m->head_len - off) < n ? (int)(m->head_len - off) : n;
		if (m->head) { memcpy(dst, m->head + off, k); return k; }
		return ytc_file_read("head.bin", off, dst, k);
	}
	/* chunk containing off */
	int lo = 0, hi = m->nc - 1;
	while (lo < hi) { int mid = (lo + hi + 1) / 2; if (m->c[mid].out <= off) lo = mid; else hi = mid - 1; }
	mchunk *c = &m->c[lo];
	long long in = off - c->out;
	if (in >= c->len) return -1;
	if (n > (long long)c->len - in) n = (int)(c->len - in);
	mtrack *t = &m->t[c->t];
	long long src = c->src + in;
	ytc_mutex_lock(t->mu);
	if (!t->win || src < t->win_off || src >= t->win_off + t->win_len) {
		ytc_free(t->win);
		t->win = 0;
		t->win_len = 0;
		char *d = 0;
		int dl = 0;
		/* read ahead through the following fragments of this track (moof bytes included) */
		if (fetch_range(t, src, WINDOW, &d, &dl) < 0 || dl <= 0) { ytc_free(d); ytc_mutex_unlock(t->mu); return -2; }
		t->win = d;
		t->win_off = src;
		t->win_len = dl;
	}
	int k = (int)(t->win_off + t->win_len - src);
	if (k > n) k = n;
	memcpy(dst, t->win + (src - t->win_off), k);
	ytc_mutex_unlock(t->mu);
	return k;
}
