"""Video delivery for the Vita player.

The app only accepts `video/mp4` entries whose URL carries itag 18 (360p) or
22 (720p), see FUN_8126c504 in the eboot. It downloads them progressively with
HEAD + ranged GETs (PAF HttpFile -> cache0:pdl_cache.mp4), so every response
must have a correct Content-Length and support Range.

* itag 18: YouTube still offers progressive format 18 for most videos; we proxy
  it with Range passthrough (chunked upstream requests avoid throttling).
  When it is missing we mux 360p H.264 + AAC into a faststart MP4.
* itag 22: YouTube dropped muxed 720p years ago, so we fetch DASH 720p H.264
  (<=30 fps, what the Vita decoder handles) + AAC-LC and mux them with ffmpeg
  (-c copy, +faststart) into a cached file.
"""
from __future__ import annotations

import asyncio
import logging
import os
import time
from email.utils import formatdate
from urllib.parse import parse_qs, urlparse
from dataclasses import dataclass, field
from pathlib import Path

import aiohttp
from aiohttp import web

log = logging.getLogger("ytrevive.media")

AUDIO = "ba[ext=m4a][acodec^=mp4a.40.2][format_id!*=drc]/ba[ext=m4a][format_id!*=drc]/ba[ext=m4a]"
FORMATS = {
    "hd": (f"bv*[vcodec^=avc1][height<=720][fps<=30][ext=mp4]+({AUDIO})"
           f"/bv*[vcodec^=avc1][height<=480][ext=mp4]+({AUDIO})"),
    "sd": (f"bv*[vcodec^=avc1][height<=360][fps<=30][ext=mp4]+({AUDIO})"
           f"/bv*[vcodec^=avc1][height<=480][ext=mp4]+({AUDIO})"),
}
CHUNK = 4 * 1024 * 1024  # upstream range size; googlevideo throttles big single requests


@dataclass
class InfoEntry:
    info: dict
    ts: float


@dataclass
class Job:
    task: asyncio.Task
    started: float = field(default_factory=time.time)


