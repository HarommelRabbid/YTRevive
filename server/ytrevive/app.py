"""YTRevive: GData v2 bridge for the official PS Vita YouTube app."""
from __future__ import annotations

import asyncio
import base64
import datetime as dt
import hashlib
import logging
import re
import time
from collections import OrderedDict
from typing import Awaitable, Callable

import aiohttp
from aiohttp import web

from . import gdata
from .auth import Auth, bearer
from .config import Config
from .innertube import (TV, WEB, InnerTube, InnerTubeError, extract_videos, find_all, find_continuation,
                        first_channel_id, gather_limited, parse_ago, parse_count, text, video_from_next, walk,
                        video_from_player)
from .media import Media

log = logging.getLogger("ytrevive")


def _patch_aiohttp():
    """Accept duplicated Content-Length headers (the first value is used)."""
    from aiohttp import http_parser
    http_parser.SINGLETON_HEADERS = frozenset(h for h in http_parser.SINGLETON_HEADERS
                                              if h.lower() != "content-length")


_patch_aiohttp()

VIDEO_ID = r"[A-Za-z0-9_-]{11}"
UPLOADS_PARAMS = "EgZ2aWRlb3PyBgQKAjoA"      # channel "Videos" tab
DESTINATIONS = {                             # still-alive topic channels used for standard feeds
    "music": "UC-9-kyTW8ZkZNDHQJ6FgpwQ",
    "news": "UCYfdidRxbB8Qhf0Nx7ioOYw",
    "sports": "UCEgdi0XIXXZ-qJOFPf4JSKw",
}


class TTLCache(OrderedDict):
    def __init__(self, ttl: float, maxsize: int):
        super().__init__()
        self.ttl, self.maxsize = ttl, maxsize

    def get_fresh(self, key):
        v = super().get(key)
        if v is None:
            return None
        ts, val = v
        if time.time() - ts > self.ttl:
            self.pop(key, None)
            return None
        self.move_to_end(key)
        return val

    def put(self, key, val):
        self[key] = (time.time(), val)
        self.move_to_end(key)
        while len(self) > self.maxsize:
            self.popitem(last=False)


class Pager:
    """Accumulates items from a continuation-based source so GData start-index paging works."""

    def __init__(self, first: Callable[[], Awaitable[tuple[list, str | None]]],
                 more: Callable[[str], Awaitable[tuple[list, str | None]]] | None):
        self.first, self.more = first, more
        self.items: list = []
        self.token: str | None = None
        self.started = False
        self.done = False
        self.lock = asyncio.Lock()
        self.extra: dict = {}

    async def ensure(self, n: int):
        async with self.lock:
            guard = 0
            while len(self.items) < n and not self.done and guard < 8:
                guard += 1
                if not self.started:
                    items, self.token = await self.first()
                    self.started = True
                elif self.token and self.more:
                    items, self.token = await self.more(self.token)
                else:
                    self.done = True
                    break
                known = {i["id"] for i in self.items}
                new = [i for i in items if i["id"] not in known]
                self.items.extend(new)
                if not self.token or not self.more:
                    self.done = True
                elif not new:
                    self.done = True


def sp_param(sort: int = 0, upload_date: int = 0, video_only: bool = True) -> str | None:
    def varint(n):
        out = b""
        while True:
            b = n & 0x7F
            n >>= 7
            out += bytes([b | (0x80 if n else 0)])
            if not n:
                return out
    filt = b""
    if upload_date:
        filt += b"\x08" + varint(upload_date)
    if video_only:
        filt += b"\x10\x01"
    msg = b""
    if sort:
        msg += b"\x08" + varint(sort)
    if filt:
        msg += b"\x12" + varint(len(filt)) + filt
    return base64.b64encode(msg).decode() if msg else None


_SKIP_KEYS = {"commentThreadRenderer", "commentRepliesRenderer", "replies", "commentsHeaderRenderer",
              "engagementPanels", "frameworkUpdates"}


