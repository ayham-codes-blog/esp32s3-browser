# browser/tools/yt_resolver.py - optional helper. On a PC or phone (Termux): pip install yt-dlp; python yt_resolver.py
# Then type  resolver:http://<that device's IP>:8765  in the browser's address bar.
import re, subprocess, urllib.request
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs

class H(BaseHTTPRequestHandler):
    def do_GET(self):
        vid = parse_qs(urlparse(self.path).query).get("id", [""])[0]
        if not re.fullmatch(r"[\w-]{11}", vid):
            return self.send_error(400)
        try:
            url = subprocess.check_output(["yt-dlp", "-f", "140/18", "-g", "--", "https://youtu.be/" + vid],
                                          text=True, timeout=60).split()[0]
            req = urllib.request.Request(url, headers={"Range": self.headers.get("Range", "bytes=0-")})
            with urllib.request.urlopen(req, timeout=30) as r:
                self.send_response(206 if self.headers.get("Range") else 200)
                self.send_header("Content-Type", "audio/mp4")
                for k in ("Content-Length", "Content-Range"):
                    if r.headers.get(k):
                        self.send_header(k, r.headers[k])
                self.end_headers()
                while chunk := r.read(16384):
                    self.wfile.write(chunk)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            self.send_error(502, type(e).__name__)

ThreadingHTTPServer(("0.0.0.0", 8765), H).serve_forever()
