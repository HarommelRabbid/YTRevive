"""Replays the PS Vita YouTube app's requests against a YTRevive server and parses
the answers the way the app does (sce::Xml getElementsByTagName on qualified
names, attribute scans, double URL-decoding of media:content URLs).

usage: python3 tools/appsim.py http://localhost:8787 [--token BEARER]
"""
import argparse
import sys
import time
import urllib.parse
import urllib.request
from xml.dom import minidom

ITAG_QUALITY = {18: "360p", 22: "720p (HD)", 37: "1080p"}  # FUN_8126c504


def fetch(base, path, method="GET", body=None, token=None, headers=None):
    url = base + path
    h = {"User-Agent": "PlayStation Vita YouTube/1.0", "GData-Version": "2"}
    if token:
        h["Authorization"] = "Bearer " + token
    if body is not None:
        h["Content-Type"] = "application/atom+xml"
    h.update(headers or {})
    req = urllib.request.Request(url, data=body.encode() if body else None, headers=h, method=method)
    t = time.time()
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            return r.status, r.read(), time.time() - t, dict(r.headers)
    except urllib.error.HTTPError as e:
        return e.code, e.read(), time.time() - t, dict(e.headers)


def child_text(node, tag):
    lst = node.getElementsByTagName(tag)
    if not lst or not lst[0].firstChild:
        return ""
    return lst[0].firstChild.nodeValue or ""


def app_stream_parse(url):
    """FUN_8127d9c8 (double %-decode) + FUN_8127da6e (itag= ... & / type=video/ ... ;)"""
    dec = urllib.parse.unquote(urllib.parse.unquote(url))
    i = dec.find("itag=")
    if i < 0:
        return None
    j = dec.find("&", i + 5)
    if j < 0:
        return None
    itag = dec[i + 5:j]
    k = dec.find("type=video/", j)
    vtype = None
    if k >= 0:
        e = dec.find(";", k)
        vtype = dec[k + 11:e] if e >= 0 else None
    try:
        return int(itag), vtype, dec
    except ValueError:
        return None


