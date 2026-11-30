# YTRevive — bring the official PS Vita YouTube app (v2.30) back to life

YTRevive has two parts:

* **`ytrevive.suprx`**: a tiny taiHEN user plugin (8 KB) that loads into the official YouTube app and redirects its dead endpoints (`gdata.youtube.com`, `www.google.com/youtube/accounts/registerDevice`, `accounts.google.com/o/oauth2/*`) to your server. It doesn't patch any code, it only hooks imports (`SceHttp` and the web-browser launcher), so it doesn't depend on addresses and works with any region of 2.30.
* **`ytrevive` server**: a small Python server that speaks the app's 2012-era **GData v2 Atom API** and translates every call to today's YouTube (InnerTube + yt-dlp). It's the same idea as TubeRepair for iOS 5/6, but written specifically for what the Vita app parses.

Sign-in uses the **YouTube TV code flow**, the same thing ViTube and VivoTube do, but it shows up inside the official app's own sign-in browser: you get a code, enter it at `youtube.com/activate` on your phone, and the app signs in normally.

| Feature in the app | How it's served |
|---|---|
| Standard feeds (Most Popular, Top Rated, Most Viewed, Most Recent, Featured…) | YouTube removed Trending in 2025, so these are built from YouTube's own Music, News and Sports channels for the region the app asks for (`/standardfeeds/JP/...` → `gl=JP`) |
| Search (+ sort by date/views/rating, today/this week/this month) | InnerTube search, paging included |
| Video page: title, full description, views, date, **likes/dislikes** | InnerTube `player`/`next`; likes + dislikes from Return YouTube Dislike (dislike counts are its estimates) |
| Related videos, comments (paged) | InnerTube `next` |
| Uploads ("more from this user") | resolves the author name/handle to a channel and lists its Videos tab |
| **360p playback** (itag 18) | YouTube's progressive MP4 is proxied with Range support. If it's missing, 360p H.264 + AAC are muxed on the fly |
| **720p HD playback** (itag 22, the app's HD button) | 720p H.264 (≤30 fps) + AAC-LC from DASH, muxed with ffmpeg into a faststart MP4 and cached. The first play of a video waits up to 25 s for it, then falls back to 360p while it finishes; after that, HD is instant |
| Sign in / Sign out | YouTube TV device code (`youtube.com/activate`) |
| Recommended | your YouTube home feed (signed in) |
| Subscriptions feed | your subscriptions feed (signed in) |
| Like / Dislike buttons | `like/like`, `like/dislike` on your account |
| Favorites (add/list/delete) | your **Liked videos** (adding = like, removing = remove like); `--favorites-playlist WL` maps them to Watch Later instead |
| Watch Later | your Watch Later playlist |
| Subscriptions list | your subscribed channels (subscribe/unsubscribe too) |
| Channel page | name, avatar, description, subscriber count, uploads, playlists |
| Write comment | best effort (Google may refuse comment posting for TV-flow tokens) |
| History | stays local in the app as before; the server answers its batch lookups |

---

## 1. Run the server

The server has to run somewhere the Vita can reach. That can be a PC, a Raspberry Pi, an Android phone with Termux, or a VPS. **A home internet connection works best**: YouTube aggressively bot-checks datacenter IPs (see *Troubleshooting*).

Requirements: Python 3.10+, **ffmpeg**, and a JavaScript runtime for yt-dlp (**deno** recommended; node works with `--js-runtime node`).

```sh
cd server
pip install -r requirements.txt
python -m ytrevive              # listens on 0.0.0.0:8787
```

Open `http://<server-ip>:8787/` in any browser: it should say *YTRevive server is running*.

**Android (Termux), no PC needed:**

```sh
pkg install python ffmpeg nodejs
pip install aiohttp "yt-dlp[default]"
python -m ytrevive --js-runtime node
```

**iOS (a-Shell):** `pip install aiohttp yt-dlp`, then `python3 -m ytrevive`. Keep a-Shell in the foreground with the screen on, because iOS suspends it in the background. a-Shell has no deno/node, so yt-dlp can't solve YouTube's JS challenges. 360p then comes from the mux path (a few seconds before playback starts), which needs a-Shell's built-in `ffmpeg` to be callable from Python. If playback fails there, run the server on another machine.

**Docker:** `docker build -t ytrevive server && docker run -d -p 8787:8787 -v ytcache:/cache ytrevive`

### Options

Every option can be passed as `--option-name value` or as an environment variable `YTREVIVE_OPTION_NAME`.

| Option | Default | Meaning |
|---|---|---|
| `--port` | 8787 | listening port |
| `--public-url` | (from request) | base URL put into video links, if the Host header the Vita sends isn't right (e.g. behind a reverse proxy) |
| `--region` | US | region used when the app doesn't send one |
| `--hd` | true | offer 720p (itag 22) |
| `--hd-wait` | 25 | seconds to wait for a 720p mux before falling back to 360p |
| `--hd-fallback` | true | play 360p while 720p is still being prepared |
| `--hd-prefetch` | false | start the 720p mux as soon as a video page is opened (faster HD, more bandwidth) |
| `--hd-max-duration` | 0 | only offer 720p for videos up to N seconds (0 = all) |
| `--cache-dir` / `--cache-max-gb` | ./cache / 5 | where muxed MP4s are kept, and the size limit (oldest are deleted first) |
| `--ryd` | true | likes/dislikes from returnyoutubedislikeapi.com |
| `--favorites-playlist` | LL | `LL` = Liked videos, `WL` = Watch Later |
| `--include-shorts` | false | include Shorts in feeds |
| `--cookies` | | cookies.txt for yt-dlp (see Troubleshooting) |
| `--js-runtime` | deno | `node` or `bun` instead |
| `--proxy-thumbnails` | false | serve thumbnails through the server (by default the Vita loads them from `http://i.ytimg.com` directly) |

---

## 2. Install the plugin on the Vita

1. Copy `plugin/ytrevive.suprx` to `ur0:tai/` (or `ux0:tai/`, whichever folder holds the `config.txt` you use).
2. Create `ux0:data/ytrevive/config.txt` (copy from `plugin/config.txt.example`) and set your server address. Use **`http://`**: the server doesn't speak TLS (since plugin 1.1, an `https://` address is changed to `http://` automatically):
   ```
   server=http://192.168.1.50:8787
   rewrite_callback=1
   log=0
   redirect_cache=1
   ```
   `redirect_cache=1` (default) moves the player's download buffer (`pdl_cache.mp4`) from the app's small cache partition to `ux0:data/ytrevive/`. Without it, the app refuses to play anything that doesn't fit, which is most videos.
3. Add the plugin to taiHEN's `config.txt` under the YouTube app's title ID. You can see it in VitaShell under `ux0:app/` (the folder whose `sce_sys/icon0.png` is the YouTube icon):
   ```
   *PCSxxxxxx
   ur0:tai/ytrevive.suprx
   ```
   You can also put it under `*ALL`: the plugin checks it's inside the YouTube app (module `YouTubePlayerMain`) and unloads itself everywhere else.
4. Reboot (or use a taiHEN config reload), then open YouTube.

### Built-in bridge (plugin 1.5)

Since 1.5 the plugin answers most of the app's requests by itself, straight from YouTube: home feeds, categories, search, related videos, comments, channel pages, uploads and playlists. Since 1.6 videos play from the plugin too: it combines YouTube's separate H.264 video and AAC audio streams into one MP4 on the fly, so playback starts after a few seconds instead of after a full download (`play=1`; `play=0` uses the server). Sign-in and the signed-in feeds still go through the server for now. The relevant config keys are `core=1` (set `core=0` to send everything to the server like 1.4), `region=`, `hd=`, `ryd=`, `workers=` and `heap_mb=`; see `config.txt.example`. With `log=1`, every request the plugin answers itself shows up as a `[core] GET ... -> 200, N bytes, T ms` line.

### Signing in

Tap **Sign In**. Instead of Google's login page you'll see a red code. On your phone or PC, go to **youtube.com/activate**, enter the code and pick your account. The Vita page continues by itself and the app finishes signing in. Your Google tokens are passed straight to the app and stored in its save data as they always were. The server doesn't keep them, but they do travel through it, so run your own server.

---

## Troubleshooting

* **Server log shows `Bad line ending, expected CRLF`, or the sign-in page shows an SSL error**: the Vita is talking HTTPS to the plain-HTTP server. Use `http://` in the config (plugin 1.1 does this for you).
* **`log.txt` shows `http=9001000a/...` and nothing reaches the server**: that's plugin 1.0. The app loads SceHttp after start-up, so 1.0's hooks failed with `TAI_ERROR_STUB_NOT_RESOLVED`. 1.1 installs them when the app loads the library; you should see `hooked sceHttpCreateConnectionWithURL` lines and then `[http] ... -> ...` lines.
* **C0-10861-6 still appears**: the app can't reach the server. Check the address in `ux0:data/ytrevive/config.txt`, check that the Vita and the server are on the same network (or that the port is reachable), and set `log=1`. Then `ux0:data/ytrevive/log.txt` lists every redirected URL, and the server console prints every request it gets.
* **Videos won't play / server log shows `403` or "Sign in to confirm you're not a bot"**: YouTube is bot-checking the server's IP. This almost never happens on a home connection, but it's normal on VPS/cloud IPs. The fixes, in order:
  1. run the server at home;
  2. export YouTube cookies from a browser (preferably a throwaway account) to `cookies.txt` and start with `--cookies cookies.txt`;
  3. install a PO-token provider for yt-dlp, e.g. `pip install bgutil-ytdlp-pot-provider` plus its companion server (see yt-dlp's PO Token guide).
  Lists, search and comments use a different path and usually keep working even when playback is blocked.
* **Video page opens but the video never starts, and the server log shows only `HEAD /vp/...` and no `GET`**: the app's free-space check refused the video. Use plugin 1.2+ with `redirect_cache=1`; `log.txt` should show `[cache] GetDevInfo -> free ... MB` and `[cache] open cache0:pdl_cache.mp4 -> ux0:data/ytrevive/pdl_cache.mp4`.
* **HD button gives 360p the first time**: that's the fallback while the 720p file is being muxed. Play it again a bit later, or enable `--hd-prefetch`.
* **Lists stay empty or time out with plugin 1.5**: check `log.txt` for `[core]` lines. `cannot allocate a heap` means the app couldn't spare the memory: try `heap_mb=8`. `http ... retrying` lines mean the Vita couldn't reach YouTube directly. As a stopgap, `core=0` sends everything to the server again.
* **Sign-in page never continues**: make sure you entered the code within 30 minutes and approved the account. If your firmware's browser doesn't follow the redirect, try `rewrite_callback=0`.

---

## Building the plugin

With VitaSDK: `cd plugin && mkdir build && cd build && cmake .. && make`

Without a full VitaSDK (how the included binary was built): use `arm-none-eabi-gcc` plus the `vita-toolchain` host tools (`vita-elf-create`, `vita-make-fself`), import stubs generated with `vita-libs-gen`, and `make -f Makefile.standalone VITAHEADERS=… TAIHEN=… STUBS=…`. The URL-rewriting logic lives in `src/rewrite.h` and has a PC unit test: `gcc -Isrc tests/test_rewrite.c -o t && ./t`.

The server has an app simulator that replays the Vita's exact requests and parses the answers the way the app does: `python tools/appsim.py http://localhost:8787 [--play] [--token <bearer>]`.

See `docs/ANALYSIS.md` for the reverse-engineering notes behind all of this.
