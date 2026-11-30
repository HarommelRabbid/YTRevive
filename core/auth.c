/* Sign-in without a server: Google's OAuth device flow with the YouTube TV client
 * (what the bridge server did, see server/ytrevive/auth.py).
 *
 * 1. The plugin's browser hook asks for a code (GET /signin/start) and opens a page
 *    that shows it: the user enters it at youtube.com/activate on a phone or computer,
 *    then taps Continue, which goes to the app's callback URL with code=<sid>.
 * 2. The app trades that code at accounts.google.com/o/oauth2/token (answered here):
 *    we poll Google until the user has approved and return Google's tokens. Refreshes
 *    go to Google directly. Nothing long-lived is kept in the plugin.
 */
#include <string.h>
#include "yt.h"

#define TV_CLIENT_ID "861556708454-d6dlm3lh05idd8npek18k6be8ba3oc68.apps.googleusercontent.com"
#define TV_CLIENT_SECRET "SboVhoG9s0rNafixCSGGKXAT"
#define SCOPE "http://gdata.youtube.com https://www.googleapis.com/auth/youtube"
/* for the sign-in page (main.c) */
const char *auth_client_id(void);
const char *auth_client_id(void) { return "client_id=" TV_CLIENT_ID "&client_secret=" TV_CLIENT_SECRET; }
#define DEVICE_URL "https://oauth2.googleapis.com/device/code"
#define TOKEN_URL "https://oauth2.googleapis.com/token"

typedef struct { char sid[20]; char device_code[160]; int interval; long long expires; char *token; /* JSON for the app, once approved */ } pending_t;
static pending_t g_pending[3];
static int g_pending_next;

static void form_put(buf *b, const char *k, const char *v) {
	if (b->len) buf_putc(b, '&');
	buf_puts(b, k); buf_putc(b, '=');
	buf_urlenc(b, v);
}

static cJSON *post_form(const char *url, const char *form, int *status) {
	ytc_header h[1] = {{"Content-Type", "application/x-www-form-urlencoded"}};
	char *out = 0;
	int n = 0, st = 0;
	if (ytc_http("POST", url, h, 1, form, (int)strlen(form), &st, &out, &n) < 0) { ytc_free(out); if (status) *status = 0; return 0; }
	if (status) *status = st;
	cJSON *r = cJSON_Parse(out);
	ytc_free(out);
	return r;
}

