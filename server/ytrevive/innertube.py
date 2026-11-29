"""Minimal async InnerTube (youtubei/v1) client plus a renderer-agnostic video extractor.

Unauthenticated calls use the WEB client. Calls made on behalf of a signed-in
user use the TVHTML5 client with the OAuth bearer token obtained through the
TV device-code flow, which is the combination Google still accepts.
"""
from __future__ import annotations

import asyncio
import datetime as dt
import json
import logging
import re
from typing import Any, Iterable

import aiohttp

log = logging.getLogger("ytrevive.innertube")

API = "https://www.youtube.com/youtubei/v1/"

WEB = {"clientName": "WEB", "clientVersion": "2.20251120.01.00"}
WEB_UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
          "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36")
TV = {"clientName": "TVHTML5", "clientVersion": "7.20251120.10.00"}
TV_UA = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version"


class InnerTubeError(Exception):
    def __init__(self, status: int, body: str = ""):
        super().__init__(f"InnerTube HTTP {status}: {body[:200]}")
        self.status = status
        self.body = body


class InnerTube:
    def __init__(self, session: aiohttp.ClientSession, hl: str = "en", gl: str = "US"):
        self.session = session
        self.hl = hl
        self.gl = gl

    async def call(self, endpoint: str, body: dict, *, client: dict | None = None,
                   token: str | None = None, gl: str | None = None, hl: str | None = None) -> dict:
        client = dict(client or WEB)
        client.setdefault("hl", hl or self.hl)
        client.setdefault("gl", (gl or self.gl).upper())
        payload = {"context": {"client": client}}
        payload.update(body)
        is_tv = client["clientName"].startswith("TVHTML5")
        headers = {
            "Content-Type": "application/json",
            "User-Agent": TV_UA if is_tv else WEB_UA,
            "X-Youtube-Client-Name": "7" if is_tv else "1",
            "X-Youtube-Client-Version": client["clientVersion"],
            "Origin": "https://www.youtube.com",
        }
        if token:
            headers["Authorization"] = f"Bearer {token}"
        url = f"{API}{endpoint}?prettyPrint=false"
        async with self.session.post(url, data=json.dumps(payload), headers=headers,
                                     timeout=aiohttp.ClientTimeout(total=25)) as r:
            text = await r.text()
            if r.status != 200:
                raise InnerTubeError(r.status, text)
            return json.loads(text)

    # convenience wrappers --------------------------------------------------
    async def search(self, query: str, params: str | None = None, **kw) -> dict:
        body = {"query": query}
        if params:
            body["params"] = params
        return await self.call("search", body, **kw)

    async def browse(self, browse_id: str | None = None, params: str | None = None,
                     continuation: str | None = None, **kw) -> dict:
        body: dict[str, Any] = {}
        if continuation:
            body["continuation"] = continuation
        else:
            body["browseId"] = browse_id
            if params:
                body["params"] = params
        return await self.call("browse", body, **kw)

    async def next(self, video_id: str | None = None, continuation: str | None = None, **kw) -> dict:
        body = {"continuation": continuation} if continuation else {"videoId": video_id}
        return await self.call("next", body, **kw)

    async def player(self, video_id: str, **kw) -> dict:
        return await self.call("player", {"videoId": video_id,
                                          "contentCheckOk": True, "racyCheckOk": True}, **kw)


# ---------------------------------------------------------------------------
# generic helpers
# ---------------------------------------------------------------------------

def walk(obj: Any) -> Iterable[tuple[str, Any]]:
    """Yields (key, value) for every dict entry in a nested JSON structure."""
    stack = [obj]
    while stack:
        o = stack.pop()
        if isinstance(o, dict):
            for k, v in o.items():
                yield k, v
                if isinstance(v, (dict, list)):
                    stack.append(v)
        elif isinstance(o, list):
            stack.extend(reversed(o))


def find_all(obj: Any, key: str) -> list:
    out = []

    def rec(o):
        if isinstance(o, dict):
            for k, v in o.items():
                if k == key:
                    out.append(v)
                rec(v)
        elif isinstance(o, list):
            for v in o:
                rec(v)
    rec(obj)
    return out


