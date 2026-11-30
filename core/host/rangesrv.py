import http.server, os, sys, re
ROOT = sys.argv[1]
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        path = self.path.split('?')[0]
        if not path.startswith('/r/'):            # googlevideo-style redirect first
            self.send_response(302); self.send_header('Location', '/r' + self.path); self.send_header('Content-Length', '0'); self.end_headers(); return
        fn = os.path.join(ROOT, os.path.basename(path)); data = open(fn, 'rb').read()
        m = re.match(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
        if not m:
            self.send_response(200); self.send_header('Content-Length', str(len(data))); self.end_headers(); self.wfile.write(data); return
        a = int(m.group(1)); b = min(int(m.group(2)) if m.group(2) else len(data) - 1, len(data) - 1)
        if a >= len(data): self.send_response(416); self.send_header('Content-Length', '0'); self.end_headers(); return
        self.send_response(206); self.send_header('Content-Range', f'bytes {a}-{b}/{len(data)}'); self.send_header('Content-Length', str(b - a + 1)); self.end_headers()
        self.wfile.write(data[a:b + 1])
http.server.ThreadingHTTPServer.daemon_threads = True
http.server.ThreadingHTTPServer(('127.0.0.1', 8791), H).serve_forever()
