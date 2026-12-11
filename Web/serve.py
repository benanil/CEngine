# Static server for the web build. Threads (SharedArrayBuffer) need the page to be cross origin isolated,
# which plain `python -m http.server` does not do.
# usage: python Web/serve.py Build/Web [port]
import http.server
import os
import sys
from functools import partial


class IsolatedHandler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, ".wasm": "application/wasm", ".data": "application/octet-stream"}

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "Build/Web"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8000
    server = http.server.ThreadingHTTPServer(("127.0.0.1", port), partial(IsolatedHandler, directory=root))
    page = "" if os.path.exists(os.path.join(root, "index.html")) else "CEngine.html"
    print("serving {} at http://localhost:{}/{}".format(root, port, page))
    server.serve_forever()


if __name__ == "__main__":
    main()
