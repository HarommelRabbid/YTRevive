from __future__ import annotations

import argparse
import os
from dataclasses import dataclass, field, fields


def _bool(v) -> bool:
    return str(v).strip().lower() in ("1", "true", "yes", "on")


@dataclass
class Config:
    host: str = "0.0.0.0"
    port: int = 8787
    public_url: str = ""            # e.g. http://192.168.1.50:8787 ; empty = use the request's Host header
    region: str = "US"              # default gl when the app does not send one
    language: str = "en"            # hl for titles/relative dates
    hd: bool = True                 # offer itag 22 (720p) entries
    hd_wait: float = 25.0           # seconds to wait for a 720p mux before falling back
    hd_fallback: bool = True        # redirect to 360p while 720p is still being prepared
    hd_max_duration: int = 0        # only offer 720p for videos up to N seconds (0 = no limit)
    hd_prefetch: bool = False       # start the 720p mux as soon as a video page is opened
    sd_wait: float = 90.0           # seconds to wait for a 360p mux when itag 18 is missing
    cache_dir: str = "./cache"
    cache_max_gb: float = 5.0
    max_mux_jobs: int = 2
    info_ttl: int = 3 * 3600        # yt-dlp extraction cache (stream URLs expire after ~6h)
    meta_ttl: int = 6 * 3600        # per-video metadata cache
    enrich: bool = True             # fetch full description/date/views per listed video
    ryd: bool = True                # likes/dislikes from returnyoutubedislikeapi.com
    proxy_thumbnails: bool = False  # serve thumbnails through this server instead of http://i.ytimg.com
    include_shorts: bool = False
    favorites_playlist: str = "LL"  # what the app's "Favorites" maps to: LL (Liked videos) or WL (Watch later)
    cookies: str = ""               # optional cookies.txt for yt-dlp
    ytdlp_player_clients: list = field(default_factory=list)
    proxy: str = ""                 # optional proxy for yt-dlp
    js_runtime: str = ""            # JS runtime yt-dlp uses for YouTube's challenges: deno (default), node, bun
    log_level: str = "INFO"

    @classmethod
    def load(cls, argv=None) -> "Config":
        cfg = cls()
        # environment: YTREVIVE_<FIELD>
        for f in fields(cls):
            env = os.environ.get("YTREVIVE_" + f.name.upper())
            if env is not None:
                setattr(cfg, f.name, cls._conv(f, env))
        p = argparse.ArgumentParser(description="YTRevive bridge server for the PS Vita YouTube app")
        for f in fields(cls):
            p.add_argument("--" + f.name.replace("_", "-"), dest=f.name, default=None,
                           help=f"default: {getattr(cfg, f.name)!r}")
        ns = p.parse_args(argv)
        for f in fields(cls):
            v = getattr(ns, f.name)
            if v is not None:
                setattr(cfg, f.name, cls._conv(f, v))
        cfg.public_url = cfg.public_url.rstrip("/")
        return cfg

    @staticmethod
    def _conv(f, v):
        t = f.type
        if t in ("bool", bool):
            return _bool(v)
        if t in ("int", int):
            return int(v)
        if t in ("float", float):
            return float(v)
        if t in ("list", list):
            return [x.strip() for x in str(v).split(",") if x.strip()]
        return v
