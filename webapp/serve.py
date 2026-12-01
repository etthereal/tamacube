"""Serves the web app on this computer for trying it out: http://127.0.0.1:8210

    python webapp/serve.py

Like `python -m http.server`, but every file is sent with "Cache-Control: no-store", so the browser always runs the newest scripts (the plain
server let Chrome keep old copies of the page's modules after a change, even with Ctrl+F5).
"""
import functools
import http.server
import os

PORT = 8210


class NoCache(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    handler = functools.partial(NoCache, directory=here)
    with http.server.ThreadingHTTPServer(("127.0.0.1", PORT), handler) as server:
        print("Tamacube web app on http://127.0.0.1:%d" % PORT)
        server.serve_forever()
