#!/usr/bin/env python3
import argparse
import re
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import quote, unquote, urlsplit
from urllib.request import Request, urlopen

TOOLS_DIR = Path(__file__).resolve().parent
REPOSITORY = "Jankyneering/Waffle_sw"
ASSET_NAMES = {
    "manifest.json",
    "firmware.bin",
    "bootloader.bin",
    "partitions.bin",
    "ota_data_initial.bin",
    "spiffs.bin",
}
TAG_PATTERN = re.compile(
    r"(?:alpha-(?:\d{8}-\d{6}|[A-Za-z0-9][A-Za-z0-9_.-]*-\d{8}-\d{6})"
    r"|(?:nightly|rc)-\d{8}-\d{6}"
    r"|v\d+\.\d+\.\d+(?:[-+][A-Za-z0-9.-]+)?)"
)
MAX_ASSET_SIZE = 4 * 1024 * 1024


class WebUIHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(TOOLS_DIR), **kwargs)

    def end_headers(self):
        if urlsplit(self.path).path.endswith(".html"):
            self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def do_GET(self):
        path = urlsplit(self.path).path
        if path == "/":
            self.send_response(302)
            self.send_header("Location", "/webserial_config.html")
            self.end_headers()
            return
        if path.startswith("/release-assets/"):
            self.serve_release_asset(path)
            return
        super().do_GET()

    def serve_release_asset(self, path):
        parts = path.split("/")
        if len(parts) != 4 or parts[1] != "release-assets":
            self.send_error(404)
            return
        tag, name = unquote(parts[2]), unquote(parts[3])
        if not TAG_PATTERN.fullmatch(tag) or name not in ASSET_NAMES:
            self.send_error(404)
            return

        url = f"https://github.com/{REPOSITORY}/releases/download/{quote(tag, safe='')}/{quote(name, safe='')}"
        request = Request(url, headers={"User-Agent": "Waffle-WebUI/1.0"})
        try:
            with urlopen(request, timeout=60) as response:
                data = response.read(MAX_ASSET_SIZE + 1)
                if len(data) > MAX_ASSET_SIZE:
                    self.send_error(413, "Release asset is too large")
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Content-Type-Options", "nosniff")
                self.end_headers()
                self.wfile.write(data)
        except HTTPError as error:
            self.send_error(error.code, "GitHub release asset is unavailable")
        except (URLError, TimeoutError):
            self.send_error(502, "GitHub download failed")


def main():
    parser = argparse.ArgumentParser(description="Serve the Waffle WebUI on loopback only")
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()
    server = ThreadingHTTPServer(("127.0.0.1", args.port), WebUIHandler)
    print(f"Waffle WebUI: http://127.0.0.1:{args.port}/webserial_config.html")
    print("Press Ctrl+C to stop")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