def continuation_items_token(resp) -> str | None:
    """Token that loads more items: the trailing continuationItemRenderer of an item list,
    ignoring the reply threads nested inside comments."""
    found: list[str] = []

    def tok_of(lst):
        if isinstance(lst, list) and lst and isinstance(lst[-1], dict) and "continuationItemRenderer" in lst[-1]:
            cir = lst[-1]["continuationItemRenderer"]
            return (cir.get("continuationEndpoint", {}).get("continuationCommand", {}).get("token")
                    or cir.get("button", {}).get("buttonRenderer", {}).get("command", {})
                       .get("continuationCommand", {}).get("token"))
        return None

    def rec(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k in _SKIP_KEYS:
                    continue
                if k in ("continuationItems", "results", "contents", "items"):
                    t = tok_of(v)
                    if t:
                        found.append(t)
                if isinstance(v, (dict, list)):
                    rec(v)
        elif isinstance(o, list):
            for v in o:
                rec(v)
    rec(resp)
    return found[-1] if found else None


class App:
    def __init__(self, cfg: Config):
        self.cfg = cfg
        self.session: aiohttp.ClientSession | None = None
        self.pagers = TTLCache(ttl=20 * 60, maxsize=300)
        self.meta = TTLCache(ttl=cfg.meta_ttl, maxsize=5000)
        self.ryd = TTLCache(ttl=cfg.meta_ttl, maxsize=5000)
        self.names = TTLCache(ttl=7 * 24 * 3600, maxsize=20000)   # author display name -> channel id
        self.accounts = TTLCache(ttl=3600, maxsize=200)            # token hash -> profile
        self.player_blocked_until = 0.0

    # ------------------------------------------------------------------ setup
    async def on_startup(self, app: web.Application):
        self.session = aiohttp.ClientSession(headers={"Accept-Language": "en-US,en;q=0.9"})
        self.it = InnerTube(self.session, hl=self.cfg.language, gl=self.cfg.region)
        self.auth = Auth(self.session)
        self.media = Media(self.cfg, self.session)

    async def on_cleanup(self, app: web.Application):
        await self.session.close()

    def build(self) -> web.Application:
        app = web.Application(middlewares=[self.mw_log], client_max_size=4 * 1024 * 1024)
        app.on_startup.append(self.on_startup)
        app.on_cleanup.append(self.on_cleanup)
        r = app.router
        r.add_get("/", self.index)
        # device + sign in
        r.add_post("/youtube/accounts/registerDevice", self.register_device)
        r.add_post("/accounts/ClientLogin", self.client_login)
        r.add_get("/o/oauth2/auth", lambda q: self.auth.start(q))
        r.add_get("/o/oauth2/auth/poll", lambda q: self.auth.poll(q))
        r.add_post("/o/oauth2/token", lambda q: self.auth.token(q))
        r.add_get("/vitayt/authorized.html", lambda q: self.auth.authorized_page(q))
        # feeds
        r.add_get("/feeds/api/standardfeeds/{feed}", self.standard_feed)
        r.add_get("/feeds/api/standardfeeds/{region}/{feed}", self.standard_feed)
        r.add_get("/feeds/api/videos", self.search)
        r.add_post("/feeds/api/videos/batch", self.videos_batch)
        r.add_get("/feeds/api/videos/{vid}", self.video)
        r.add_get("/feeds/api/videos/{vid}/related", self.related)
        r.add_get("/feeds/api/videos/{vid}/comments", self.comments)
        r.add_post("/feeds/api/videos/{vid}/comments", self.post_comment)
        r.add_post("/feeds/api/videos/{vid}/ratings", self.rate)
        r.add_post("/feeds/api/videos/{vid}/complaints", self.complaint)
        r.add_get("/feeds/api/users/default/recommendations", self.recommendations)
        r.add_get("/feeds/api/users/default/newsubscriptionvideos", self.subscriptions)
        for lst in ("favorites", "watch_later"):
            r.add_get(f"/feeds/api/users/{{user}}/{lst}", self.favorites)
            r.add_post(f"/feeds/api/users/{{user}}/{lst}", self.add_favorite)
            r.add_post(f"/feeds/api/users/{{user}}/{lst}/batch", self.favorites_batch)
            r.add_delete(f"/feeds/api/users/{{user}}/{lst}/{{fav}}", self.delete_favorite)
        r.add_get("/feeds/api/users/{user}/subscriptions", self.subscriptions_list)
        r.add_post("/feeds/api/users/{user}/subscriptions", self.subscribe)
        r.add_delete("/feeds/api/users/{user}/subscriptions/{sub}", self.unsubscribe)
        r.add_get("/feeds/api/playlists/{plid}", self.playlist_videos)
        r.add_get("/feeds/api/users/{user}/uploads", self.uploads)
        r.add_get("/feeds/api/users/{user}/playlists", self.playlists)
        r.add_get("/feeds/api/users/{user}/events", self.empty_feed)
        r.add_get("/schemas/2007/categories.cat", self.categories)
        r.add_get("/feeds/api/users/{user}", self.profile)
        # media
        r.add_get("/vp/{vid}/{itag}", self.video_stream, allow_head=True)
        r.add_get("/vi/{vid}/{name}", self.thumbnail, allow_head=True)
        r.add_get("/yt3/{path:.+}", self.avatar_proxy, allow_head=True)
        r.add_route("*", "/{tail:.*}", self.not_found)
        return app

    @web.middleware
    async def mw_log(self, request: web.Request, handler):
        t = time.time()
        try:
            resp = await handler(request)
            log.info("%s %s -> %s (%.0f ms)", request.method, request.path_qs[:160], resp.status, (time.time() - t) * 1000)
            return resp
        except web.HTTPException as e:
            log.info("%s %s -> %s (%.0f ms)", request.method, request.path_qs[:160], e.status, (time.time() - t) * 1000)
            raise
        except InnerTubeError as e:
            log.warning("%s %s -> upstream error %s", request.method, request.path_qs[:160], e)
            status = 401 if e.status == 401 else 403 if e.status == 403 else 503
            return self.xml_error(status, "ServiceUnavailableException" if status == 503 else "AuthenticationException", str(e)[:200])
        except Exception:
            log.exception("%s %s failed", request.method, request.path_qs[:160])
            return self.xml_error(500, "InternalError", "internal error")

    # ---------------------------------------------------------------- helpers
    def media_base(self, request: web.Request) -> str:
        return self.cfg.public_url or f"http://{request.host}"

    @staticmethod
    def xml(body: str, status: int = 200) -> web.Response:
        return web.Response(body=body.encode("utf-8"), status=status,
                            content_type="application/atom+xml", charset="UTF-8",
                            headers={"GData-Version": "2.1"})

    def xml_error(self, status: int, code: str, reason: str) -> web.Response:
        return web.Response(body=gdata.error_xml(code, reason).encode(), status=status,
                            content_type="application/vnd.google.gdata.error+xml", charset="UTF-8")

    def require_auth(self, request: web.Request) -> str:
        tok = bearer(request)
        if not tok:
            raise web.HTTPUnauthorized(body=gdata.error_xml("AuthenticationException", "User authentication required."),
                                       content_type="application/vnd.google.gdata.error+xml")
        return tok

    @staticmethod
    def paging(request: web.Request) -> tuple[int, int]:
        try:
            start = max(1, int(request.query.get("start-index", "1")))
        except ValueError:
            start = 1
        try:
            per = int(request.query.get("max-results", "25"))
        except ValueError:
            per = 25
        return start, max(1, min(per, 50))

    def remember(self, items: list[dict]):
        for v in items:
            if v.get("author") and v.get("channel_id"):
                self.names.put(v["author"].strip().lower(), v["channel_id"])

    async def enrich(self, items: list[dict]) -> list[dict]:
        """Fill in full descriptions, exact dates/views and likes for listed videos."""
        if not items:
            return items

        async def one(v: dict) -> dict:
            out = dict(v)
            if self.cfg.enrich:
                m = self.meta.get_fresh(v["id"])
                if m is None:
                    m = await self.fetch_meta(v["id"], need_duration=not v.get("duration"))
                    if m:
                        self.meta.put(v["id"], m)
                for k, val in (m or {}).items():
                    if val not in (None, "", 0, []) or k not in out:
                        if k == "views" and out.get("views") and not val:
                            continue
                        out[k] = val
            if self.cfg.ryd:
                r = self.ryd.get_fresh(v["id"])
                if r is None:
                    try:
                        async with self.session.get("https://returnyoutubedislikeapi.com/votes",
                                                    params={"videoId": v["id"]},
                                                    timeout=aiohttp.ClientTimeout(total=6)) as resp:
                            r = await resp.json(content_type=None) if resp.status == 200 else {}
                    except Exception:
                        r = {}
                    self.ryd.put(v["id"], r)
                if not r and out.get("likes_hint"):
                    out["likes"] = out["likes_hint"]
                if r:
                    out["likes"] = int(r.get("likes") or 0)
                    out["dislikes"] = int(r.get("dislikes") or 0)
                    if not out.get("views"):
                        out["views"] = int(r.get("viewCount") or 0)
            return out

        res = await gather_limited([one(v) for v in items], limit=10)
        final = [r if isinstance(r, dict) else items[i] for i, r in enumerate(res)]
        self.remember(final)
        return final

    async def fetch_meta(self, vid: str, need_duration: bool) -> dict:
        """player (exact) -> next (when player is behind the bot wall) -> search-by-id for duration."""
        m: dict = {}
        if time.time() > self.player_blocked_until:
            try:
                p = await self.it.player(vid)
                m = video_from_player(p) or {}
                if not m and p.get("playabilityStatus", {}).get("status") == "LOGIN_REQUIRED":
                    self.player_blocked_until = time.time() + 600
                    log.info("player endpoint is asking for sign-in (bot check); using /next for 10 min")
            except Exception as e:
                log.debug("player %s failed: %s", vid, e)
        if not m:
            try:
                m = video_from_next(await self.it.next(vid), vid) or {}
            except Exception as e:
                log.debug("next %s failed: %s", vid, e)
        if m and need_duration and not m.get("duration"):
            try:
                for item in extract_videos(await self.it.search(vid, "EgIQAQ==")):
                    if item["id"] == vid:
                        m["duration"] = item.get("duration") or 0
                        m.setdefault("views", item.get("views"))
                        break
            except Exception as e:
                log.debug("search-by-id %s failed: %s", vid, e)
        return m

    async def render_page(self, request: web.Request, key: str, pager_factory: Callable[[], Pager],
                          title: str, feed_id: str, unknown_total: int | None = None,
                          post: Callable[[list], list] | None = None, entry_kw: Callable[[dict], dict] | None = None) -> web.Response:
        start, per = self.paging(request)
        pager = self.pagers.get_fresh(key)
        if pager is None:
            pager = pager_factory()
            self.pagers.put(key, pager)
        await pager.ensure(start - 1 + per + 1)
        items = pager.items
        if post:
            items = post(items)
        page = items[start - 1:start - 1 + per]
        page = await self.enrich(page)
        more = len(items) > start - 1 + per or not pager.done
        if pager.done:
            total = len(items)
        else:
            total = unknown_total if unknown_total else len(items) + per
        base = self.media_base(request)
        entries = [gdata.video_entry(v, self.cfg, base, **(entry_kw(v) if entry_kw else {})) for v in page]
        path, params = request.path, dict(request.query)
        self_url = gdata.page_url(path, params, start, per)
        next_url = gdata.page_url(path, params, start + per, per) if more and page else None
        prev_url = gdata.page_url(path, params, max(1, start - per), per) if start > 1 else None
        return self.xml(gdata.feed(entries, title=title, self_url=self_url, start=start, per_page=per,
                                   total=total, next_url=next_url, prev_url=prev_url, feed_id=feed_id))

    def token_key(self, token: str | None) -> str:
        return hashlib.sha256(token.encode()).hexdigest()[:16] if token else "anon"

    # ------------------------------------------------------------- endpoints
    async def index(self, request):
        c = self.cfg
        return web.Response(content_type="text/html", text=(
            "<html><body style='font-family:sans-serif'><h2>YTRevive server is running</h2>"
            f"<p>720p: {'on' if c.hd else 'off'} &middot; region: {c.region} &middot; "
            f"likes/dislikes: {'RYD' if c.ryd else 'off'} &middot; favorites map to {c.favorites_playlist}</p>"
            f"<p>Point the Vita plugin at <b>http://{request.host}</b></p></body></html>"))

    async def register_device(self, request):
        form = await request.post()
        serial = str(form.get("serialNumber", "")) or request.remote or "vita"
        h = hashlib.sha256(("ytrevive:" + serial).encode()).digest()
        device_id = h[:8].hex()
        device_key = base64.b64encode(h[8:24]).decode()
        return web.Response(text=f"DeviceId={device_id}\nDeviceKey={device_key}\n", content_type="text/plain")

    async def client_login(self, request):
        return web.Response(status=403, text="Error=BadAuthentication\nInfo=WebLoginRequired\n", content_type="text/plain")

    async def empty_feed(self, request):
        start, per = self.paging(request)
        return self.xml(gdata.feed([], title="", self_url=gdata.page_url(request.path, dict(request.query), start, per),
                                   start=start, per_page=per, total=0))

    CATEGORIES = [("Film", "Film & Animation"), ("Autos", "Autos & Vehicles"), ("Music", "Music"),
                  ("Animals", "Pets & Animals"), ("Sports", "Sports"), ("Travel", "Travel & Events"),
                  ("Games", "Gaming"), ("People", "People & Blogs"), ("Comedy", "Comedy"),
                  ("Entertainment", "Entertainment"), ("News", "News & Politics"), ("Howto", "Howto & Style"),
                  ("Education", "Education"), ("Tech", "Science & Technology")]

    async def categories(self, request):
        cats = "".join(f"<atom:category term='{t}' label={gdata.a(l)} xml:lang='en-US'><yt:assignable/>"
                       f"<yt:browsable regions='AR AU BR CA CZ DE ES FR GB HK HU IE IN IT JP KR MX NL NZ PL RO RU SE TW US'/></atom:category>"
                       for t, l in self.CATEGORIES)
        body = ("<?xml version='1.0' encoding='UTF-8'?><app:categories xmlns:app='http://www.w3.org/2007/app' "
                "xmlns:atom='http://www.w3.org/2005/Atom' xmlns:yt='http://gdata.youtube.com/schemas/2007' fixed='yes' "
                "scheme='http://gdata.youtube.com/schemas/2007/categories.cat'>" + cats + "</app:categories>")
        return web.Response(body=body.encode(), content_type="application/atomcat+xml", charset="UTF-8")

    async def not_found(self, request):
        log.warning("unhandled %s %s", request.method, request.path_qs)
        return self.xml_error(404, "ResourceNotFoundException", f"no handler for {request.path}")

    # ---- standard feeds
    async def _destination(self, name: str, gl: str) -> list[dict]:
        key = f"dest:{name}:{gl}"
        cached = self.meta.get_fresh(key)
        if cached is not None:
            return cached
        try:
            r = await self.it.browse(DESTINATIONS[name], gl=gl)
            items = extract_videos(r, include_shorts=self.cfg.include_shorts)
        except Exception as e:
            log.warning("destination %s failed: %s", name, e)
            items = []
        self.meta.put(key, items)
        return items

    async def standard_feed(self, request):
        return await self._standard(request, request.match_info["feed"], request.match_info.get("region"))

    async def _standard(self, request, feed: str, region: str | None):
        m = re.fullmatch(r"([a-z_]+?)_([A-Z][A-Za-z]+)", feed)
        if m and m.group(2) in dict(self.CATEGORIES):
            label = dict(self.CATEGORIES)[m.group(2)]
            return await self._search_feed(request, label.split(" & ")[0], sort=3, upload=3,
                                           title=label, gl=(region or self.cfg.region).upper())
        region = (region or request.query.get("region") or self.cfg.region).upper()
        if not re.fullmatch(r"[A-Z]{2}", region):
            region = self.cfg.region
        when = request.query.get("time", "")
        key = f"std:{region}:{feed}:{when}"

        async def first():
            music, news, sports = await asyncio.gather(*(self._destination(n, region) for n in ("music", "news", "sports")))
            if feed in ("most_viewed", "top_rated", "top_favorites"):
                items = sorted(music + news + sports, key=lambda v: v.get("views") or 0, reverse=True)
            elif feed in ("most_recent",):
                items = sorted(news + music + sports, key=lambda v: v.get("published") or dt.datetime.min.replace(tzinfo=dt.timezone.utc), reverse=True)
            else:  # most_popular, recently_featured, watch_on_mobile, most_discussed, ...
                items = []
                for trio in zip(*(lst + [None] * (max(len(music), len(news), len(sports)) - len(lst)) for lst in (music, news, sports))):
                    items.extend(v for v in trio if v)
            limit = {"today": 1, "this_week": 7, "this_month": 31}.get(when)
            if limit:
                cutoff = dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=limit)
                filtered = [v for v in items if v.get("published") and v["published"] >= cutoff]
                if len(filtered) >= 10:
                    items = filtered
            return items, None

        titles = {"most_popular": "Most Popular", "top_rated": "Top Rated", "most_viewed": "Most Viewed",
                  "most_recent": "Most Recent", "recently_featured": "Featured", "top_favorites": "Top Favorites",
                  "watch_on_mobile": "Watch on Mobile", "most_discussed": "Most Discussed"}
        return await self.render_page(request, key, lambda: Pager(first, None), titles.get(feed, feed.replace("_", " ").title()),
                                      f"tag:youtube.com,2008:standardfeed:{region.lower()}:{feed}")

    # ---- search
    async def search(self, request):
        q = request.query.get("q", "").strip()
        if not q:
            # /feeds/api/videos without q: behave like most_popular
            return await self._standard(request, "most_popular", None)
        orderby = request.query.get("orderby", "relevance")
        sort = {"published": 2, "viewCount": 3, "rating": 1}.get(orderby, 0)
        upload = {"today": 2, "this_week": 3, "this_month": 4}.get(request.query.get("time", ""), 0)
        gl = (request.query.get("region") or request.query.get("restriction") or self.cfg.region)
        gl = gl.upper() if len(gl) == 2 else self.cfg.region
        return await self._search_feed(request, q, sort, upload, f"Videos matching: {q}", gl)

    async def _search_feed(self, request, q, sort, upload, title, gl):
        params = sp_param(sort, upload, True)
        key = f"search:{q}:{params}:{gl}"
        shorts = self.cfg.include_shorts

        async def first():
            r = await self.it.search(q, params, gl=gl)
            return extract_videos(r, shorts), continuation_items_token(r)

        async def more(tok):
            r = await self.it.call("search", {"continuation": tok}, gl=gl)
            return extract_videos(r, shorts), continuation_items_token(r)

        return await self.render_page(request, key, lambda: Pager(first, more), title,
                                      "tag:youtube.com,2008:videos", unknown_total=1000000)

    # ---- single video + batch
    async def _video_meta(self, vid: str) -> dict | None:
        res = await self.enrich([{"id": vid}])
        v = res[0]
        return v if v.get("title") else None

    async def video(self, request):
        vid = request.match_info["vid"]
        if not re.fullmatch(VIDEO_ID, vid):
            return self.xml_error(400, "InvalidRequestUriException", "bad video id")
        v = await self._video_meta(vid)
        if not v:
            return self.xml_error(404, "ResourceNotFoundException", "Video not found")
        if self.cfg.hd and self.cfg.hd_prefetch:
            self.media.prepare(vid, "hd")
        body = "<?xml version='1.0' encoding='UTF-8'?>" + gdata.video_entry(v, self.cfg, self.media_base(request), root=True)
        return self.xml(body)

    async def videos_batch(self, request):
        body = await request.text()
        ids = []
        for m in re.finditer(r"<entry>.*?</entry>", body, re.S):
            mm = re.search(r"/feeds/api/videos/(" + VIDEO_ID + r")", m.group(0))
            if mm:
                ids.append(mm.group(1))
        if not ids:
            ids = re.findall(r"/feeds/api/videos/(" + VIDEO_ID + r")", body)
        base = self.media_base(request)
        metas = await self.enrich([{"id": i} for i in ids])
        entries = []
        for i, v in zip(ids, metas):
            if v.get("title"):
                entries.append(gdata.video_entry(v, self.cfg, base, batch_status=(200, "Success")))
            else:
                entries.append(f"<entry><id>http://gdata.youtube.com/feeds/api/videos/{gdata.x(i)}</id>"
                               "<batch:status code='404' reason='Video not found'/><batch:operation type='query'/></entry>")
        return self.xml(gdata.batch_feed(entries))

    # ---- related
    async def related(self, request):
        vid = request.match_info["vid"]
        key = f"related:{vid}"
        if self.cfg.hd and self.cfg.hd_prefetch and re.fullmatch(VIDEO_ID, vid):
            self.media.prepare(vid, "hd")
        shorts = self.cfg.include_shorts

        def rel_token(r):
            for res in find_all(r, "secondaryResults"):
                t = continuation_items_token(res)
                if t:
                    return t
            return continuation_items_token(r.get("onResponseReceivedEndpoints", []))

        async def first():
            r = await self.it.next(vid)
            sec = find_all(r, "secondaryResults")
            items = extract_videos(sec or r, shorts)
            return [i for i in items if i["id"] != vid], rel_token(r)

        async def more(tok):
            r = await self.it.next(continuation=tok)
            return extract_videos(r, shorts), rel_token(r)

        return await self.render_page(request, key, lambda: Pager(first, more), "Related videos",
                                      f"tag:youtube.com,2008:video:{vid}:related")

    # ---- comments
    async def _comment_page(self, tok: str, token: str | None = None) -> tuple[list[dict], str | None, dict]:
        r = await self.it.next(continuation=tok, token=token)
        out = []
        for p in find_all(r, "commentEntityPayload"):
            pr = p.get("properties", {})
            if pr.get("replyLevel", 0):
                continue
            au = p.get("author", {})
            tb = p.get("toolbar", {})
            out.append({
                "id": pr.get("commentId", ""),
                "text": text(pr.get("content")),
                "author": au.get("displayName", ""),
                "channel_id": au.get("channelId", ""),
                "published": parse_ago(pr.get("publishedTime", "")),
                "likes": parse_count(tb.get("likeCountNotliked", "")),
                "replies": parse_count(tb.get("replyCount", "")),
            })
        if not out:  # older commentRenderer format
            for c in find_all(r, "commentRenderer"):
                out.append({"id": c.get("commentId", ""), "text": text(c.get("contentText")),
                            "author": text(c.get("authorText")), "channel_id": first_channel_id(c.get("authorEndpoint")),
                            "published": parse_ago(text(c.get("publishedTimeText"))),
                            "likes": parse_count(text(c.get("voteCount"))), "replies": int(c.get("replyCount") or 0)})
        params = None
        for ce in find_all(r, "createCommentEndpoint"):
            params = ce.get("createCommentParams")
        return out, continuation_items_token(r), {"create_params": params}

    async def _comments_first_token(self, vid: str, token: str | None = None) -> str | None:
        r = await self.it.next(vid, token=token)
        for s in find_all(r, "itemSectionRenderer"):
            if s.get("sectionIdentifier") == "comment-item-section":
                t = continuation_items_token({"contents": s.get("contents", [])})
                if t:
                    return t
        for ep in find_all(r, "engagementPanelSectionListRenderer"):
            if "comment" in str(ep.get("panelIdentifier", "")):
                t = continuation_items_token(ep)
                if t:
                    return t
        return None

    async def comments(self, request):
        vid = request.match_info["vid"]
        start, per = self.paging(request)
        key = f"comments:{vid}"
        pager = self.pagers.get_fresh(key)
        if pager is None:
            async def first():
                tok = await self._comments_first_token(vid)
                if not tok:
                    return [], None
                items, nxt, _ = await self._comment_page(tok)
                return items, nxt

            async def more(tok):
                items, nxt, _ = await self._comment_page(tok)
                return items, nxt
            pager = Pager(first, more)
            self.pagers.put(key, pager)
        await pager.ensure(start - 1 + per + 1)
        page = pager.items[start - 1:start - 1 + per]
        more_avail = len(pager.items) > start - 1 + per or not pager.done
        path, params = request.path, dict(request.query)
        entries = [gdata.comment_entry(c, vid) for c in page]
        return self.xml(gdata.feed(entries, title="Comments", self_url=gdata.page_url(path, params, start, per),
                                   start=start, per_page=per,
                                   total=len(pager.items) if pager.done else len(pager.items) + per,
                                   next_url=gdata.page_url(path, params, start + per, per) if more_avail and page else None,
                                   prev_url=gdata.page_url(path, params, max(1, start - per), per) if start > 1 else None,
                                   feed_id=f"tag:youtube.com,2008:video:{vid}:comments", kind="comment"))

    async def post_comment(self, request):
        tok = self.require_auth(request)
        vid = request.match_info["vid"]
        body = await request.text()
        m = re.search(r"<content[^>]*>(.*?)</content>", body, re.S)
        msg = gdata_unescape(m.group(1)).strip() if m else ""
        if not msg:
            return self.xml_error(400, "InvalidEntryException", "empty comment")
        first = await self._comments_first_token(vid, token=tok)
        params = None
        if first:
            _, _, extra = await self._comment_page(first, token=tok)
            params = extra.get("create_params")
        if not params:
            return self.xml_error(403, "ServiceForbiddenException", "Commenting is not available for this account or video")
        await self.it.call("comment/create_comment", {"commentText": msg, "createCommentParams": params}, token=tok)
        self.pagers.pop(f"comments:{vid}", None)
        c = {"id": "new", "text": msg, "author": "You", "published": dt.datetime.now(dt.timezone.utc)}
        return self.xml("<?xml version='1.0' encoding='UTF-8'?>" +
                        gdata.comment_entry(c, vid).replace("<entry>", f"<entry {gdata.NS}>", 1), status=201)

    # ---- rating / complaints
    async def rate(self, request):
        tok = self.require_auth(request)
        vid = request.match_info["vid"]
        body = await request.text()
        m = re.search(r"value=['\"](\w+)['\"]", body)
        value = (m.group(1) if m else "like").lower()
        endpoint = {"like": "like/like", "dislike": "like/dislike"}.get(value, "like/removelike")
        try:
            await self.it.call(endpoint, {"target": {"videoId": vid}}, client=TV, token=tok)
        except InnerTubeError as e:
            if e.status in (400, 403):
                await self.it.call(endpoint, {"target": {"videoId": vid}}, client=WEB, token=tok)
            else:
                raise
        self.ryd.pop(vid, None)
        return self.xml("<?xml version='1.0' encoding='UTF-8'?>"
                        f"<entry {gdata.NS}><id>tag:youtube.com,2008:video:{vid}:rating</id>"
                        f"<yt:rating value='{value}'/></entry>", status=201)

    async def complaint(self, request):
        return self.xml(f"<?xml version='1.0' encoding='UTF-8'?><entry {gdata.NS}><id>tag:youtube.com,2008:complaint</id></entry>", status=201)

    # ---- signed-in feeds
    async def _auth_browse_pager(self, browse_id: str, tok: str) -> Pager:
        shorts = self.cfg.include_shorts

        async def first():
            items, nxt = [], None
            for client in (TV, WEB):
                try:
                    r = await self.it.browse(browse_id, client=client, token=tok)
                except InnerTubeError as e:
                    if e.status == 401:
                        raise
                    continue
                items = extract_videos(r, shorts)
                nxt = continuation_items_token(r) or find_continuation(r)
                if items:
                    pager.extra["client"] = client
                    break
            return items, nxt

        async def more(t):
            r = await self.it.browse(continuation=t, client=pager.extra.get("client", TV), token=tok)
            return extract_videos(r, shorts), continuation_items_token(r) or find_continuation(r)

        pager = Pager(first, more)
        return pager

    async def _auth_feed(self, request, browse_id: str, title: str, feed_id: str, entry_kw=None):
        tok = self.require_auth(request)
        key = f"{browse_id}:{self.token_key(tok)}"
        pager = self.pagers.get_fresh(key)
        if pager is None:
            pager = await self._auth_browse_pager(browse_id, tok)
            self.pagers.put(key, pager)
        return await self.render_page(request, key, lambda: pager, title, feed_id, entry_kw=entry_kw)

    async def recommendations(self, request):
        return await self._auth_feed(request, "FEwhat_to_watch", "Recommended for you",
                                     "tag:youtube.com,2008:user:default:recommendations")

    async def subscriptions(self, request):
        return await self._auth_feed(request, "FEsubscriptions", "New subscription videos",
                                     "tag:youtube.com,2008:user:default:newsubscriptionvideos")

    # ---- favorites (Liked videos by default) and Watch later
    def _list_for(self, request) -> str:
        return "WL" if request.path.rstrip("/").split("/")[5] == "watch_later" else self.cfg.favorites_playlist

    async def favorites(self, request):
        pl = self._list_for(request)
        title = "Watch Later" if pl == "WL" else "Favorites"
        return await self._auth_feed(request, "VL" + pl, title, f"tag:youtube.com,2008:user:default:{title.lower()}",
                                     entry_kw=lambda v: {"favorite_id": v["id"]})

    async def _edit_playlist(self, tok: str, pl: str, actions: list[dict]):
        if pl == "LL":  # Liked videos can't be edited directly: like / remove like
            for act in actions:
                vid = act.get("addedVideoId") or act.get("removedVideoId")
                ep = "like/like" if "addedVideoId" in act else "like/removelike"
                await self.it.call(ep, {"target": {"videoId": vid}}, client=TV, token=tok)
            return
        await self.it.call("browse/edit_playlist", {"playlistId": pl, "actions": actions}, client=TV, token=tok)

    async def add_favorite(self, request):
        tok = self.require_auth(request)
        pl = self._list_for(request)
        body = await request.text()
        m = re.search(r"<id>\s*(?:.*?video[:/])?(" + VIDEO_ID + r")\s*</id>", body) or \
            re.search(r"<yt:videoid>(" + VIDEO_ID + r")</yt:videoid>", body)
        if not m:
            return self.xml_error(400, "InvalidEntryException", "missing video id")
        vid = m.group(1)
        await self._edit_playlist(tok, pl, [{"action": "ACTION_ADD_VIDEO", "addedVideoId": vid}])
        self._drop_user_pagers("VL" + pl)
        v = await self._video_meta(vid) or {"id": vid, "title": vid}
        return self.xml("<?xml version='1.0' encoding='UTF-8'?>" +
                        gdata.video_entry(v, self.cfg, self.media_base(request), root=True, favorite_id=vid), status=201)

    async def favorites_batch(self, request):
        tok = self.require_auth(request)
        pl = self._list_for(request)
        body = await request.text()
        favs = re.findall(r"(?:favorite|watch_later|playlist):(" + VIDEO_ID + r")", body)
        favs += [f for f in re.findall(r"/(?:favorites|watch_later)/(" + VIDEO_ID + r")", body) if f not in favs]
        if favs:
            await self._edit_playlist(tok, pl, [{"action": "ACTION_REMOVE_VIDEO_BY_VIDEO_ID", "removedVideoId": f} for f in favs])
        self._drop_user_pagers("VL" + pl)
        entries = [gdata.batch_status_entry(f"tag:youtube.com,2008:favorite:{f}") for f in favs]
        return self.xml(gdata.batch_feed(entries))

    async def delete_favorite(self, request):
        tok = self.require_auth(request)
        pl = self._list_for(request)
        fav = request.match_info["fav"]
        await self._edit_playlist(tok, pl, [{"action": "ACTION_REMOVE_VIDEO_BY_VIDEO_ID", "removedVideoId": fav}])
        self._drop_user_pagers("VL" + pl)
        return web.Response(status=200)

    def _drop_user_pagers(self, prefix: str):
        for k in [k for k in self.pagers if k.startswith(prefix + ":")]:
            self.pagers.pop(k, None)

    # ---- subscriptions (the channel list)
    @staticmethod
    def _channels_from(resp) -> list[dict]:
        out, seen = [], set()

        def add(cid, name, thumbs):
            if cid and cid.startswith("UC") and cid not in seen and name:
                seen.add(cid)
                url = thumbs[-1]["url"] if thumbs else ""
                out.append({"channel_id": cid, "name": name, "avatar": url})

        for c in find_all(resp, "channelRenderer") + find_all(resp, "gridChannelRenderer"):
            add(c.get("channelId"), text(c.get("title")), c.get("thumbnail", {}).get("thumbnails", []))
        for g in find_all(resp, "guideEntryRenderer"):
            cid = g.get("navigationEndpoint", {}).get("browseEndpoint", {}).get("browseId", "")
            add(cid, text(g.get("formattedTitle")), g.get("thumbnail", {}).get("thumbnails", []))
        for t in find_all(resp, "tileRenderer"):
            if t.get("contentType") == "TILE_CONTENT_TYPE_CHANNEL":
                md = t.get("metadata", {}).get("tileMetadataRenderer", {})
                th = t.get("header", {}).get("tileHeaderRenderer", {}).get("thumbnail", {}).get("thumbnails", [])
                add(first_channel_id(t.get("onSelectCommand", t)), text(md.get("title")), th)
        for tab in find_all(resp, "tvSecondaryNavSectionRenderer"):
            for tb in find_all(tab, "tileRenderer") + find_all(tab, "tabRenderer"):
                ep = tb.get("endpoint", tb.get("onSelectCommand", {}))
                cid = first_channel_id(ep)
                th = find_all(tb, "thumbnails")
                add(cid, text(tb.get("title")) or text(find_all(tb, "title")[0] if find_all(tb, "title") else ""),
                    th[0] if th else [])
        return out

    async def _subscription_list(self, tok: str) -> list[dict]:
        key = "subs:" + self.token_key(tok)
        cached = self.meta.get_fresh(key)
        if cached is not None:
            return cached
        chans: list[dict] = []
        attempts = [("browse", {"browseId": "FEchannels"}, WEB), ("guide", {}, WEB),
                    ("browse", {"browseId": "FEchannels"}, TV), ("browse", {"browseId": "FEsubscriptions"}, TV)]
        for ep, body, client in attempts:
            try:
                r = await self.it.call(ep, body, client=client, token=tok)
            except InnerTubeError as e:
                if e.status == 401:
                    raise
                log.info("subscriptions via %s/%s failed: %s", ep, client["clientName"], e.status)
                continue
            found = self._channels_from(r)
            # follow continuations of the channel list
            tok2, guard = continuation_items_token(r), 0
            while tok2 and guard < 10 and ep == "browse":
                guard += 1
                try:
                    r2 = await self.it.browse(continuation=tok2, client=client, token=tok)
                except InnerTubeError:
                    break
                more = self._channels_from(r2)
                if not more:
                    break
                found += [c for c in more if c["channel_id"] not in {f["channel_id"] for f in found}]
                tok2 = continuation_items_token(r2)
            log.info("subscriptions via %s/%s: %d channels", ep, client["clientName"], len(found))
            if found:
                chans = found
                break
        for c in chans:
            self.names.put(c["name"].strip().lower(), c["channel_id"])
        self.meta.put(key, chans)
        return chans

    async def subscriptions_list(self, request):
        user = request.match_info["user"]
        start, per = self.paging(request)
        chans: list[dict] = []
        if user == "default":
            tok = self.require_auth(request)
            chans = await self._subscription_list(tok)
        page = chans[start - 1:start - 1 + per]
        base = self.media_base(request)
        entries = [gdata.subscription_entry(dict(c, avatar=abs_url(http_avatar(c.get("avatar", "")), base))) for c in page]
        path, params = request.path, dict(request.query)
        more = len(chans) > start - 1 + per
        return self.xml(gdata.feed(entries, title="Subscriptions", self_url=gdata.page_url(path, params, start, per),
                                   start=start, per_page=per, total=len(chans),
                                   next_url=gdata.page_url(path, params, start + per, per) if more else None,
                                   prev_url=gdata.page_url(path, params, max(1, start - per), per) if start > 1 else None,
                                   feed_id="tag:youtube.com,2008:user:default:subscriptions", kind="subscription"))

    async def subscribe(self, request):
        tok = self.require_auth(request)
        body = await request.text()
        m = re.search(r"<yt:(?:username|channelId)[^>]*>([^<]+)<", body)
        cid = await self.resolve_channel(m.group(1)) if m else None
        if not cid:
            return self.xml_error(400, "InvalidEntryException", "unknown channel")
        await self.it.call("subscription/subscribe", {"channelIds": [cid]}, client=TV, token=tok)
        self.meta.pop("subs:" + self.token_key(tok), None)
        info = await self._channel_info(cid)
        info = dict(info, avatar=abs_url(info.get("avatar", ""), self.media_base(request)))
        return self.xml("<?xml version='1.0' encoding='UTF-8'?>" +
                        gdata.subscription_entry(info, root=True), status=201)

    async def unsubscribe(self, request):
        tok = self.require_auth(request)
        cid = await self.resolve_channel(request.match_info["sub"])
        if cid:
            await self.it.call("subscription/unsubscribe", {"channelIds": [cid]}, client=TV, token=tok)
        self.meta.pop("subs:" + self.token_key(tok), None)
        return web.Response(status=200)

    # ---- playlists
    async def playlists(self, request):
        user = request.match_info["user"]
        start, per = self.paging(request)
        tok = bearer(request)
        if user == "default":
            tok = self.require_auth(request)
            cid = (await self._account(tok)).get("channel_id")
        else:
            cid = await self.resolve_channel(user)
        items: list[dict] = []
        if cid:
            key = f"playlists:{cid}"
            items = self.meta.get_fresh(key)
            if items is None:
                items = []
                try:
                    r = await self.it.browse(cid, "EglwbGF5bGlzdHPyBgQKAkIA", token=tok if user == "default" else None)
                    for lk in find_all(r, "lockupViewModel"):
                        if lk.get("contentType") != "LOCKUP_CONTENT_TYPE_PLAYLIST":
                            continue
                        md = lk.get("metadata", {}).get("lockupMetadataViewModel", {})
                        count = 0
                        for k, v in walk(lk.get("contentImage", {})):
                            if k == "text" and isinstance(v, str) and re.search(r"\d+ video", v):
                                count = parse_count(v)
                        items.append({"id": lk.get("contentId"), "title": text(md.get("title")), "count": count,
                                      "thumb_video": first_video_in(lk), "channel_id": cid})
                    for pr in find_all(r, "gridPlaylistRenderer"):
                        items.append({"id": pr.get("playlistId"), "title": text(pr.get("title")),
                                      "count": parse_count(text(pr.get("videoCountShortText") or pr.get("videoCountText"))),
                                      "thumb_video": pr.get("navigationEndpoint", {}).get("watchEndpoint", {}).get("videoId", ""),
                                      "channel_id": cid})
                except InnerTubeError as e:
                    log.info("playlists for %s failed: %s", cid, e.status)
                self.meta.put(key, items)
        page = items[start - 1:start - 1 + per]
        path, params = request.path, dict(request.query)
        return self.xml(gdata.feed([gdata.playlist_entry(p) for p in page], title="Playlists",
                                   self_url=gdata.page_url(path, params, start, per), start=start, per_page=per,
                                   total=len(items),
                                   next_url=gdata.page_url(path, params, start + per, per) if len(items) > start - 1 + per else None,
                                   feed_id=f"tag:youtube.com,2008:user:{cid}:playlists", kind="playlistLink"))

    async def playlist_videos(self, request):
        plid = request.match_info["plid"]
        tok = bearer(request)
        key = f"VL{plid}:{self.token_key(tok)}"
        shorts = self.cfg.include_shorts

        async def first():
            r = await self.it.browse("VL" + plid, token=tok)
            return extract_videos(r, shorts), continuation_items_token(r)

        async def more(t):
            r = await self.it.browse(continuation=t, token=tok)
            return extract_videos(r, shorts), continuation_items_token(r)

        return await self.render_page(request, key, lambda: Pager(first, more), "Playlist",
                                      f"tag:youtube.com,2008:playlist:{plid}")

    # ---- users
    async def _channel_info(self, cid: str, tok: str | None = None) -> dict:
        key = f"chinfo:{cid}"
        info = self.meta.get_fresh(key)
        if info:
            return info
        info = {"channel_id": cid, "name": "", "description": "", "avatar": "", "subscribers": 0, "videos": 0}
        try:
            r = await self.it.browse(cid)
            md = r.get("metadata", {}).get("channelMetadataRenderer", {})
            info["name"] = md.get("title", "")
            info["description"] = md.get("description", "")
            th = md.get("avatar", {}).get("thumbnails", [])
            info["avatar"] = th[-1]["url"] if th else ""
            for k, v in walk(r.get("header", {})):
                if k == "content" and isinstance(v, str):
                    if "subscriber" in v and not info["subscribers"]:
                        info["subscribers"] = parse_count(v)
                    elif re.search(r"\bvideos?\b", v) and not info["videos"]:
                        info["videos"] = parse_count(v)
                if not info["avatar"] and k == "url" and isinstance(v, str) and "yt3." in v:
                    info["avatar"] = v
        except InnerTubeError as e:
            log.info("channel info %s failed: %s", cid, e.status)
        info["avatar"] = http_avatar(info["avatar"])
        if info["name"]:
            self.names.put(info["name"].strip().lower(), cid)
        self.meta.put(key, info)
        return info

    async def _account(self, tok: str) -> dict:
        key = self.token_key(tok)
        acc = self.accounts.get_fresh(key)
        if acc:
            return acc
        acc = {"name": "", "channel_id": "", "username": "", "avatar": ""}
        for client in (TV, WEB):
            try:
                r = await self.it.call("account/accounts_list", {}, client=client, token=tok)
            except InnerTubeError as e:
                if e.status == 401:
                    raise
                continue
            for ai in find_all(r, "accountItem"):
                if ai.get("isSelected", True):
                    acc["name"] = text(ai.get("accountName"))
                    acc["username"] = text(ai.get("channelHandle")) or acc["name"]
                    th = ai.get("accountPhoto", {}).get("thumbnails", [])
                    acc["avatar"] = th[-1]["url"] if th else ""
                    acc["channel_id"] = first_channel_id(ai)
                    break
            if not acc["channel_id"]:
                acc["channel_id"] = first_channel_id(r)
            if acc["name"]:
                break
        if not acc["channel_id"] and acc["username"].startswith("@"):
            acc["channel_id"] = await self.resolve_channel(acc["username"]) or ""
        acc["avatar"] = http_avatar(acc["avatar"])
        if acc["name"] and acc["channel_id"]:
            self.names.put(acc["name"].strip().lower(), acc["channel_id"])
            self.names.put(acc["username"].strip().lower(), acc["channel_id"])
        self.accounts.put(key, acc)
        return acc

    async def profile(self, request):
        user = request.match_info["user"]
        if user == "default":
            tok = self.require_auth(request)
            acc = dict(await self._account(tok))
            if acc.get("channel_id"):
                info = await self._channel_info(acc["channel_id"])
                for k, v in info.items():
                    if v and not acc.get(k):
                        acc[k] = v
                acc.setdefault("subscribers", info.get("subscribers", 0))
                acc.setdefault("videos", info.get("videos", 0))
                acc.setdefault("description", info.get("description", ""))
            acc["avatar"] = abs_url(acc.get("avatar", ""), self.media_base(request))
            return self.xml(gdata.profile_entry(acc))
        cid = await self.resolve_channel(user) or user
        info = dict(await self._channel_info(cid))
        info["name"] = info.get("name") or user
        info["avatar"] = abs_url(info.get("avatar", ""), self.media_base(request))
        return self.xml(gdata.profile_entry(info))

    async def resolve_channel(self, user: str) -> str | None:
        user = user.strip()
        if re.fullmatch(r"UC[A-Za-z0-9_-]{22}", user):
            return user
        if re.fullmatch(r"[A-Za-z0-9_-]{22}", user):  # yt:userId = channel id without "UC"
            return "UC" + user
        cached = self.names.get_fresh(user.lower())
        if cached:
            return cached
        candidates = []
        if user.startswith("@"):
            candidates.append(f"https://www.youtube.com/{user}")
        elif " " not in user:
            candidates += [f"https://www.youtube.com/@{user}", f"https://www.youtube.com/user/{user}",
                           f"https://www.youtube.com/c/{user}"]
        for url in candidates:
            try:
                r = await self.it.call("navigation/resolve_url", {"url": url})
                cid = r.get("endpoint", {}).get("browseEndpoint", {}).get("browseId", "")
                if cid.startswith("UC"):
                    self.names.put(user.lower(), cid)
                    return cid
            except InnerTubeError:
                continue
        try:  # last resort: channel search by display name
            r = await self.it.search(user, "EgIQAg==")
            for ch in find_all(r, "channelRenderer"):
                cid = ch.get("channelId")
                if cid:
                    self.names.put(user.lower(), cid)
                    return cid
        except InnerTubeError:
            pass
        return None

    async def uploads(self, request):
        user = request.match_info["user"]
        if user == "default":
            tok = self.require_auth(request)
            cid = (await self._account(tok)).get("channel_id")
        else:
            cid = await self.resolve_channel(user)
        if not cid:
            return self.xml_error(404, "ResourceNotFoundException", f"unknown user {user}")
        key = f"uploads:{cid}"
        shorts = self.cfg.include_shorts
        holder: dict = {}

        async def first():
            r = await self.it.browse(cid, UPLOADS_PARAMS)
            holder["name"] = r.get("metadata", {}).get("channelMetadataRenderer", {}).get("title", "")
            items = extract_videos(r, shorts)
            for v in items:
                v["author"] = v.get("author") or holder["name"]
                v["channel_id"] = v.get("channel_id") or cid
            return items, continuation_items_token(r)

        async def more(tok):
            r = await self.it.browse(continuation=tok)
            items = extract_videos(r, shorts)
            for v in items:
                v["author"] = v.get("author") or holder.get("name", "")
                v["channel_id"] = v.get("channel_id") or cid
            return items, continuation_items_token(r)

        return await self.render_page(request, key, lambda: Pager(first, more), "Uploads",
                                      f"tag:youtube.com,2008:user:{cid}:uploads")

    # ---- media
    async def video_stream(self, request):
        vid = request.match_info["vid"]
        itag = request.match_info["itag"]
        if not re.fullmatch(VIDEO_ID, vid):
            return web.Response(status=404)
        return await self.media.serve(request, vid, itag)

    async def avatar_proxy(self, request):
        path = request.match_info["path"]
        if ".." in path or not re.fullmatch(r"[A-Za-z0-9_\-/=.]+", path):
            return web.Response(status=404)
        key = "yt3:" + path
        cached = self.meta.get_fresh(key)
        if cached is None:
            async with self.session.get("https://yt3.ggpht.com/" + path) as r:
                cached = (r.status, await r.read(), r.headers.get("Content-Type", "image/jpeg"))
            if cached[0] == 200:
                self.meta.put(key, cached)
        status, data, ctype = cached
        return web.Response(body=data, status=status, content_type=ctype.split(";")[0],
                            headers={"Cache-Control": "max-age=86400"})

    async def thumbnail(self, request):
        vid = request.match_info["vid"]
        name = request.match_info["name"]
        if not re.fullmatch(VIDEO_ID, vid) or not re.fullmatch(r"[a-z0-9_]+\.jpg", name):
            return web.Response(status=404)
        async with self.session.get(f"https://i.ytimg.com/vi/{vid}/{name}") as r:
            if r.status != 200 and name != "hqdefault.jpg":
                async with self.session.get(f"https://i.ytimg.com/vi/{vid}/hqdefault.jpg") as r2:
                    data, status = await r2.read(), r2.status
            else:
                data, status = await r.read(), r.status
        return web.Response(body=data, status=status, content_type="image/jpeg",
                            headers={"Cache-Control": "max-age=86400"})