def check_feed(name, status, data, dt, need_media=True):
    ok = True
    if status != 200:
        print(f"  [{name}] HTTP {status}: {data[:200]!r}")
        return False
    doc = minidom.parseString(data)
    total = child_text(doc, "openSearch:total_results")
    entries = doc.getElementsByTagName("entry")
    links = {l.getAttribute("rel"): l.getAttribute("href") for l in doc.getElementsByTagName("link")
             if l.parentNode.nodeName == "feed"}
    print(f"  [{name}] {len(entries)} entries, total_results={total}, next={'yes' if 'next' in links else 'no'}, {dt:.1f}s")
    for idx, e in enumerate(entries):
        vid = child_text(e, "yt:videoid")
        title = child_text(e, "title")
        stats = e.getElementsByTagName("yt:statistics")
        views = stats[0].getAttribute("viewCount") if stats else ""
        rating = e.getElementsByTagName("yt:rating")
        likes = rating[0].getAttribute("numLikes") if rating else ""
        author = e.getElementsByTagName("author")
        aname = child_text(author[0], "name") if author else ""
        auri = child_text(author[0], "uri") if author else ""
        thumbs = [t.getAttribute("url") for t in e.getElementsByTagName("media:thumbnail")]
        contents = e.getElementsByTagName("media:content")
        streams = []
        for c in contents:
            if c.getAttribute("type") == "video/mp4":
                p = app_stream_parse(c.getAttribute("url"))
                if p and p[0] in ITAG_QUALITY:
                    streams.append(p)
        dur = contents[0].getAttribute("duration") if contents else ""
        desc = child_text(e, "media:description")
        problems = []
        if need_media:
            if not vid: problems.append("no yt:videoid")
            if not any("/default.jpg" in t for t in thumbs): problems.append("no /default.jpg thumbnail")
            if not streams: problems.append("no playable stream")
            if not dur or dur == "0": problems.append("duration 0")
        if not title and need_media: problems.append("no title")
        if not aname: problems.append("no author")
        if problems:
            ok = False
        if idx < 2 or problems:
            print(f"     - {vid} | {title[:50]!r} | by {aname!r} | views={views} likes={likes} dur={dur} "
                  f"desc={len(desc)}ch streams={[ITAG_QUALITY[s[0]] for s in streams]} {'PROBLEMS: ' + ', '.join(problems) if problems else ''}")
    return ok, entries


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("--token")
    ap.add_argument("--play", action="store_true", help="also test 360p/720p streaming")
    args = ap.parse_args()
    b = args.base.rstrip("/")
    allok = True

    print("registerDevice")
    s, d, dt, _ = fetch(b, "/youtube/accounts/registerDevice", "POST", "developer=x&serialNumber=000000aabbcc")
    print("  ", s, d.decode().replace("\n", " | "))

    print("standard feeds")
    for path in ["/feeds/api/standardfeeds/most_popular?v=2&time=today&safeSearch=moderate&start-index=1&max-results=20",
                 "/feeds/api/standardfeeds/GB/most_viewed?v=2&time=this_week&start-index=1&max-results=20",
                 "/feeds/api/standardfeeds/JP/top_rated?v=2&start-index=21&max-results=20"]:
        r = check_feed(path.split("?")[0].rsplit("/", 1)[1], *fetch(b, path)[:3])
        allok &= bool(r and r[0])

    print("search")
    r = check_feed("q=ps vita", *fetch(b, "/feeds/api/videos?v=2&q=ps+vita+homebrew&safeSearch=moderate&start-index=1&max-results=20")[:3])
    allok &= bool(r and r[0])
    r2 = check_feed("q=ps vita p2", *fetch(b, "/feeds/api/videos?v=2&q=ps+vita+homebrew&safeSearch=moderate&start-index=21&max-results=20")[:3])
    allok &= bool(r2 and r2[0])
    vid = r[1][0].getElementsByTagName("yt:videoid")[0].firstChild.nodeValue if r and r[1] else "dQw4w9WgXcQ"
    author = r[1][0].getElementsByTagName("name")[0].firstChild.nodeValue if r and r[1] else "Rick Astley"

    print(f"video {vid}")
    r = check_feed("related", *fetch(b, f"/feeds/api/videos/{vid}/related?v=2&start-index=1&max-results=20")[:3])
    allok &= bool(r and r[0])
    r = check_feed("comments", *fetch(b, f"/feeds/api/videos/{vid}/comments?v=2&start-index=1&max-results=20")[:3], need_media=False)
    allok &= bool(r and r[0])
    if r and r[1]:
        c = r[1][0]
        print(f"     first comment: {child_text(c, 'name')!r}: {child_text(c, 'content')[:80]!r}")
    r = check_feed(f"uploads of {author!r}", *fetch(b, "/feeds/api/users/" + urllib.parse.quote(author) + "/uploads?v=2&start-index=1&max-results=20")[:3])
    allok &= bool(r and r[0])

    print("batch (history)")
    body = ("<?xml version=\"1.0\" encoding=\"UTF-8\"?><feed xmlns=\"http://www.w3.org/2005/Atom\" "
            "xmlns:batch=\"http://schemas.google.com/gdata/batch\"><batch:operation type='query'/>"
            f"<entry><id>http://gdata.youtube.com/feeds/api/videos/{vid}</id></entry>"
            "<entry><id>http://gdata.youtube.com/feeds/api/videos/dQw4w9WgXcQ</id></entry></feed>")
    s, d, dt, _ = fetch(b, "/feeds/api/videos/batch?v=2", "POST", body)
    doc = minidom.parseString(d)
    print(f"  {s} {len(doc.getElementsByTagName('entry'))} entries, statuses="
          f"{[x.getAttribute('code') for x in doc.getElementsByTagName('batch:status')]}")

    if args.token:
        print("signed-in feeds")
        for name, path in [("profile", "/feeds/api/users/default?v=2"),
                           ("recommendations", "/feeds/api/users/default/recommendations?v=2&start-index=1&max-results=20"),
                           ("subscriptions", "/feeds/api/users/default/newsubscriptionvideos?v=2&start-index=1&max-results=20"),
                           ("favorites", "/feeds/api/users/default/favorites?v=2&start-index=1&max-results=20")]:
            s, d, dt, _ = fetch(b, path, token=args.token)
            if name == "profile":
                print(f"  [profile] {s} {d[:300]!r}")
            else:
                check_feed(name, s, d, dt)

    if args.play:
        print("streaming")
        for itag in (18, 22):
            s, d, dt, h = fetch(b, f"/vp/{vid}/{itag}?itag={itag}&type=video/mp4;", "HEAD")
            print(f"  HEAD itag {itag}: {s} len={h.get('Content-Length')} ranges={h.get('Accept-Ranges')} {dt:.1f}s")
            s, d, dt, h = fetch(b, f"/vp/{vid}/{itag}?itag={itag}&type=video/mp4;", headers={"Range": "bytes=0-65535"})
            print(f"  GET  itag {itag} range: {s} {h.get('Content-Range')} got={len(d)} ftyp={d[4:8]!r} {dt:.1f}s")
    print("RESULT:", "all checks passed" if allok else "some checks FAILED")


if __name__ == "__main__":
    main()
