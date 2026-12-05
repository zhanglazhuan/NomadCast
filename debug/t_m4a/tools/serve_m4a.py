"""Small LAN fixture server: byte ranges, no-range control, optional throttling.

Only serves regular files beneath --directory. No third-party Python packages.
"""
import argparse
import functools
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import re
import time
from urllib.parse import unquote, urlsplit


class M4AHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def __init__(self, *args, directory, no_range=False, kbps=0, **kwargs):
        self.directory = Path(directory).resolve()
        self.no_range = no_range
        self.kbps = kbps
        super().__init__(*args, **kwargs)

    def do_HEAD(self):
        self.serve_file(head=True)

    def do_GET(self):
        self.serve_file(head=False)

    def serve_file(self, head):
        path = (self.directory / unquote(urlsplit(self.path).path).lstrip("/")).resolve()
        if not path.is_relative_to(self.directory) or not path.is_file():
            self.send_error(404)
            return
        with path.open("rb") as source:
            size = source.seek(0, 2)
            first, last = 0, size - 1
            ranged = False
            requested = self.headers.get("Range")
            if requested and not self.no_range:
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", requested)
                if match:
                    first = int(match[1])
                    last = min(int(match[2]), size - 1) if match[2] else size - 1
                if not match or first >= size or first > last:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{size}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                ranged = True
            length = max(0, last - first + 1)
            self.send_response(206 if ranged else 200)
            self.send_header("Content-Type", "audio/mp4")
            self.send_header("Content-Length", str(length))
            self.send_header("Accept-Ranges", "none" if self.no_range else "bytes")
            if ranged:
                self.send_header("Content-Range", f"bytes {first}-{last}/{size}")
            self.end_headers()
            if head:
                return
            source.seek(first)
            remaining = length
            try:
                while remaining:
                    block = source.read(min(4096, remaining))
                    if not block:
                        break
                    self.wfile.write(block)
                    self.wfile.flush()
                    remaining -= len(block)
                    if self.kbps:
                        time.sleep(len(block) / (self.kbps * 1024))
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass  # Expected when Extractor jumps to another offset.


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, required=True)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--no-range", action="store_true")
    parser.add_argument("--kbps", type=float, default=0, help="KiB per second; 0 = unlimited")
    args = parser.parse_args()
    if not args.directory.is_dir() or args.kbps < 0:
        parser.error("directory must exist and kbps must be nonnegative")
    handler = functools.partial(M4AHandler, directory=args.directory,
                                no_range=args.no_range, kbps=args.kbps)
    server = ThreadingHTTPServer((args.bind, args.port), handler)
    print(f"Serving {args.directory.resolve()} on {args.bind}:{args.port}; Range={not args.no_range}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
