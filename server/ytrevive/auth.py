"""Sign-in bridge.

The app opens accounts.google.com/o/oauth2/auth in the system browser with its
own (now disabled) OAuth client, waits for a redirect to
vitayt.dl.playstation.net/vitayt/authorized.html?code=..., then exchanges the
code at accounts.google.com/o/oauth2/token and sends `Authorization: Bearer`
on every GData call.

The plugin points the browser at /o/oauth2/auth here instead. We run Google's
OAuth device flow with the YouTube TV client (the same thing ViTube, VivoTube
and SmartTube do), show the user code on a Vita-friendly page that refreshes
itself, and once the user has approved it on youtube.com/activate we redirect
to the callback with a one-time code. The token endpoint then hands the real
Google tokens to the app, so the server keeps no long-lived state.
"""
from __future__ import annotations

import html
import logging
import secrets
import time
from urllib.parse import urlencode

import aiohttp
from aiohttp import web

log = logging.getLogger("ytrevive.auth")

TV_CLIENT_ID = "861556708454-d6dlm3lh05idd8npek18k6be8ba3oc68.apps.googleusercontent.com"
TV_CLIENT_SECRET = "SboVhoG9s0rNafixCSGGKXAT"
SCOPE = "http://gdata.youtube.com https://www.googleapis.com/auth/youtube"
DEVICE_URL = "https://oauth2.googleapis.com/device/code"
TOKEN_URL = "https://oauth2.googleapis.com/token"
PS_CALLBACK = "https://vitayt.dl.playstation.net/vitayt/authorized.html"

PAGE = """<!DOCTYPE html PUBLIC "-//W3C//DTD XHTML 1.0 Transitional//EN" "http://www.w3.org/TR/xhtml1/DTD/xhtml1-transitional.dtd">
<html><head><meta http-equiv="Content-Type" content="text/html; charset=utf-8"/>
{refresh}<title>YouTube sign in</title>
<style type="text/css">
body {{ background:#181818; color:#f1f1f1; font-family:sans-serif; margin:0; padding:24px 32px; }}
h1 {{ font-size:30px; margin:0 0 18px 0; color:#fff; }}
.code {{ font-size:64px; font-weight:bold; letter-spacing:6px; color:#fff; background:#cc0000;
        padding:14px 26px; display:inline-block; margin:12px 0 18px 0; }}
p {{ font-size:22px; line-height:1.4; margin:8px 0; color:#ddd; }}
.url {{ color:#3ea6ff; font-weight:bold; }}
.small {{ font-size:17px; color:#999; }}
a {{ color:#3ea6ff; font-size:22px; }}
</style></head><body>{body}</body></html>"""


