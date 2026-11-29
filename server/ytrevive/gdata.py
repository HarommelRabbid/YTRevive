"""GData v2 Atom builders.

Shaped after what the app's parser (FUN_8127505c and helpers) reads:
  feed:   openSearch:total_results / start_index / items_per_page (the app asks
          for these underscore names; the real camelCase ones are emitted too),
          link rel=next/prev type=application/atom+xml
  entry:  yt:favoriteId, yt:videoid, published, updated, title, content,
          yt:statistics@viewCount, yt:rating@numLikes/numDislikes,
          gd:rating@average/numRaters, author/name + author/uri,
          link rel=edit, media:group/media:thumbnail@url (one ending in
          /default.jpg), media:group/media:content@url/@type/@duration,
          media:description
Each media:content URL carries "itag=NN&" and "type=video/mp4;" because the app
double-URL-decodes it and pulls those two values out (FUN_8127d9c8/8127da6e).
"""
from __future__ import annotations

import datetime as dt
import hashlib
import re
from urllib.parse import urlencode, quote
from xml.sax.saxutils import escape, quoteattr

GDATA = "http://gdata.youtube.com"

NS = ("xmlns='http://www.w3.org/2005/Atom' "
      "xmlns:media='http://search.yahoo.com/mrss/' "
      "xmlns:openSearch='http://a9.com/-/spec/opensearch/1.1/' "
      "xmlns:gd='http://schemas.google.com/g/2005' "
      "xmlns:yt='http://gdata.youtube.com/schemas/2007' "
      "xmlns:batch='http://schemas.google.com/gdata/batch'")

_BAD_XML = re.compile("[\x00-\x08\x0b\x0c\x0e-\x1f￾￿]")
_EPOCH = dt.datetime(2005, 4, 23, tzinfo=dt.timezone.utc)


def x(s) -> str:
    return escape(_BAD_XML.sub("", str(s or "")))


def a(s) -> str:
    return quoteattr(_BAD_XML.sub("", str(s or "")))


