# Reverse-engineering notes: YouTube for PS Vita 2.30 (EU)

Source: the decrypted `eboot.bin` (ET_SCE_EXEC, fixed base `0x81000000`, module `YouTubePlayerMain`, build tag `youtube/trunk 1130 20120521_1400`) and the `resource/*.rco/.rcd` files. Addresses below are virtual addresses in that ELF. Analysis was done with Ghidra 11.4 + Capstone.

## Why it broke

1. **Device registration**: before *every* request (`FUN_81273a30`) the app makes sure it has a device registration. If it doesn't, it POSTs `developer=<key>&serialNumber=<MAC>000000` to `https://www.google.com/youtube/accounts/registerDevice` (`FUN_812732f8`) and expects a plain-text body `DeviceId=…\nDeviceKey=…\n` (`FUN_8127df5a`). The pair is cached and used to build an `X-GData-Device: device-id="…",data="…"` header. That endpoint is gone, so nothing works: this is the **C0-10861-6** at startup.
2. **GData v2** (`http://gdata.youtube.com/feeds/api/...`, Atom XML, `GData-Version: 2`, `X-GData-Key: key=AI39si…`) was shut down in 2015.
3. **Sign-in** uses OAuth 2 with client `569177848438.apps.googleusercontent.com` (secret embedded), scope `https://gdata.youtube.com`, redirect `https://vitayt.dl.playstation.net/vitayt/authorized.html`. Google disabled that client ("Sign in with Google temporarily disabled for this app"). An older `ClientLogin` path (`FUN_81279ef4`) is still in the binary.

## Networking

* HTTP goes through the app's statically linked PAF HTTP classes, which call the **imported `SceHttp`** library (NID `0xE8F15CDE`): `sceHttpCreateConnectionWithURL` (`0xC616C200`), `sceHttpCreateRequestWithURL` (`0xBD5DA1D0`), `sceHttpCreateConnection` (`0xAEB3307E`)… Hooking those imports redirects everything without touching code.
* User agent `PlayStation Vita YouTube/1.0`. HTTP status handling (`FUN_81271412`): 200/201 OK; 400/401/403/500/501/503 map to distinct internal errors.
* The sign-in page is opened with `SceAppUtilWebBrowserCBLimited` (library `0xED5B824D`, function `0x3ED8F841`), param struct built in `FUN_812818c2`:
  `{ const char *url; u32 url_len; const char *callback_url; u32 callback_len; u32 mode /* =1 */; u32 reserved; }`.
  The browser returns when it navigates to `callback_url`; the app then takes everything after `code=` up to `&` (`FUN_8129f9ca`) and POSTs
  `code=%s&client_id=%s&client_secret=%s&redirect_uri=%s&grant_type=authorization_code` to `https://accounts.google.com/o/oauth2/token` (`FUN_812a0054`), parsing `access_token / refresh_token / token_type / expires_in` from JSON. Refresh uses `grant_type=refresh_token`.

## Endpoints the app calls

| Function | Request |
|---|---|
| `FUN_8127859e` | `GET /feeds/api/standardfeeds[/<CC>]/<feed>?v=2&time=&safeSearch=&restriction=&start-index=&max-results=`; feeds: top_rated, top_favorites, most_popular, most_viewed, most_recent, most_discussed, most_linked, most_responded, recently_featured, watch_on_mobile; times: today, this_week, this_month, all_time; regions: AR AU BR CA CZ DE ES FR GB HK HU IE IN IT JP … |
| same | `GET /feeds/api/videos?v=2&q=word+word&…` (search, spaces become `+`) |
| `FUN_812798d8` | `GET /feeds/api/videos/<id>/related?v=2&start-index=&max-results=` |
| `FUN_8127948e` | `GET /feeds/api/videos/<id>/comments?v=2&…` |
| `FUN_8127cd9e` | `POST /feeds/api/videos/<id>/comments` `<entry><content>…</content></entry>` |
| `FUN_81271fec` | `POST /feeds/api/videos/<id>/ratings` `<yt:rating value="like|dislike"/>` |
| `FUN_8127b246` | `POST /feeds/api/videos/<id>/complaints` (PORN, VIOLENCE, HATE, DANGEROUS, RIGHTS, SPAM) |
| `FUN_81277c80` | `POST /feeds/api/videos/batch?v=2` (batch query by id; used for history) |
| `FUN_8127c940` | `GET /feeds/api/users/default` (reads `entry/author/name`) |
| `FUN_8127d532` | `GET /feeds/api/users/<name>/uploads?v=2` (name comes from the UI's author string) |
| `FUN_8127bcd2` / `FUN_8127c11a` | `GET /feeds/api/users/default/recommendations?v=2`, `/newsubscriptionvideos?v=2` |
| `FUN_8127b88a` / `FUN_8127c562` / `FUN_8127abee` | favorites: list, add (`<entry><id>VIDEOID</id></entry>`), delete via `/users/<name>/favorites/batch?v=2` |

## What the Atom parser reads (`FUN_8127505c`)

Using `sce::Xml::Dom::Document::getElementsByTagName` with **qualified names**:

* feed: `openSearch:total_results`, `openSearch:start_index`, `openSearch:items_per_page` (note the underscore names; they aren't the real GData ones, so YTRevive emits both spellings), `link[@type='application/atom+xml'][@rel=next|prev]` (`FUN_81274c9a`).
* entry: `yt:favoriteId`, `yt:videoid`, `published`, `updated`, `title`, `content`, `yt:statistics/@viewCount`, `yt:rating/@numLikes,@numDislikes` + `gd:rating/@numRaters,@average` (`FUN_81274334`), `author/name`, `author/uri`, `link[@rel=edit]` (`FUN_81274700`), `media:group/media:thumbnail/@url` (the one containing `/default.jpg` is primary), the first `media:content/@duration`, `media:description`.
* streams: every `media:content` with `type="video/mp4"`; its `url` is **URL-decoded twice** (`FUN_8127d9c8`), then `itag=` is read up to the next `&` and `type=video/` up to `;` or `%3B` (`FUN_8127da6e`). Entries are 0xD8 bytes; streams are a vector of 0x20-byte records at entry+0x80 `{url, …, itag @+0x18}`.
* itag → quality (`FUN_8126c504`): **18 → 360p MP4, 22 → 720p MP4**, 37 → 1080p, 38 → 3072p, 34/35 FLV, 43/44/45 WebM (non-MP4 types are ignored before that). The list item and player show the HD badge/button when a stream with quality > 3 (i.e. itag 22) exists.

## Playback

The player downloads progressively through PAF `HttpFile` into `cache0:pdl_cache.mp4` after a `HEAD` and a free-space check (`FreeSpaceCheckForPlayJobItem`), so responses need an exact `Content-Length` and Range support, and the MP4 must be playable from the start (moov first). Today's YouTube still has progressive itag 18. 720p only exists as separate DASH video/audio, hence the on-the-fly remux (core/media.c).