class Auth:
    def __init__(self, session: aiohttp.ClientSession):
        self.session = session
        self.pending: dict[str, dict] = {}   # sid -> device flow state
        self.codes: dict[str, dict] = {}     # one-time code -> token response

    def _gc(self):
        now = time.time()
        for d in (self.pending, self.codes):
            for k in [k for k, v in d.items() if v.get("expires", 0) < now]:
                d.pop(k, None)

    @staticmethod
    def _page(body: str, refresh_url: str | None = None, seconds: int = 5) -> web.Response:
        refresh = f'<meta http-equiv="refresh" content="{seconds};url={html.escape(refresh_url)}"/>' if refresh_url else ""
        return web.Response(text=PAGE.format(refresh=refresh, body=body), content_type="text/html", charset="utf-8",
                            headers={"Cache-Control": "no-store"})

    async def start(self, request: web.Request) -> web.Response:
        """GET /o/oauth2/auth (opened by the app in the browser)."""
        self._gc()
        cb = "local" if request.query.get("ytr_cb") == "1" else "ps"
        data = {"client_id": TV_CLIENT_ID, "scope": SCOPE,
                "device_id": secrets.token_hex(16), "device_model": "ytlr::"}
        try:
            async with self.session.post(DEVICE_URL, data=data, timeout=aiohttp.ClientTimeout(total=20)) as r:
                js = await r.json(content_type=None)
        except Exception as e:
            log.warning("device code request failed: %s", e)
            js = {}
        if "device_code" not in js:
            return self._page(f"<h1>Sign in is unavailable</h1><p>Google did not return a code "
                              f"({html.escape(str(js.get('error', 'network error')))}).</p>"
                              f"<p><a href='{html.escape(request.path_qs)}'>Try again</a></p>")
        sid = secrets.token_urlsafe(12)
        self.pending[sid] = {"device_code": js["device_code"], "user_code": js["user_code"],
                             "interval": int(js.get("interval", 5)), "cb": cb,
                             "verification_url": js.get("verification_url", "https://www.google.com/device"),
                             "expires": time.time() + int(js.get("expires_in", 1800))}
        return self._waiting(sid)

    def _waiting(self, sid: str, note: str = "") -> web.Response:
        st = self.pending[sid]
        poll = f"/o/oauth2/auth/poll?{urlencode({'sid': sid})}"
        body = ("<h1>Sign in to YouTube</h1>"
                "<p>On your phone or computer, go to <span class='url'>youtube.com/activate</span> "
                f"(or <span class='url'>{html.escape(st['verification_url'].replace('https://', ''))}</span>) and enter:</p>"
                f"<div class='code'>{html.escape(st['user_code'])}</div>"
                "<p>This page continues by itself once you have approved access.</p>"
                f"{note}<p class='small'>Signing in goes through your YTRevive server. "
                "Close the browser to cancel.</p>")
        return self._page(body, poll, max(st["interval"], 5))

    async def poll(self, request: web.Request) -> web.Response:
        self._gc()
        sid = request.query.get("sid", "")
        st = self.pending.get(sid)
        if not st:
            return self._page("<h1>This sign-in code has expired</h1><p>Close the browser and choose "
                              "Sign In again.</p>")
        data = {"client_id": TV_CLIENT_ID, "client_secret": TV_CLIENT_SECRET, "device_code": st["device_code"],
                "grant_type": "urn:ietf:params:oauth:grant-type:device_code"}
        try:
            async with self.session.post(TOKEN_URL, data=data, timeout=aiohttp.ClientTimeout(total=20)) as r:
                js = await r.json(content_type=None)
        except Exception as e:
            log.warning("token poll failed: %s", e)
            return self._waiting(sid)
        err = js.get("error")
        if err in ("authorization_pending", "slow_down"):
            if err == "slow_down":
                st["interval"] += 5
            return self._waiting(sid)
        if err:
            self.pending.pop(sid, None)
            return self._page(f"<h1>Sign in failed</h1><p>{html.escape(err)}</p>"
                              "<p>Close the browser and choose Sign In again.</p>")

        self.pending.pop(sid, None)
        code = secrets.token_urlsafe(24)
        self.codes[code] = {"token": js, "expires": time.time() + 600}
        if st["cb"] == "local":
            target = f"/vitayt/authorized.html?{urlencode({'code': code})}"
        else:
            target = f"{PS_CALLBACK}?{urlencode({'code': code})}"
        log.info("device flow approved, redirecting to callback")
        raise web.HTTPFound(target)

    async def authorized_page(self, request: web.Request) -> web.Response:
        return self._page("<h1>Signed in</h1><p>Returning to YouTube...</p>")

    async def token(self, request: web.Request) -> web.Response:
        """POST /o/oauth2/token (form encoded, from the app)."""
        self._gc()
        form = await request.post()
        grant = form.get("grant_type", "")
        if grant == "authorization_code":
            ent = self.codes.pop(form.get("code", ""), None)
            if not ent:
                return web.json_response({"error": "invalid_grant"}, status=400)
            tok = ent["token"]
            return web.json_response({
                "access_token": tok.get("access_token", ""),
                "token_type": "Bearer",
                "expires_in": int(tok.get("expires_in", 3600)),
                "refresh_token": tok.get("refresh_token", ""),
            })
        if grant == "refresh_token":
            rt = form.get("refresh_token", "")
            data = {"client_id": TV_CLIENT_ID, "client_secret": TV_CLIENT_SECRET,
                    "refresh_token": rt, "grant_type": "refresh_token"}
            async with self.session.post(TOKEN_URL, data=data, timeout=aiohttp.ClientTimeout(total=20)) as r:
                js = await r.json(content_type=None)
                if r.status != 200 or "access_token" not in js:
                    return web.json_response({"error": js.get("error", "invalid_grant")}, status=400)
            return web.json_response({
                "access_token": js["access_token"],
                "token_type": "Bearer",
                "expires_in": int(js.get("expires_in", 3600)),
                "refresh_token": rt,
            })
        return web.json_response({"error": "unsupported_grant_type"}, status=400)


def bearer(request: web.Request) -> str | None:
    h = request.headers.get("Authorization", "")
    if h.lower().startswith("bearer "):
        tok = h[7:].strip()
        return tok or None
    return None