def http_avatar(url: str) -> str:
    """Avatar URL the Vita can load: plain-HTTP JPEG at 176 px.
    Custom avatars are served by yt3.ggpht.com over HTTP; auto-generated ones
    (/ytc/...) are HTTPS-only, so those go through this server ("/yt3/..." is
    made absolute with the server's base URL by abs_url())."""
    if not url:
        return ""
    if url.startswith("//"):
        url = "https:" + url
    url = re.sub(r"^https?://yt3\.(googleusercontent|ggpht)\.com", "http://yt3.ggpht.com", url)
    url = re.sub(r"=s\d+[^/]*$", "=s176-c-k-c0x00ffffff-no-rj", url)
    if "/ytc/" in url:
        return "/yt3" + url.split("yt3.ggpht.com", 1)[1]
    return url


def abs_url(url: str, base: str) -> str:
    return base + url if url.startswith("/") else url


def first_video_in(o) -> str:
    for k, v in walk(o):
        if k == "videoId" and isinstance(v, str) and len(v) == 11:
            return v
    return ""


def gdata_unescape(s: str) -> str:
    from xml.sax.saxutils import unescape
    return unescape(s, {"&quot;": '"', "&apos;": "'"})


def main(argv=None):
    cfg = Config.load(argv)
    logging.basicConfig(level=getattr(logging, cfg.log_level.upper(), logging.INFO),
                        format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    logging.getLogger("aiohttp.access").setLevel(logging.WARNING)
    app = App(cfg).build()
    log.info("YTRevive listening on %s:%s (720p %s)", cfg.host, cfg.port, "on" if cfg.hd else "off")
    web.run_app(app, host=cfg.host, port=cfg.port, access_log=None, print=None)