class Media:
    def __init__(self, cfg, session: aiohttp.ClientSession):
        self.cfg = cfg
        self.session = session
        self.cache_dir = Path(cfg.cache_dir)
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        self._info: dict[str, InfoEntry] = {}
        self._info_locks: dict[str, asyncio.Lock] = {}
        self._jobs: dict[str, Job] = {}
        self._sem = asyncio.Semaphore(cfg.max_mux_jobs)

    # ------------------------------------------------------------------ yt-dlp
    def _ydl_opts(self, **extra) -> dict:
        opts = {
            "quiet": True,
            "no_warnings": True,
            "noprogress": True,
            "skip_download": True,
            "remote_components": ["ejs:npm", "ejs:github"],
            "socket_timeout": 20,
        }
        if self.cfg.cookies:
            opts["cookiefile"] = self.cfg.cookies
        if self.cfg.ytdlp_player_clients:
            opts["extractor_args"] = {"youtube": {"player_client": self.cfg.ytdlp_player_clients}}
        if self.cfg.proxy:
            opts["proxy"] = self.cfg.proxy
        if self.cfg.js_runtime:
            opts["js_runtimes"] = {self.cfg.js_runtime: {}}
        opts.update(extra)
        return opts

    async def info(self, video_id: str) -> dict:
        ent = self._info.get(video_id)
        if ent and time.time() - ent.ts < self.cfg.info_ttl:
            return ent.info
        lock = self._info_locks.setdefault(video_id, asyncio.Lock())
        async with lock:
            ent = self._info.get(video_id)
            if ent and time.time() - ent.ts < self.cfg.info_ttl:
                return ent.info
            info = await asyncio.get_running_loop().run_in_executor(None, self._extract, video_id)
            self._info[video_id] = InfoEntry(info, time.time())
            if len(self._info) > 500:
                for k in sorted(self._info, key=lambda k: self._info[k].ts)[:100]:
                    self._info.pop(k, None)
            return info

    def _extract(self, video_id: str) -> dict:
        import yt_dlp
        with yt_dlp.YoutubeDL(self._ydl_opts()) as ydl:
            info = ydl.extract_info(f"https://www.youtube.com/watch?v={video_id}", download=False)
            return ydl.sanitize_info(info)

    def _download(self, info: dict, fmt: str, out: Path) -> None:
        import yt_dlp
        opts = self._ydl_opts(
            skip_download=False,
            format=fmt,
            outtmpl={"default": str(out.with_suffix("")) + ".%(ext)s"},
            merge_output_format="mp4",
            postprocessor_args={"merger+ffmpeg": ["-movflags", "+faststart", "-use_editlist", "0", "-brand", "mp42",
                                                   "-map_metadata", "-1", "-map_chapters", "-1", "-tag:v", "avc1", "-tag:a", "mp4a"]},
            http_chunk_size=10 * 1024 * 1024,
            overwrites=True,
            keepvideo=False,
            paths={"temp": str(self.cache_dir / "tmp")},
        )
        with yt_dlp.YoutubeDL(opts) as ydl:
            ydl.process_ie_result(dict(info), download=True)

    # --------------------------------------------------------------- helpers
    @staticmethod
    def progressive(info: dict, itag: str = "18") -> dict | None:
        for f in info.get("formats", []):
            if f.get("format_id") == itag and f.get("url") and f.get("acodec") != "none":
                return f
        return None

    def path_for(self, video_id: str, kind: str) -> Path:
        return self.cache_dir / f"{video_id}_{kind}.mp4"

    def ready(self, video_id: str, kind: str) -> Path | None:
        p = self.path_for(video_id, kind)
        if p.exists() and p.stat().st_size > 0:
            os.utime(p)  # LRU touch
            return p
        return None

    def prepare(self, video_id: str, kind: str) -> asyncio.Task:
        key = f"{video_id}_{kind}"
        job = self._jobs.get(key)
        if job and not job.task.done():
            return job.task
        task = asyncio.create_task(self._prepare(video_id, kind))
        self._jobs[key] = Job(task)
        return task

    async def _prepare(self, video_id: str, kind: str) -> Path:
        existing = self.ready(video_id, kind)
        if existing:
            return existing
        async with self._sem:
            info = await self.info(video_id)
            out = self.path_for(video_id, kind)
            t = time.time()
            log.info("muxing %s (%s)", video_id, kind)
            await asyncio.get_running_loop().run_in_executor(None, self._download, info, FORMATS[kind], out)
            if not out.exists():
                raise RuntimeError(f"mux produced no file for {video_id} {kind}")
            log.info("muxed %s (%s) in %.1fs, %.1f MB", video_id, kind, time.time() - t,
                     out.stat().st_size / 1e6)
            await self.cleanup()
            return out

    async def cleanup(self) -> None:
        limit = int(self.cfg.cache_max_gb * 1024 ** 3)
        files = sorted((p for p in self.cache_dir.glob("*.mp4")), key=lambda p: p.stat().st_mtime)
        total = sum(p.stat().st_size for p in files)
        while files and total > limit:
            p = files.pop(0)
            total -= p.stat().st_size
            try:
                p.unlink()
            except OSError:
                pass

    # ------------------------------------------------------------- serving
    async def serve(self, request: web.Request, video_id: str, itag: str) -> web.StreamResponse:
        kind = "hd" if itag in ("22", "37", "38") else "sd"
        hd_allowed = self.cfg.hd

        if kind == "hd" and not hd_allowed:
            kind = "sd"

        if kind == "sd":
            cached = self.ready(video_id, "sd")
            if cached:
                return await self._file(request, cached)
            try:
                info = await self.info(video_id)
            except Exception as e:
                log.warning("extract failed for %s: %s", video_id, e)
                return web.Response(status=404, text="video unavailable")
            f = self.progressive(info, "18")
            if f:
                try:
                    return await self._proxy(request, f)
                except web.HTTPBadGateway:
                    # stale or rejected URL: forget it so the next request re-extracts
                    self._info.pop(video_id, None)
                    log.warning("googlevideo refused itag 18 for %s (403 usually means this IP needs "
                                "cookies or a PO token provider)", video_id)
                    raise
            return await self._wait_file(video_id, "sd", self.cfg.sd_wait, fallback=None, request=request)

        cached = self.ready(video_id, "hd")
        if cached:
            return await self._file(request, cached)
        fallback = f"/vp/{video_id}/18?itag=18&type=video%2Fmp4%3B" if self.cfg.hd_fallback else None
        return await self._wait_file(video_id, "hd", self.cfg.hd_wait, fallback=fallback, request=request)

    async def _wait_file(self, video_id, kind, wait, fallback, request) -> web.StreamResponse:
        task = self.prepare(video_id, kind)
        try:
            path = await asyncio.wait_for(asyncio.shield(task), timeout=wait)
            return await self._file(request, path)
        except asyncio.TimeoutError:
            if fallback:
                log.info("%s %s not ready after %ss, sending SD meanwhile", video_id, kind, wait)
                raise web.HTTPFound(fallback)
            return web.Response(status=503, headers={"Retry-After": "10"}, text="preparing video, retry shortly")
        except Exception as e:
            log.warning("prepare %s %s failed: %s", video_id, kind, e)
            self._info.pop(video_id, None)
            if fallback:
                raise web.HTTPFound(fallback)
            return web.Response(status=502, text="could not prepare video")

    @staticmethod
    def _parse_range(header: str | None, size: int) -> tuple[int, int, bool] | None:
        """-> (start, end, partial) ; None = unsatisfiable"""
        if not header or not header.startswith("bytes="):
            return 0, size - 1, False
        a, _, b = header[6:].split(",")[0].strip().partition("-")
        try:
            if a:
                start = int(a)
                end = min(int(b), size - 1) if b else size - 1
            else:
                start, end = max(0, size - int(b)), size - 1
        except ValueError:
            return 0, size - 1, False
        if start > end or start >= size:
            return None
        return start, end, True

    async def _file(self, request: web.Request, path: Path) -> web.StreamResponse:
        """Serves a cached MP4 with Range support by plain reads/writes (no sendfile(),
        which breaks in sandboxes such as a-Shell on iOS) and logs what really went out."""
        size = path.stat().st_size
        rng = request.headers.get("Range")
        parsed = self._parse_range(rng, size)
        if parsed is None:
            return web.Response(status=416, headers={"Content-Range": f"bytes */{size}"})
        start, end, partial = parsed
        resp = web.StreamResponse(status=206 if partial else 200)
        mtime = int(path.stat().st_mtime)
        # PAF's HttpFile (FUN_8106c5e4) fails with 0x80AF5053 when Last-Modified is missing
        resp.headers["Last-Modified"] = formatdate(mtime, usegmt=True)
        resp.headers["ETag"] = f'"{mtime:x}-{size:x}"'
        resp.headers["Content-Type"] = "video/mp4"
        resp.headers["Accept-Ranges"] = "bytes"
        resp.headers["Cache-Control"] = "no-cache"
        resp.content_length = end - start + 1
        if partial:
            resp.headers["Content-Range"] = f"bytes {start}-{end}/{size}"
        await resp.prepare(request)
        if request.method == "HEAD":
            log.info("%s %s size=%d range=%r", request.method, path.name, size, rng)
            return resp
        sent, t = 0, time.time()
        try:
            with open(path, "rb") as f:
                f.seek(start)
                remaining = end - start + 1
                while remaining > 0:
                    data = f.read(min(256 * 1024, remaining))
                    if not data:
                        break
                    await resp.write(data)
                    sent += len(data)
                    remaining -= len(data)
            await resp.write_eof()
            log.info("sent %s bytes %d-%d (%d B) in %.1fs, range=%r", path.name, start, end, sent, time.time() - t, rng)
        except (ConnectionResetError, ConnectionError, asyncio.CancelledError) as e:
            log.info("client stopped %s after %d of %d B (%.1fs, range=%r, %s)", path.name, sent,
                     end - start + 1, time.time() - t, rng, type(e).__name__)
            if isinstance(e, asyncio.CancelledError):
                raise
        return resp

    async def _upstream_size(self, url: str, headers: dict) -> int:
        h = dict(headers, Range="bytes=0-0")
        async with self.session.get(url, headers=h, timeout=aiohttp.ClientTimeout(total=20)) as r:
            if r.status == 206 and "Content-Range" in r.headers:
                return int(r.headers["Content-Range"].rsplit("/", 1)[1])
            if r.status == 200 and r.content_length:
                return r.content_length
            raise web.HTTPBadGateway(text=f"upstream status {r.status}")

    async def _proxy(self, request: web.Request, fmt: dict) -> web.StreamResponse:
        url = fmt["url"]
        up_headers = dict(fmt.get("http_headers") or {})
        up_headers.pop("Accept-Encoding", None)
        size = fmt.get("filesize") or 0
        if not size:
            size = await self._upstream_size(url, up_headers)

        start, end = 0, size - 1
        status = 200
        rng = request.headers.get("Range")
        if rng and rng.startswith("bytes="):
            a, _, b = rng[6:].split(",")[0].partition("-")
            try:
                if a:
                    start = int(a)
                    end = int(b) if b else size - 1
                else:  # suffix range
                    start = max(0, size - int(b))
                end = min(end, size - 1)
                if start > end:
                    raise ValueError
                status = 206
            except ValueError:
                return web.Response(status=416, headers={"Content-Range": f"bytes */{size}"})

        resp = web.StreamResponse(status=status)
        try:  # googlevideo's "lmt" (last-modified, microseconds) keeps the date stable between requests
            lmt = int(parse_qs(urlparse(url).query).get("lmt", ["0"])[0]) // 1_000_000
        except ValueError:
            lmt = 0
        lmt = lmt or 1262304000
        resp.headers["Last-Modified"] = formatdate(lmt, usegmt=True)
        resp.headers["ETag"] = f'"{lmt:x}-{size:x}"'
        resp.headers["Content-Type"] = "video/mp4"
        resp.headers["Accept-Ranges"] = "bytes"
        resp.headers["Cache-Control"] = "no-cache"
        resp.content_length = end - start + 1
        if status == 206:
            resp.headers["Content-Range"] = f"bytes {start}-{end}/{size}"
        await resp.prepare(request)
        if request.method == "HEAD":
            return resp

        pos = start
        try:
            while pos <= end:
                chunk_end = min(end, pos + CHUNK - 1)
                h = dict(up_headers, Range=f"bytes={pos}-{chunk_end}")
                async with self.session.get(url, headers=h, timeout=aiohttp.ClientTimeout(total=None, sock_read=30)) as r:
                    if r.status not in (200, 206):
                        log.warning("upstream %s at %d", r.status, pos)
                        break
                    async for data in r.content.iter_chunked(64 * 1024):
                        await resp.write(data)
                        pos += len(data)
        except (ConnectionResetError, asyncio.CancelledError):
            raise
        except Exception as e:  # client went away or upstream hiccup
            log.debug("proxy stopped at %d: %s", pos, e)
        return resp