def iso(d: dt.datetime | None) -> str:
    if d is None:
        d = _EPOCH
    if d.tzinfo is None:
        d = d.replace(tzinfo=dt.timezone.utc)
    return d.astimezone(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.000Z")


def now_iso() -> str:
    return iso(dt.datetime.now(dt.timezone.utc))


def etag(*parts) -> str:
    return "W/&quot;" + hashlib.md5("|".join(map(str, parts)).encode()).hexdigest()[:12] + ".&quot;"


def media_url(media_base: str, vid: str, itag: int) -> str:
    # "&" must follow the itag value and "type=video/" must end with ";" (encoded),
    # otherwise the app drops the stream.
    return f"{media_base}/vp/{vid}/{itag}?itag={itag}&type=video%2Fmp4%3B"


def thumb_url(cfg, media_base: str, vid: str, name: str) -> str:
    if cfg.proxy_thumbnails:
        return f"{media_base}/vi/{vid}/{name}.jpg"
    return f"http://i.ytimg.com/vi/{vid}/{name}.jpg"


def user_uri(channel_id: str) -> str:
    return f"{GDATA}/feeds/api/users/{channel_id or 'unknown'}"


def video_entry(v: dict, cfg, media_base: str, *, root: bool = False,
                favorite_id: str | None = None, batch_status: tuple | None = None,
                batch_id: str | None = None) -> str:
    vid = v["id"]
    title = v.get("title") or "(untitled)"
    pub = iso(v.get("published"))
    dur = int(v.get("duration") or 0)
    views = int(v.get("views") or 0)
    likes = int(v.get("likes") or 0)
    dislikes = int(v.get("dislikes") or 0)
    raters = likes + dislikes
    average = round(1 + 4 * likes / raters, 6) if raters else 0
    author = v.get("author") or "YouTube"
    cid = v.get("channel_id") or ""
    desc = v.get("description") or ""
    category = v.get("category") or "Entertainment"
    live = bool(v.get("live"))

    ns = f" {NS}" if root else ""
    out = [f"<entry{ns} gd:etag='{etag(vid, views, likes)}'>"]
    if favorite_id:
        out.append(f"<id>tag:youtube.com,2008:favorite:{x(favorite_id)}</id>")
    else:
        out.append(f"<id>tag:youtube.com,2008:video:{x(vid)}</id>")
    if batch_id is not None:
        out.append(f"<batch:id>{x(batch_id)}</batch:id>")
    if batch_status:
        out.append(f"<batch:status code='{batch_status[0]}' reason={a(batch_status[1])}/>")
        out.append("<batch:operation type='query'/>")
    out.append(f"<published>{pub}</published><updated>{pub}</updated>")
    if favorite_id:
        out.append(f"<yt:favoriteId>{x(favorite_id)}</yt:favoriteId>")
    out.append("<category scheme='http://schemas.google.com/g/2005#kind' "
               "term='http://gdata.youtube.com/schemas/2007#video'/>")
    out.append(f"<category scheme='http://gdata.youtube.com/schemas/2007/categories.cat' "
               f"term={a(category)} label={a(category)}/>")
    out.append(f"<title>{x(title)}</title>")
    out.append(f"<content type='application/x-shockwave-flash' "
               f"src='http://www.youtube.com/v/{x(vid)}?version=3&amp;f=videos&amp;app=youtube_gdata'/>")
    out.append(f"<link rel='alternate' type='text/html' href='http://www.youtube.com/watch?v={x(vid)}&amp;feature=youtube_gdata'/>")
    out.append(f"<link rel='http://gdata.youtube.com/schemas/2007#video.related' type='application/atom+xml' "
               f"href='{GDATA}/feeds/api/videos/{x(vid)}/related?v=2'/>")
    out.append(f"<link rel='http://gdata.youtube.com/schemas/2007#mobile' type='text/html' href='http://m.youtube.com/details?v={x(vid)}'/>")
    out.append(f"<link rel='http://gdata.youtube.com/schemas/2007#uploader' type='application/atom+xml' href='{x(user_uri(cid))}?v=2'/>")
    if favorite_id:
        out.append(f"<link rel='edit' type='application/atom+xml' href='{GDATA}/feeds/api/users/default/favorites/{x(favorite_id)}?v=2'/>")
        out.append(f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/users/default/favorites/{x(favorite_id)}?v=2'/>")
    else:
        out.append(f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/videos/{x(vid)}?v=2'/>")
    out.append(f"<author><name>{x(author)}</name><uri>{x(user_uri(cid))}</uri><yt:userId>{x(cid[2:] if cid.startswith('UC') else cid)}</yt:userId></author>")
    out.append("<yt:accessControl action='comment' permission='allowed'/>"
               "<yt:accessControl action='commentVote' permission='allowed'/>"
               "<yt:accessControl action='rate' permission='allowed'/>"
               "<yt:accessControl action='embed' permission='allowed'/>"
               "<yt:accessControl action='list' permission='allowed'/>"
               "<yt:accessControl action='syndicate' permission='allowed'/>")
    out.append(f"<gd:comments><gd:feedLink rel='http://gdata.youtube.com/schemas/2007#comments' "
               f"href='{GDATA}/feeds/api/videos/{x(vid)}/comments?v=2' countHint='{int(v.get('comment_count') or 0)}'/></gd:comments>")

    out.append("<media:group>")
    out.append(f"<media:category label={a(category)} scheme='http://gdata.youtube.com/schemas/2007/categories.cat'>{x(category)}</media:category>")
    if not live:
        itags = [18]
        if cfg.hd and (cfg.hd_max_duration <= 0 or dur <= cfg.hd_max_duration):
            itags.append(22)
        for i, itag in enumerate(itags):
            default = "true" if (itag == 18) else "false"
            out.append(f"<media:content url={a(media_url(media_base, vid, itag))} type='video/mp4' medium='video' "
                       f"isDefault='{default}' expression='full' duration='{dur}' yt:format='{3 if itag == 18 else 8}'/>")
    out.append(f"<media:credit role='uploader' scheme='urn:youtube' yt:display={a(author)}>{x(cid)}</media:credit>")
    out.append(f"<media:description type='plain'>{x(desc)}</media:description>")
    kw = ", ".join(v.get("keywords") or [])
    out.append(f"<media:keywords>{x(kw)}</media:keywords>")
    out.append("<media:license type='text/html' href='http://www.youtube.com/t/terms'>youtube</media:license>")
    out.append(f"<media:player url='http://www.youtube.com/watch?v={x(vid)}&amp;feature=youtube_gdata_player'/>")
    for name, w, h in (("default", 120, 90), ("mqdefault", 320, 180), ("hqdefault", 480, 360), ("sddefault", 640, 480)):
        out.append(f"<media:thumbnail url={a(thumb_url(cfg, media_base, vid, name))} height='{h}' width='{w}' yt:name='{name}'/>")
    out.append(f"<media:title type='plain'>{x(title)}</media:title>")
    out.append(f"<yt:duration seconds='{dur}'/>")
    out.append(f"<yt:uploaded>{pub}</yt:uploaded><yt:uploaderId>{x(cid)}</yt:uploaderId>")
    out.append(f"<yt:videoid>{x(vid)}</yt:videoid>")
    out.append("</media:group>")

    if raters:
        out.append(f"<gd:rating average='{average}' max='5' min='1' numRaters='{raters}' rel='http://schemas.google.com/g/2005#overall'/>")
    out.append(f"<yt:statistics favoriteCount='0' viewCount='{views}'/>")
    out.append(f"<yt:rating numDislikes='{dislikes}' numLikes='{likes}'/>")
    out.append("</entry>")
    return "".join(out)


def comment_entry(c: dict, video_id: str) -> str:
    cid = c.get("channel_id") or ""
    body = c.get("text") or ""
    title = body.splitlines()[0][:40] if body else ""
    pub = iso(c.get("published"))
    return ("<entry>"
            f"<id>tag:youtube.com,2008:video:{x(video_id)}:comment:{x(c.get('id'))}</id>"
            f"<published>{pub}</published><updated>{pub}</updated>"
            "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#comment'/>"
            f"<title>{x(title)}</title>"
            f"<content>{x(body)}</content>"
            f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/videos/{x(video_id)}/comments/{x(c.get('id'))}?v=2'/>"
            f"<author><name>{x(c.get('author') or 'YouTube user')}</name><uri>{x(user_uri(cid))}</uri>"
            f"<yt:userId>{x(cid[2:] if cid.startswith('UC') else cid)}</yt:userId></author>"
            f"<yt:channelId>{x(cid)}</yt:channelId>"
            f"<yt:replyCount>{int(c.get('replies') or 0)}</yt:replyCount>"
            f"<yt:statistics viewCount='0' likeCount='{int(c.get('likes') or 0)}'/>"
            "</entry>")


def feed(entries: list[str], *, title: str, self_url: str, start: int, per_page: int,
         total: int, next_url: str | None = None, prev_url: str | None = None,
         feed_id: str = "tag:youtube.com,2008:videos", kind: str = "video") -> str:
    head = [
        "<?xml version='1.0' encoding='UTF-8'?>",
        f"<feed {NS} gd:etag='{etag(self_url, start, len(entries))}'>",
        f"<id>{x(feed_id)}</id>",
        f"<updated>{now_iso()}</updated>",
        f"<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#{kind}'/>",
        f"<title>{x(title)}</title>",
        "<logo>http://www.gstatic.com/youtube/img/logo.png</logo>",
        f"<link rel='alternate' type='text/html' href='http://www.youtube.com'/>",
        f"<link rel='http://schemas.google.com/g/2005#feed' type='application/atom+xml' href={a(self_url)}/>",
        f"<link rel='self' type='application/atom+xml' href={a(self_url)}/>",
    ]
    if prev_url:
        head.append(f"<link rel='previous' type='application/atom+xml' href={a(prev_url)}/>")
        head.append(f"<link rel='prev' type='application/atom+xml' href={a(prev_url)}/>")
    if next_url:
        head.append(f"<link rel='next' type='application/atom+xml' href={a(next_url)}/>")
    head += [
        "<author><name>YouTube</name><uri>http://www.youtube.com/</uri></author>",
        "<generator version='2.1' uri='http://gdata.youtube.com'>YouTube data API</generator>",
        f"<openSearch:totalResults>{total}</openSearch:totalResults>",
        f"<openSearch:startIndex>{start}</openSearch:startIndex>",
        f"<openSearch:itemsPerPage>{per_page}</openSearch:itemsPerPage>",
        f"<openSearch:total_results>{total}</openSearch:total_results>",
        f"<openSearch:start_index>{start}</openSearch:start_index>",
        f"<openSearch:items_per_page>{per_page}</openSearch:items_per_page>",
    ]
    return "".join(head) + "".join(entries) + "</feed>"


def batch_feed(entries: list[str]) -> str:
    return ("<?xml version='1.0' encoding='UTF-8'?>"
            f"<feed {NS}><id>tag:youtube.com,2008:batch</id><updated>{now_iso()}</updated>"
            "<title>Batch results</title>" + "".join(entries) + "</feed>")


def batch_status_entry(entry_id: str, code: int = 200, reason: str = "Success", op: str = "delete") -> str:
    return (f"<entry><id>{x(entry_id)}</id><updated>{now_iso()}</updated>"
            f"<batch:operation type='{op}'/><batch:status code='{code}' reason={a(reason)}/>"
            "<title>Batch result</title></entry>")


def _uid(cid: str) -> str:
    return cid[2:] if cid.startswith("UC") else cid


def profile_entry(user: dict) -> str:
    name = user.get("name") or "YouTube user"
    cid = user.get("channel_id") or ""
    uid = _uid(cid)
    desc = user.get("description") or ""
    subs = int(user.get("subscribers") or 0)
    videos = int(user.get("videos") or 0)
    avatar = user.get("avatar") or ""
    now = now_iso()
    return ("<?xml version='1.0' encoding='UTF-8'?>"
            f"<entry {NS}>"
            f"<id>tag:youtube.com,2008:user:{x(uid)}</id>"
            f"<published>{now}</published><updated>{now}</updated>"
            "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#userProfile'/>"
            f"<category scheme='http://gdata.youtube.com/schemas/2007/channeltypes.cat' term='STANDARD'/>"
            f"<title>{x(name)}</title>"
            f"<summary>{x(desc)}</summary>"
            f"<content type='text'>{x(desc)}</content>"
            f"<link rel='alternate' type='text/html' href='http://www.youtube.com/channel/{x(cid)}'/>"
            f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/users/{x(uid)}?v=2'/>"
            f"<author><name>{x(name)}</name><uri>{x(user_uri(uid))}</uri><yt:userId>{x(uid)}</yt:userId></author>"
            f"<yt:channelId>{x(cid)}</yt:channelId>"
            f"<yt:description>{x(desc)}</yt:description>"
            f"<yt:aboutMe>{x(desc)}</yt:aboutMe>"
            f"<gd:feedLink rel='http://gdata.youtube.com/schemas/2007#user.uploads' href='{GDATA}/feeds/api/users/{x(uid)}/uploads?v=2' countHint='{videos}'/>"
            f"<gd:feedLink rel='http://gdata.youtube.com/schemas/2007#user.playlists' href='{GDATA}/feeds/api/users/{x(uid)}/playlists?v=2'/>"
            f"<gd:feedLink rel='http://gdata.youtube.com/schemas/2007#user.subscriptions' href='{GDATA}/feeds/api/users/{x(uid)}/subscriptions?v=2'/>"
            f"<yt:googlePlusUserId/><yt:location/>"
            f"<yt:statistics lastWebAccess='{now}' subscriberCount='{subs}' videoWatchCount='0' viewCount='0' totalUploadViews='0'/>"
            f"<media:thumbnail url={a(avatar)}/>"
            f"<yt:username display={a(name)}>{x(uid)}</yt:username>"
            "</entry>")


def subscription_entry(c: dict, root: bool = False) -> str:
    cid = c.get("channel_id") or ""
    uid = _uid(cid)
    name = c.get("name") or uid
    now = now_iso()
    ns = f" {NS}" if root else ""
    return (f"<entry{ns}>"
            f"<id>tag:youtube.com,2008:user:default:subscription:{x(cid)}</id>"
            f"<published>{now}</published><updated>{now}</updated>"
            "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#subscription'/>"
            "<category scheme='http://gdata.youtube.com/schemas/2007/subscriptiontypes.cat' term='channel'/>"
            f"<title>Activity of: {x(name)}</title>"
            f"<content type='application/atom+xml;type=feed' src='{GDATA}/feeds/api/users/{x(uid)}/uploads?v=2'/>"
            f"<link rel='related' type='application/atom+xml' href='{GDATA}/feeds/api/users/{x(uid)}?v=2'/>"
            f"<link rel='alternate' type='text/html' href='http://www.youtube.com/channel/{x(cid)}'/>"
            f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/users/default/subscriptions/{x(cid)}?v=2'/>"
            f"<link rel='edit' type='application/atom+xml' href='{GDATA}/feeds/api/users/default/subscriptions/{x(cid)}?v=2'/>"
            f"<author><name>{x(name)}</name><uri>{x(user_uri(uid))}</uri><yt:userId>{x(uid)}</yt:userId></author>"
            f"<yt:channelId>{x(cid)}</yt:channelId>"
            f"<yt:countHint>{int(c.get('videos') or 0)}</yt:countHint>"
            f"<media:thumbnail url={a(c.get('avatar') or '')}/>"
            f"<yt:username display={a(name)}>{x(uid)}</yt:username>"
            "<yt:unreadCount>0</yt:unreadCount>"
            "</entry>")


def playlist_entry(p: dict) -> str:
    plid = p.get("id") or ""
    title = p.get("title") or plid
    uid = _uid(p.get("channel_id") or "")
    vid = p.get("thumb_video") or ""
    now = now_iso()
    thumbs = "".join(f"<media:thumbnail url='http://i.ytimg.com/vi/{x(vid)}/{n}.jpg' height='{h}' width='{w}' yt:name='{n}'/>"
                     for n, w, h in (("default", 120, 90), ("mqdefault", 320, 180), ("hqdefault", 480, 360))) if vid else ""
    return ("<entry>"
            f"<id>tag:youtube.com,2008:user:{x(uid)}:playlist:{x(plid)}</id>"
            f"<published>{now}</published><updated>{now}</updated>"
            "<category scheme='http://schemas.google.com/g/2005#kind' term='http://gdata.youtube.com/schemas/2007#playlistLink'/>"
            f"<title>{x(title)}</title><summary/>"
            f"<content type='application/atom+xml;type=feed' src='{GDATA}/feeds/api/playlists/{x(plid)}?v=2'/>"
            f"<link rel='related' type='application/atom+xml' href='{GDATA}/feeds/api/users/{x(uid)}?v=2'/>"
            f"<link rel='alternate' type='text/html' href='http://www.youtube.com/playlist?list={x(plid)}'/>"
            f"<link rel='self' type='application/atom+xml' href='{GDATA}/feeds/api/users/{x(uid)}/playlists/{x(plid)}?v=2'/>"
            f"<link rel='edit' type='application/atom+xml' href='{GDATA}/feeds/api/users/{x(uid)}/playlists/{x(plid)}?v=2'/>"
            f"<author><name>{x(uid)}</name><uri>{x(user_uri(uid))}</uri><yt:userId>{x(uid)}</yt:userId></author>"
            f"<yt:countHint>{int(p.get('count') or 0)}</yt:countHint>"
            f"<media:group>{thumbs}<yt:duration seconds='0'/><yt:videoid>{x(vid)}</yt:videoid></media:group>"
            f"<yt:playlistId>{x(plid)}</yt:playlistId>"
            "</entry>")


def error_xml(code: str, reason: str, domain: str = "yt:service") -> str:
    return ("<?xml version='1.0' encoding='UTF-8'?>"
            "<errors xmlns='http://schemas.google.com/g/2005'><error>"
            f"<domain>{x(domain)}</domain><code>{x(code)}</code>"
            f"<internalReason>{x(reason)}</internalReason>"
            "</error></errors>")


def page_url(path: str, params: dict, start: int, per_page: int) -> str:
    p = {k: v for k, v in params.items() if k not in ("start-index", "max-results")}
    p["start-index"] = str(start)
    p["max-results"] = str(per_page)
    return f"{GDATA}{quote(path)}?{urlencode(p)}"
