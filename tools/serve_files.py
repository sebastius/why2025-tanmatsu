#!/usr/bin/env python3
"""Serve a folder over HTTP for the SD Fetch app, with Range requests so that a broken download goes on where it
stopped (python -m http.server cannot do that).

Usage: serve_files.py <folder> [port] [address]      (default port 8000, all addresses)
Prints a fetch.txt for every file, with this computer's address, to copy to /sd/fetch/fetch.txt.
"""
import http.server
import os
import pathlib
import re
import socket
import sys
import urllib.parse


class Handler(http.server.SimpleHTTPRequestHandler):
    def send_head(self):
        path = self.translate_path(self.path)
        if os.path.isdir(path):
            return super().send_head()
        try:
            f = open(path, "rb")
        except OSError:
            self.send_error(404)
            return None
        size = os.fstat(f.fileno()).st_size
        m = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        start, end = 0, size - 1
        if m:
            start = int(m.group(1))
            if m.group(2):
                end = min(int(m.group(2)), size - 1)
            if start > end:
                self.send_error(416)
                f.close()
                return None
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        else:
            self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        self.end_headers()
        f.seek(start)
        self.range_left = end - start + 1
        return f

    def copyfile(self, source, outputfile):
        left = getattr(self, "range_left", None)
        while left is None or left > 0:
            chunk = source.read(65536 if left is None else min(65536, left))
            if not chunk:
                break
            outputfile.write(chunk)
            if left is not None:
                left -= len(chunk)


def main():
    root = pathlib.Path(sys.argv[1]).resolve()
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8000
    addr = sys.argv[3] if len(sys.argv) > 3 else ""
    host = addr or socket.gethostbyname(socket.gethostname())
    try:  # the address other machines reach this one on
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.0.2.1", 9))
            host = addr or s.getsockname()[0]
    except OSError:
        pass
    print("# fetch.txt for /sd/fetch/fetch.txt:")
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            print(f"http://{host}:{port}/{urllib.parse.quote(rel)} /{rel}")
    os.chdir(root)
    http.server.ThreadingHTTPServer((addr, port), Handler).serve_forever()


if __name__ == "__main__":
    main()
