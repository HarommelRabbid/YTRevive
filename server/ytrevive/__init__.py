"""YTRevive bridge server."""
import os as _os

# The Vita's HTTP stack sends "Content-Length" twice on some requests (the app adds its
# own on top of sceHttp's). Google tolerated that; aiohttp rejects it with 400 in both
# its C (llhttp) and Python parsers. Use the Python parser everywhere and relax its
# duplicate check for Content-Length (see _patch_aiohttp in app.py).
_os.environ.setdefault("AIOHTTP_NO_EXTENSIONS", "1")

__version__ = "1.4.1"