def text(o: Any) -> str:
    if o is None:
        return ""
    if isinstance(o, str):
        return o
    if isinstance(o, dict):
        if "simpleText" in o:
            return o["simpleText"]
        if "runs" in o:
            return "".join(r.get("text", "") for r in o["runs"])
        if "content" in o and isinstance(o["content"], str):
            return o["content"]
    return ""


def first_channel_id(o: Any) -> str:
    for k, v in walk(o):
        if k == "browseId" and isinstance(v, str) and v.startswith("UC"):
            return v
    return ""


_NUM_RE = re.compile(r"([\d.,]+)\s*([KMBkmb]|thousand|million|billion)?")


def parse_count(s: str) -> int:
    """'1,842,326,797 views' / '1.8B views' / '269K views' / 'No views' -> int"""
    if not s:
        return 0
    m = _NUM_RE.search(s.replace(" ", " "))
    if not m:
        return 0
    num = m.group(1)
    mult = (m.group(2) or "").lower()
    factor = {"k": 1e3, "thousand": 1e3, "m": 1e6, "million": 1e6, "b": 1e9, "billion": 1e9}.get(mult, 1)
    if factor == 1:
        return int(re.sub(r"[^\d]", "", num) or 0)
    try:
        return int(float(num.replace(",", "")) * factor)
    except ValueError:
        return 0


def parse_duration(s: str) -> int:
    """'1:02:03' -> 3723 ; '4:04' -> 244"""
    if not s:
        return 0
    parts = re.findall(r"\d+", s)
    if not parts or ":" not in s:
        return 0
    secs = 0
    for p in parts[-3:]:
        secs = secs * 60 + int(p)
    return secs


_AGO_RE = re.compile(r"(\d+)\s*(second|sec|s|minute|min|hour|hr|h|day|d|week|wk|w|month|mo|year|yr|y)s?\b", re.I)


def parse_ago(s: str, now: dt.datetime | None = None) -> dt.datetime | None:
    """'3 days ago' / '16y ago' / 'Streamed 2 weeks ago' -> approx datetime"""
    if not s:
        return None
    now = now or dt.datetime.now(dt.timezone.utc)
    m = _AGO_RE.search(s)
    if not m:
        return None
    n = int(m.group(1))
    u = m.group(2).lower()
    if u.startswith(("se", "s")) and not u.startswith("mo"):
        d = dt.timedelta(seconds=n)
    elif u.startswith("mi"):
        d = dt.timedelta(minutes=n)
    elif u.startswith("h"):
        d = dt.timedelta(hours=n)
    elif u.startswith("d"):
        d = dt.timedelta(days=n)
    elif u.startswith("w"):
        d = dt.timedelta(weeks=n)
    elif u.startswith("mo"):
        d = dt.timedelta(days=30 * n)
    else:
        d = dt.timedelta(days=365 * n)
    return now - d


# ---------------------------------------------------------------------------
# video extraction from any of the renderer families YouTube currently uses
# ---------------------------------------------------------------------------

def _from_video_renderer(r: dict) -> dict | None:
    vid = r.get("videoId")
    if not vid:
        return None
    owner = r.get("ownerText") or r.get("shortBylineText") or r.get("longBylineText") or {}
    length = text(r.get("lengthText"))
    if not length:
        for ov in r.get("thumbnailOverlays", []):
            t = ov.get("thumbnailOverlayTimeStatusRenderer")
            if t:
                length = text(t.get("text"))
    desc = text(r.get("descriptionSnippet"))
    if not desc:
        for s in r.get("detailedMetadataSnippets", []):
            desc = text(s.get("snippetText"))
            if desc:
                break
    views = text(r.get("viewCountText")) or text(r.get("shortViewCountText"))
    return {
        "id": vid,
        "title": text(r.get("title")) or text(r.get("headline")),
        "author": text(owner),
        "channel_id": first_channel_id(owner) or first_channel_id(r.get("channelThumbnailSupportedRenderers")),
        "duration": parse_duration(length),
        "views": parse_count(views),
        "published": parse_ago(text(r.get("publishedTimeText"))),
        "description": desc,
        "live": "LIVE" in json.dumps(r.get("badges", [])),
    }