/* value of key in an x-www-form-urlencoded body, decoded */
static int form_get(const char *body, const char *key, char *out, int max) {
	int kl = (int)strlen(key);
	const char *p = body;
	out[0] = 0;
	while (p && *p) {
		if (!strncmp(p, key, kl) && p[kl] == '=') {
			p += kl + 1;
			int o = 0;
			while (*p && *p != '&' && o < max - 1) {
				if (*p == '+') { out[o++] = ' '; p++; }
				else if (*p == '%' && p[1] && p[2]) {
					int h = 0;
					for (int i = 1; i <= 2; i++) { char c = p[i]; h = h * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'); }
					out[o++] = (char)h; p += 3;
				} else out[o++] = *p++;
			}
			out[o] = 0;
			return 1;
		}
		p = strchr(p, '&');
		if (p) p++;
	}
	return 0;
}

static void text_resp(ytc_response *r, int status, const char *ct, buf *b) {
	r->handled = 1;
	r->status = status;
	r->content_type = ct;
	r->body_len = b->len;
	r->body = buf_take(b);
}

static void json_error(ytc_response *r, int status, const char *err) {
	buf b; buf_init(&b);
	buf_puts(&b, "{\"error\":\""); buf_puts(&b, err); buf_puts(&b, "\"}");
	text_resp(r, status, "application/json", &b);
}

static void token_json(ytc_response *resp, const cJSON *g, const char *refresh);

/* GET /signin/start -> "sid\nuser_code\nverification_url\n" (text) or 502 */
void auth_start(ytc_response *resp) {
	static unsigned seq;
	char devid[40];
	long long t = ytc_now();
	seq++;
	for (int i = 0; i < 32; i++) devid[i] = "0123456789abcdef"[(unsigned)((t >> (i % 8)) ^ (seq * 2654435761u >> (i % 16)) ^ i * 7) & 15];
	devid[32] = 0;
	buf f; buf_init(&f);
	form_put(&f, "client_id", TV_CLIENT_ID);
	form_put(&f, "scope", SCOPE);
	form_put(&f, "device_id", devid);
	form_put(&f, "device_model", "ytlr::");
	int st = 0;
	cJSON *r = post_form(DEVICE_URL, f.p, &st);
	buf_free(&f);
	const char *dc = jstr(r, "device_code"), *uc = jstr(r, "user_code");
	if (!dc || !uc || strlen(dc) >= sizeof(g_pending[0].device_code)) {
		buf b; buf_init(&b);
		buf_puts(&b, "error\n"); buf_puts(&b, jstr(r, "error") ? jstr(r, "error") : "no response"); buf_putc(&b, '\n');
		text_resp(resp, 502, "text/plain", &b);
		cJSON_Delete(r);
		return;
	}
	ytc_lock();
	pending_t *p = &g_pending[g_pending_next++ % 3];
	ytc_free(p->token);
	memset(p, 0, sizeof(*p));
	for (int i = 0; i < 16; i++) p->sid[i] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[(unsigned)(devid[i * 2] * 31 + devid[i * 2 + 1] + i) & 31];
	strcpy(p->device_code, dc);
	int iv = (int)cJSON_GetNumberValue(J(r, "interval"));
	p->interval = iv > 0 ? iv : 5;
	int ex = (int)cJSON_GetNumberValue(J(r, "expires_in"));
	p->expires = ytc_now() + (ex > 0 ? ex : 1800);
	char sid[20];
	strcpy(sid, p->sid);
	pending_t saved = *p;
	saved.token = 0;
	ytc_unlock();
	/* the app is restarted when the browser comes back: keep the code on disk */
	ytc_file_write("signin.dat", &saved, (int)sizeof(saved));
	buf b; buf_init(&b);
	buf_puts(&b, sid); buf_putc(&b, '\n');
	buf_puts(&b, uc); buf_putc(&b, '\n');
	const char *vu = jstr(r, "verification_url");
	buf_puts(&b, vu ? vu : "https://www.google.com/device"); buf_putc(&b, '\n');
	buf_puts(&b, dc); buf_putc(&b, '\n'); /* for the page's own polling */
	text_resp(resp, 200, "text/plain", &b);
	cJSON_Delete(r);
	ytc_log("[auth] device code issued");
}

static void token_json(ytc_response *resp, const cJSON *g, const char *refresh) {
	buf b; buf_init(&b);
	buf_puts(&b, "{\"access_token\":\""); buf_puts(&b, jstr(g, "access_token"));
	buf_puts(&b, "\",\"token_type\":\"Bearer\",\"expires_in\":");
	int ex = (int)cJSON_GetNumberValue(J(g, "expires_in"));
	buf_putll(&b, ex > 0 ? ex : 3600);
	const char *rt = jstr(g, "refresh_token");
	if (!rt) rt = refresh;
	if (rt) { buf_puts(&b, ",\"refresh_token\":\""); buf_puts(&b, rt); buf_putc(&b, '"'); }
	buf_putc(&b, '}');
	text_resp(resp, 200, "application/json", &b);
}

static void device_form(buf *f, const char *device_code) {
	form_put(f, "client_id", TV_CLIENT_ID);
	form_put(f, "client_secret", TV_CLIENT_SECRET);
	form_put(f, "device_code", device_code);
	form_put(f, "grant_type", "urn:ietf:params:oauth:grant-type:device_code");
}

/* GET /signin/poll?sid=X (the sign-in page asks every few seconds): one check with
 * Google -> "ok" (tokens kept for the app's code exchange), "pending" or "error ..." */
void auth_poll(ytc_response *resp, const char *sid) {
	char dc[160] = "";
	ytc_lock();
	pending_t *p = 0;
	for (int i = 0; i < 3; i++) if (g_pending[i].sid[0] && !strcmp(g_pending[i].sid, sid)) p = &g_pending[i];
	int have = p && p->token;
	if (p) strcpy(dc, p->device_code);
	ytc_unlock();
	buf b; buf_init(&b);
	if (!p) { buf_puts(&b, "error expired"); text_resp(resp, 200, "text/plain", &b); return; }
	if (have) { buf_puts(&b, "ok"); text_resp(resp, 200, "text/plain", &b); return; }
	buf f; buf_init(&f);
	device_form(&f, dc);
	int st = 0;
	cJSON *r = post_form(TOKEN_URL, f.p, &st);
	buf_free(&f);
	const char *err = jstr(r, "error");
	if (r && jstr(r, "access_token")) {
		ytc_response t;
		memset(&t, 0, sizeof(t));
		token_json(&t, r, 0);
		ytc_lock();
		for (int i = 0; i < 3; i++) if (!strcmp(g_pending[i].sid, sid)) { ytc_free(g_pending[i].token); g_pending[i].token = t.body; t.body = 0; }
		ytc_unlock();
		ytc_free(t.body);
		ytc_log("[auth] approved");
		buf_puts(&b, "ok");
	} else if (!err || !strcmp(err, "authorization_pending") || !strcmp(err, "slow_down")) buf_puts(&b, "pending");
	else { buf_puts(&b, "error "); buf_puts(&b, err); }
	cJSON_Delete(r);
	text_resp(resp, 200, "text/plain", &b);
}

/* POST /o/oauth2/token from the app */
void auth_token(ytc_response *resp, const char *body) {
	char grant[64], val[512];
	if (!body) body = "";
	form_get(body, "grant_type", grant, sizeof(grant));
	if (!strcmp(grant, "authorization_code")) {
		form_get(body, "code", val, sizeof(val));
		if (!strncmp(val, "RT.", 3)) { /* the sign-in page got the tokens itself and passed the refresh token */
			ytc_file_write("signin.dat", "", 0);
			buf f; buf_init(&f);
			form_put(&f, "client_id", TV_CLIENT_ID);
			form_put(&f, "client_secret", TV_CLIENT_SECRET);
			form_put(&f, "refresh_token", val + 3);
			form_put(&f, "grant_type", "refresh_token");
			int st = 0;
			cJSON *r = post_form(TOKEN_URL, f.p, &st);
			buf_free(&f);
			if (r && jstr(r, "access_token")) { ytc_log("[auth] signed in (from the page)"); token_json(resp, r, val + 3); }
			else json_error(resp, 400, "invalid_grant");
			cJSON_Delete(r);
			return;
		}
		pending_t p;
		int found = 0;
		ytc_lock();
		for (int i = 0; i < 3; i++)
			if (g_pending[i].sid[0] && !strcmp(g_pending[i].sid, val)) { p = g_pending[i]; memset(&g_pending[i], 0, sizeof(g_pending[i])); found = 1; break; }
		ytc_unlock();
		if (!found) { /* the app restarted after the browser: the code is in signin.dat */
			pending_t d;
			if (ytc_file_read("signin.dat", 0, &d, (int)sizeof(d)) == (int)sizeof(d) && d.sid[sizeof(d.sid) - 1] == 0 &&
			    d.device_code[sizeof(d.device_code) - 1] == 0 && !strcmp(d.sid, val)) {
				p = d; p.token = 0; found = 1;
				ytc_log("[auth] sign-in code from signin.dat (the app was restarted)");
			}
		}
		if (!found) { ytc_log("[auth] unknown sign-in code"); json_error(resp, 400, "invalid_grant"); return; }
		ytc_file_write("signin.dat", "", 0); /* single use */
		if (p.token) { /* approved while the sign-in page was polling */
			buf b; buf_init(&b); buf_puts(&b, p.token); ytc_free(p.token);
			ytc_log("[auth] signed in");
			text_resp(resp, 200, "application/json", &b);
			return;
		}
		buf f; buf_init(&f);
		form_put(&f, "client_id", TV_CLIENT_ID);
		form_put(&f, "client_secret", TV_CLIENT_SECRET);
		form_put(&f, "device_code", p.device_code);
		form_put(&f, "grant_type", "urn:ietf:params:oauth:grant-type:device_code");
		/* the user may tap Continue before approving: keep polling for up to 2 minutes */
		long long until = ytc_now() + 120;
		while (ytc_now() < until && ytc_now() < p.expires) {
			int st = 0;
			cJSON *r = post_form(TOKEN_URL, f.p, &st);
			const char *err = jstr(r, "error");
			if (r && jstr(r, "access_token")) {
				buf_free(&f);
				ytc_log("[auth] signed in");
				token_json(resp, r, 0);
				cJSON_Delete(r);
				return;
			}
			if (err && strcmp(err, "authorization_pending") && strcmp(err, "slow_down")) {
				buf m; buf_init(&m); buf_puts(&m, "[auth] sign-in failed: "); buf_puts(&m, err); ytc_log(m.p); buf_free(&m);
				json_error(resp, 400, "invalid_grant");
				cJSON_Delete(r);
				buf_free(&f);
				return;
			}
			if (err && !strcmp(err, "slow_down")) p.interval += 5;
			cJSON_Delete(r);
			ytc_sleep_ms(p.interval * 1000);
		}
		buf_free(&f);
		ytc_log("[auth] sign-in not approved in time");
		json_error(resp, 400, "invalid_grant");
		return;
	}
	if (!strcmp(grant, "refresh_token")) {
		form_get(body, "refresh_token", val, sizeof(val));
		buf f; buf_init(&f);
		form_put(&f, "client_id", TV_CLIENT_ID);
		form_put(&f, "client_secret", TV_CLIENT_SECRET);
		form_put(&f, "refresh_token", val);
		form_put(&f, "grant_type", "refresh_token");
		int st = 0;
		cJSON *r = post_form(TOKEN_URL, f.p, &st);
		buf_free(&f);
		if (r && jstr(r, "access_token")) token_json(resp, r, val);
		else {
			buf m; buf_init(&m); buf_puts(&m, "[auth] refresh failed: "); buf_puts(&m, jstr(r, "error") ? jstr(r, "error") : "no response");
			ytc_log(m.p); buf_free(&m);
			json_error(resp, 400, jstr(r, "error") ? jstr(r, "error") : "invalid_grant");
		}
		cJSON_Delete(r);
		return;
	}
	json_error(resp, 400, "unsupported_grant_type");
}
