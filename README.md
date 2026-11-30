# YTRevive: bring the official PS Vita YouTube app (v2.30) back to life

YTRevive is a single taiHEN user plugin, `ytrevive.suprx`, that loads into the official YouTube app and answers its requests itself. The app still speaks YouTube's 2012-era **GData v2** API, which Google shut down long ago. The plugin translates every call to today's YouTube (InnerTube) on the Vita itself, and plays videos by combining YouTube's separate video and audio streams into one MP4 on the fly. No PC or server is needed.

It mostly hooks imports (`SceHttp`, the web-browser launcher and a few file functions), which don't depend on addresses. The one exception is two small hooks inside the app that turn the Like/Dislike button off when you tap it again to remove your rating; they're installed only after checking that the app is the 2.30 patch build, and are skipped on any other build.

| In the app | What you get |
|---|---|
| Home / standard feeds | This week's most viewed videos for configurable topics (`topics=`, cars and technology by default) |
| Search | Videos and channels, with sort and date filters |
| Video page | Title, full description, exact views and date, likes/dislikes (dislikes are Return YouTube Dislike estimates) |
| Related videos, comments | Read, paged |
| Playback | Up to 720p (H.264 + AAC), streamed: it starts after a few seconds, long videos included |
| Channel pages | Name, picture, description, subscribers, total views, uploads, playlists |
| Sign in | YouTube's TV code flow: enter a code at youtube.com/activate on your phone |
| Signed in | Recommended, new subscription videos, subscriptions list, subscribe/unsubscribe, like/dislike (tap again to remove), Favorites (your Liked videos), Watch Later, your uploads and playlists, adding/removing videos in your playlists |

### Known limitations

* **Posting comments and creating playlists don't work.** YouTube refuses both for the TV-style sign-in, which is the only sign-in Google still allows on devices like the Vita (the YouTube TV app can't do them either). Comment and create playlists on your phone; everything else about them works on the Vita.
* **Vertical videos play at 360p.** The app sets its decoder up for 1280×720 landscape, so taller frames can't be decoded.
* **Two channels with the same name share a picture.** The app caches channel pictures by name.
* **Watch history** stays local in the app, as it always did.

---

## Install

1. Copy `ytrevive.suprx` to `ur0:tai/` (or `ux0:tai/`, whichever folder holds the taiHEN `config.txt` you use).
2. Add it to taiHEN's `config.txt` under the YouTube app's title ID. You can find the ID in VitaShell under `ux0:app/` (the folder whose `sce_sys/icon0.png` is the YouTube icon):
   ```
   *PCSxxxxxx
   ur0:tai/ytrevive.suprx
   ```
   You can also put it under `*ALL`: the plugin checks that it's inside the YouTube app and does nothing anywhere else.
3. Optional: copy `config.txt.example` to `ux0:data/ytrevive/config.txt` to change the region, home-feed topics, HD and so on. Without it, the defaults are used.
4. Reboot (or reload taiHEN's config), then open YouTube.

### Signing in

Tap **Sign In**. The browser opens a page with a code. On your phone or computer, go to **youtube.com/activate**, enter the code and allow access, then tap **Continue** on the Vita. The app restarts and finishes signing in. Google's tokens are stored in the app's own save data, as they always were; the plugin keeps nothing.

---

## Troubleshooting

Set `log=1` in `ux0:data/ytrevive/config.txt`, reproduce the problem, and look at `ux0:data/ytrevive/log.txt` (delete it first; it grows quickly). Useful lines:

* `[core] GET … -> 200, N bytes, T ms`: a request the plugin answered.
* `[media] …`: preparing a video (`itags 136+140, N fragments, … s`), or why it failed. `googlevideo request failed: … 403` means YouTube refused the stream; the plugin retries, then falls back to another client and a lower quality.
* `[auth] …`: the sign-in steps.
* `[mem] out of memory …`: the app needed nearly all memory at that moment. Lower `heap_mb` or `workers` if it happens often.

Before reporting a problem, check the log for your account name or e-mail address (the sign-in steps can log them) and remove them.

---

## Building

Every push to GitHub builds `ytrevive.suprx` with the official VitaSDK (`.github/workflows/build.yml`); download it from the run's artifacts. Releases use CalVer (`YY-MM-DD`): pushing a tag such as `26-11-30` publishes a release with the plugin, the example config and `docs/release-notes/<tag>.md`.

With VitaSDK: `cmake -S plugin -B build -DYTR_VERSION=26-11-30 && cmake --build build`

Without a full VitaSDK: `arm-none-eabi-gcc` plus the `vita-toolchain` host tools (`vita-elf-create`, `vita-make-fself`), import stubs generated with `vita-libs-gen`, and `make -f Makefile.standalone VITAHEADERS=… TAIHEN=… STUBS=…`.

The core (`core/`) is plain C99 with a small platform layer, so it also builds on a PC (`core/host/`): a local server that answers the app's requests (`ytc_host`), a remux test that builds an MP4 from local DASH files and checks it byte for byte (`remux_test`), and a routing test (`wants_test`). The URL-rewriting helpers have a unit test too: `gcc -Iplugin/src plugin/tests/test_rewrite.c -o t && ./t`.

See `docs/ANALYSIS.md` for the reverse-engineering notes.

## Credits

* [cJSON](https://github.com/DaveGamble/cJSON) (MIT, `core/cJSON.LICENSE`).
* [Return YouTube Dislike](https://returnyoutubedislike.com/) for dislike estimates.
* taiHEN and VitaSDK.

## License

YTRevive is free software under the GNU General Public License v3.0 (`LICENSE`). cJSON keeps its own MIT license.

YTRevive isn't affiliated with Google, YouTube or Sony.

## AI disclaimer
Code was completely generated by AI, along with reverse engineering and everything.<br>
The code has only been reviewed by a human.