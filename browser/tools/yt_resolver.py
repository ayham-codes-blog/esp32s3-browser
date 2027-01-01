# browser/tools/yt_resolver.py - optional helper for a PC or phone (Termux): pip install yt-dlp, plus ffmpeg.
# Run  python yt_resolver.py  then type  resolver:http://<that device's IP>:8765  in the browser.
import os, re, shutil, subprocess, tempfile, urllib.request
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs

class H(BaseHTTPRequestHandler):
    def do_GET(self):
        u = urlparse(self.path)
        vid = parse_qs(u.query).get("id", [""])[0]
        if u.path not in ("/stream", "/download") or not re.fullmatch(r"[\w-]{11}", vid):
            return self.send_error(400)
        try:
            (self.stream if u.path == "/stream" else self.download)(vid)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            self.send_error(502, type(e).__name__)

    def head(self, status, kind, extra):
        self.send_response(status)
        self.send_header("Content-Type", kind)
        for k, v in extra.items():
            if v:
                self.send_header(k, v)
        self.end_headers()

    def stream(self, vid):
        url = subprocess.check_output(["yt-dlp", "-f", "140/18", "-g", "--", "https://youtu.be/" + vid],
                                      text=True, timeout=60).split()[0]
        want = self.headers.get("Range")
        req = urllib.request.Request(url, headers={"Range": want or "bytes=0-"})
        with urllib.request.urlopen(req, timeout=30) as r:
            self.head(206 if want else 200, "audio/mp4",
                      {k: r.headers.get(k) for k in ("Content-Length", "Content-Range")})
            shutil.copyfileobj(r, self.wfile, 16384)

    def download(self, vid):
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(["yt-dlp", "-x", "--audio-format", "mp3", "-o", os.path.join(d, "a.%(ext)s"),
                            "--", "https://youtu.be/" + vid], check=True, timeout=110)
            path = os.path.join(d, "a.mp3")
            with open(path, "rb") as f:
                self.head(200, "audio/mpeg", {"Content-Length": str(os.path.getsize(path))})
                shutil.copyfileobj(f, self.wfile, 16384)

ThreadingHTTPServer(("0.0.0.0", 8765), H).serve_forever()
