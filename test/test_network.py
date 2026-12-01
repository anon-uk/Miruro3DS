import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    requests = []
    slow_started = threading.Event()

    def handle(self):
        try:
            super().handle()
        except (BrokenPipeError, ConnectionResetError):
            pass  # The client closed a blocked redirect or canceled mirror.

    def do_GET(self):
        path = urlsplit(self.path).path
        self.requests.append(path)
        redirects = {
            "/relative": "ok",
            "/chain": "/blocked-redirect",
            "/blocked-redirect": "//%61dnxs.COM./blocked",
            "/file": "file:///unused",
        }
        if path in redirects:
            self.send_response(302)
            self.send_header("Location", redirects[path])
            body = b"redirect body that must be skipped"
        else:
            self.send_response(200)
            if path == "/slow" and self.requests.count(path) == 1:
                self.slow_started.set()
                time.sleep(4)
            if path == "/fast":
                assert self.slow_started.wait(3)
            if path == "/slow-subtitles":
                time.sleep(4)
            height = {"/slow": 720, "/fast": 720, "/360": 360, "/480": 480}.get(path)
            body = (
                f"#EXTM3U\n#EXT-X-STREAM-INF:RESOLUTION=640x{height}\nvideo.m3u8\n".encode()
                if height else b"ok"
            )
            if path in ("/japanese-only", "/untagged"):
                language = 'LANGUAGE="ja",' if path == "/japanese-only" else ""
                body = (
                    "#EXTM3U\n"
                    f'#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="audio",{language}NAME="Stereo",URI="audio.m3u8"\n'
                    '#EXT-X-STREAM-INF:BANDWIDTH=10000,RESOLUTION=640x720,AUDIO="audio"\nvideo.m3u8\n'
                ).encode()
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    do_HEAD = do_GET

    def log_message(self, format, *args):
        pass


with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server, tempfile.TemporaryDirectory() as tmp:
    base = f"http://127.0.0.1:{server.server_port}"
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    # Non-local URLs would be recorded by this local proxy if the filter let them through.
    env = dict(os.environ, http_proxy=base, no_proxy="127.0.0.1", NO_PROXY="127.0.0.1")
    try:
        subprocess.run([sys.argv[1], base, str(Path(tmp) / "segment")], env=env, check=True, timeout=15)
        assert "/blocked" not in Handler.requests and "/other-group" not in Handler.requests
        assert "/slow-subtitles" in Handler.requests
    finally:
        server.shutdown()
        thread.join()