def _from_lockup(r: dict) -> dict | None:
    if r.get("contentType") not in ("LOCKUP_CONTENT_TYPE_VIDEO", None):
        return None
    vid = r.get("contentId")
    if not vid or len(vid) != 11:
        return None
    md = r.get("metadata", {}).get("lockupMetadataViewModel", {})
    title = text(md.get("title"))
    rows = md.get("metadata", {}).get("contentMetadataViewModel", {}).get("metadataRows", [])
    parts = [text(p.get("text")) for row in rows for p in row.get("metadataParts", [])]
    author = parts[0] if parts and not re.search(r"view|watching|ago", parts[0], re.I) else ""
    views = next((p for p in parts if re.search(r"view|watching", p, re.I)), "")
    if not views and len(parts) > 1:
        views = parts[1]
    published = next((p for p in parts if re.search(r"ago", p, re.I)), "")
    length = ""
    for k, v in walk(r.get("contentImage", {})):
        if k == "thumbnailBadgeViewModel" and isinstance(v, dict):
            t = v.get("text", "")
            if re.match(r"^\d+(:\d+)+$", t):
                length = t
                break
    return {
        "id": vid,
        "title": title,
        "author": author,
        "channel_id": first_channel_id(md),
        "duration": parse_duration(length),
        "views": parse_count(views),
        "published": parse_ago(published),
        "description": "",
        "live": "LIVE" in json.dumps(r.get("contentImage", {}))[:20000] and not length,
    }


def _from_tile(r: dict) -> dict | None:
    if r.get("contentType") != "TILE_CONTENT_TYPE_VIDEO":
        return None
    vid = r.get("contentId")
    if not vid:
        return None
    md = r.get("metadata", {}).get("tileMetadataRenderer", {})
    lines = []
    for ln in md.get("lines", []):
        for it in ln.get("lineRenderer", {}).get("items", []):
            t = text(it.get("lineItemRenderer", {}).get("text"))
            if t and t.strip() not in ("•", "·"):
                lines.append(t)
    length = ""
    for ov in r.get("header", {}).get("tileHeaderRenderer", {}).get("thumbnailOverlays", []):
        t = ov.get("thumbnailOverlayTimeStatusRenderer")
        if t:
            length = text(t.get("text"))
    views = next((l for l in lines if re.search(r"view|watching", l, re.I)), "")
    published = next((l for l in lines if re.search(r"ago", l, re.I)), "")
    return {
        "id": vid,
        "title": text(md.get("title")),
        "author": lines[0] if lines else "",
        "channel_id": first_channel_id(md),
        "duration": parse_duration(length),
        "views": parse_count(views),
        "published": parse_ago(published),
        "description": "",
        "live": False,
    }


def _from_reel(r: dict) -> dict | None:
    vid = r.get("videoId")
    if not vid:
        ep = r.get("onTap", {}).get("innertubeCommand", {}).get("reelWatchEndpoint", {})
        vid = ep.get("videoId")
    if not vid:
        return None
    title = text(r.get("headline")) or text(r.get("overlayMetadata", {}).get("primaryText"))
    views = text(r.get("viewCountText")) or text(r.get("overlayMetadata", {}).get("secondaryText"))
    return {"id": vid, "title": title, "author": "", "channel_id": "", "duration": 0,
            "views": parse_count(views), "published": None, "description": "", "live": False,
            "short": True}


EXTRACTORS = {
    "videoRenderer": _from_video_renderer,
    "compactVideoRenderer": _from_video_renderer,
    "gridVideoRenderer": _from_video_renderer,
    "playlistVideoRenderer": _from_video_renderer,
    "playlistPanelVideoRenderer": _from_video_renderer,
    "videoWithContextRenderer": _from_video_renderer,
    "lockupViewModel": _from_lockup,
    "tileRenderer": _from_tile,
    "reelItemRenderer": _from_reel,
    "shortsLockupViewModel": _from_reel,
}


def extract_videos(data: Any, include_shorts: bool = False) -> list[dict]:
    out: list[dict] = []
    seen: set[str] = set()

    def rec(o):
        if isinstance(o, dict):
            for k, v in o.items():
                fn = EXTRACTORS.get(k)
                if fn and isinstance(v, dict):
                    try:
                        item = fn(v)
                    except Exception:  # pragma: no cover - defensive
                        log.exception("extractor %s failed", k)
                        item = None
                    if item and item["id"] not in seen and (include_shorts or not item.get("short")):
                        seen.add(item["id"])
                        out.append(item)
                    continue  # do not descend into a matched renderer
                if isinstance(v, (dict, list)):
                    rec(v)
        elif isinstance(o, list):
            for v in o:
                rec(v)
    rec(data)
    return out


def find_continuation(data: Any) -> str | None:
    """Last continuation token in a response (the one that loads more items)."""
    token = None
    for k, v in walk(data):
        if k == "continuationCommand" and isinstance(v, dict) and v.get("token"):
            token = v["token"]
        elif k == "nextContinuationData" and isinstance(v, dict) and v.get("continuation"):
            token = v["continuation"]
    return token


def video_from_player(p: dict) -> dict | None:
    vd = p.get("videoDetails")
    if not vd or not vd.get("videoId"):
        return None
    mf = p.get("microformat", {}).get("playerMicroformatRenderer", {})
    pub = None
    for key in ("publishDate", "uploadDate"):
        if mf.get(key):
            try:
                pub = dt.datetime.fromisoformat(mf[key])
                if pub.tzinfo is None:
                    pub = pub.replace(tzinfo=dt.timezone.utc)
                break
            except ValueError:
                pass
    return {
        "id": vd["videoId"],
        "title": vd.get("title", ""),
        "author": vd.get("author", ""),
        "channel_id": vd.get("channelId", ""),
        "duration": int(vd.get("lengthSeconds") or 0),
        "views": int(vd.get("viewCount") or 0),
        "published": pub,
        "description": vd.get("shortDescription", ""),
        "category": mf.get("category", ""),
        "keywords": vd.get("keywords", []),
        "live": bool(vd.get("isLiveContent") and vd.get("isLive")),
    }


_DATE_RE = re.compile(r"([A-Z][a-z]{2,8})\.? (\d{1,2}), (\d{4})")
_MONTHS = {m: i + 1 for i, m in enumerate(["jan", "feb", "mar", "apr", "may", "jun",
                                           "jul", "aug", "sep", "oct", "nov", "dec"])}


def parse_date_text(s: str) -> dt.datetime | None:
    """'Jan 6, 2025' / 'Premiered Mar 3, 2024' / 'Streamed live on ...' -> datetime"""
    m = _DATE_RE.search(s or "")
    if m and m.group(1)[:3].lower() in _MONTHS:
        return dt.datetime(int(m.group(3)), _MONTHS[m.group(1)[:3].lower()], int(m.group(2)), tzinfo=dt.timezone.utc)
    return parse_ago(s)


def video_from_next(n: dict, video_id: str) -> dict | None:
    """Metadata from a /next response (works when /player is behind a bot check)."""
    vpi = (find_all(n, "videoPrimaryInfoRenderer") or [{}])[0]
    vsi = (find_all(n, "videoSecondaryInfoRenderer") or [{}])[0]
    title = text(vpi.get("title"))
    if not title:
        return None
    vc = vpi.get("viewCount", {}).get("videoViewCountRenderer", {})
    views = parse_count(text(vc.get("viewCount"))) or int(vc.get("originalViewCount") or 0)
    owner = vsi.get("owner", {}).get("videoOwnerRenderer", {})
    desc = text(vsi.get("attributedDescription")) or text(vsi.get("description"))
    likes = 0
    for lb in find_all(vpi, "likeButtonViewModel"):
        t = lb.get("toggleButtonViewModel", {}).get("toggleButtonViewModel", {}) \
              .get("defaultButtonViewModel", {}).get("buttonViewModel", {}).get("title", "")
        likes = parse_count(t)
        break
    return {
        "id": video_id,
        "title": title,
        "author": text(owner.get("title")),
        "channel_id": first_channel_id(owner),
        "views": views,
        "published": parse_date_text(text(vpi.get("dateText"))),
        "description": desc,
        "likes_hint": likes,
        "live": bool(vc.get("isLive")),
    }


async def gather_limited(coros, limit: int = 8):
    sem = asyncio.Semaphore(limit)

    async def run(c):
        async with sem:
            return await c
    return await asyncio.gather(*(run(c) for c in coros), return_exceptions=True)
