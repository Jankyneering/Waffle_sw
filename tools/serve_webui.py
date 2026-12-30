import argparse
import argparse
import hashlib
import http.client
import json
import os
import queue
import re
import socket
import tempfile
import threading
import time
from datetime import datetime, timezone
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import quote, unquote, urlsplit
from urllib.request import Request, urlopen

TOOLS_DIR = Path(__file__).resolve().parent
BUILTIN_HTML = TOOLS_DIR / "webserial_config.html"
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
REPOSITORY_PATTERN = re.compile(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+")
CHANNEL_BRANCHES = {"release": "main", "nightly": "dev"}
CHANNELS = ("off", *CHANNEL_BRANCHES)
MAX_ASSET_SIZE = 4 * 1024 * 1024
MAX_WEBUI_SIZE = 2 * 1024 * 1024
MAX_SETTINGS_BYTES = 4096
DOWNLOAD_TIMEOUT_SECONDS = 30
DEFAULT_ALLOWED_HOSTS = "127.0.0.1,localhost,::1"


def utc_now():
    return datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def atomic_write(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=path.name + ".", suffix=".tmp", dir=path.parent
    )
    temporary = Path(temporary_name)
    try:
        with os.fdopen(descriptor, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, path)
        if os.name == "posix":
            directory_flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
            directory_descriptor = os.open(path.parent, directory_flags)
            try:
                os.fsync(directory_descriptor)
            finally:
                os.close(directory_descriptor)
    finally:
        if temporary.exists():
            temporary.unlink()


def atomic_write_json(path, value):
    atomic_write(path, (json.dumps(value, indent=2, sort_keys=True) + "\n").encode("utf-8"))


def read_json(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}


def validate_webui(data):
    if len(data) > MAX_WEBUI_SIZE:
        raise ValueError(f"WebUI exceeds the {MAX_WEBUI_SIZE}-byte download limit")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as error:
        raise ValueError("WebUI download is not valid UTF-8") from error
    lowered = text.lower()
    if "<html" not in lowered or "</html>" not in lowered or "serial" not in lowered:
        raise ValueError("Downloaded content is not a recognizable Waffle WebUI HTML file")


def hostname_from_authority(value):
    value = (value or "").strip()
    if not value or any(character in value for character in "/\\@?#"):
        return None
    try:
        parsed = urlsplit("//" + value)
        if parsed.path or parsed.query or parsed.fragment or parsed.username is not None:
            return None
        _ = parsed.port
        return parsed.hostname.lower() if parsed.hostname else None
    except ValueError:
        return None


def parse_allowed_hosts(value):
    hosts = set()
    for item in value.split(","):
        item = item.strip()
        if item == "::1":
            hosts.add(item)
            continue
        hostname = hostname_from_authority(item)
        if hostname:
            hosts.add(hostname)
    return hosts


def origin_hostname(value):
    try:
        parsed = urlsplit(value or "")
        if parsed.scheme not in ("http", "https") or not parsed.netloc:
            return None
        _ = parsed.port
        return parsed.hostname.lower() if parsed.hostname else None
    except ValueError:
        return None


class WebUIUpdater:
    def __init__(self, data_dir, repository=REPOSITORY, channel="off", interval_seconds=900):
        if not REPOSITORY_PATTERN.fullmatch(repository):
            raise ValueError("Repository must use owner/name format")
        if channel not in CHANNELS:
            raise ValueError(f"Unknown WebUI channel: {channel}")
        if int(interval_seconds) < 1:
            raise ValueError("Update interval must be at least one second")

        self.data_dir = Path(data_dir)
        self.settings_path = self.data_dir / "settings.json"
        self.status_path = self.data_dir / "status.json"
        self.html_path = self.data_dir / "webserial_config.html"
        self.repository = repository
        self.interval_seconds = int(interval_seconds)

        self._lock = threading.RLock()
        self._check_lock = threading.Lock()
        self._wake = threading.Event()
        self._stop = threading.Event()
        self._thread = None
        self._generation = 0
        self._channel = channel
        self._update_in_progress = False
        self._active_path = BUILTIN_HTML
        self._active_source = "builtin"
        self._active_channel = None
        self._active_repository = None
        self._active_sha256 = sha256_bytes(BUILTIN_HTML.read_bytes())
        self._active_updated_at = None
        self._etag = None
        self._last_modified = None
        self._last_check_at = None
        self._last_success_at = None
        self._last_error = None
        self._active_connections = {}
        self._persistent = False
        self._load_persistent_state()
        if self._channel != "off" or self.data_dir.exists():
            self._probe_writable()

    def _probe_writable(self):
        try:
            self.data_dir.mkdir(parents=True, exist_ok=True)
            descriptor, temporary_name = tempfile.mkstemp(
                prefix=".write-test.", dir=self.data_dir
            )
            os.close(descriptor)
            Path(temporary_name).unlink()
        except OSError as error:
            self._persistent = False
            raise OSError(
                f"WebUI data directory {self.data_dir} is not writable by UID "
                f"{os.getuid()}: {error}"
            ) from error
        self._persistent = True

    def _load_persistent_state(self):
        settings = read_json(self.settings_path)
        saved_channel = settings.get("channel")
        if saved_channel is not None:
            if saved_channel not in CHANNELS:
                raise ValueError(f"Invalid channel in {self.settings_path}")
            self._channel = saved_channel

        status = read_json(self.status_path)
        if not self.html_path.is_file():
            return
        try:
            data = self.html_path.read_bytes()
            validate_webui(data)
        except (OSError, ValueError) as error:
            print(f"Ignoring invalid saved WebUI: {error}", flush=True)
            return

        self._active_path = self.html_path
        self._active_source = "download"
        actual_digest = sha256_bytes(data)
        metadata_matches = status.get("activeSha256") == actual_digest
        saved_active_channel = status.get("activeChannel")
        if metadata_matches and saved_active_channel in CHANNEL_BRANCHES:
            self._active_channel = saved_active_channel
            self._active_updated_at = status.get("activeUpdatedAt")
            saved_repository = status.get("activeRepository")
            if REPOSITORY_PATTERN.fullmatch(saved_repository or ""):
                self._active_repository = saved_repository
            self._last_check_at = status.get("lastCheckAt")
            self._last_success_at = status.get("lastSuccessAt")
            self._last_error = status.get("lastError")
        self._active_sha256 = actual_digest
        validators_match = (
            metadata_matches
            and saved_active_channel == self._channel
            and self._active_repository == self.repository
        )
        if validators_match:
            self._etag = status.get("etag")
            self._last_modified = status.get("lastModified")

    def source_url(self, channel=None):
        with self._lock:
            selected = self._channel if channel is None else channel
        branch = CHANNEL_BRANCHES.get(selected)
        if branch is None:
            return None
        repository = quote(self.repository, safe="/")
        return f"https://raw.githubusercontent.com/{repository}/{quote(branch, safe='')}/tools/webserial_config.html"

    def active_html_path(self):
        with self._lock:
            return self._active_path

    def status(self):
        with self._lock:
            return {
                "channel": self._channel,
                "autoUpdate": self._channel != "off",
                "updateIntervalSeconds": self.interval_seconds,
                "repository": self.repository,
                "sourceBranch": CHANNEL_BRANCHES.get(self._channel),
                "sourceUrl": self.source_url(),
                "activeSource": self._active_source,
                "activeChannel": self._active_channel,
                "activeRepository": self._active_repository,
                "activeSha256": self._active_sha256,
                "activeUpdatedAt": self._active_updated_at,
                "etag": self._etag,
                "lastModified": self._last_modified,
                "lastCheckAt": self._last_check_at,
                "lastSuccessAt": self._last_success_at,
                "lastError": self._last_error,
                "updateInProgress": self._update_in_progress,
                "persistent": self._persistent,
            }

    @staticmethod
    def _close_connection(connection):
        sock = getattr(connection, "sock", None)
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        try:
            connection.close()
        except OSError:
            pass

    def set_channel(self, channel):
        if channel not in CHANNELS:
            raise ValueError(f"Unknown WebUI channel: {channel}")
        with self._lock:
            self._probe_writable()
            changed = channel != self._channel
            atomic_write_json(self.settings_path, {"channel": channel})
            if changed:
                self._channel = channel
                self._generation += 1
                self._etag = None
                self._last_modified = None
                self._last_error = None
                for connection in list(self._active_connections.values()):
                    self._close_connection(connection)
                self._save_status_locked()
            self._wake.set()
            return self.status()

    def start(self):
        with self._lock:
            if self._thread is not None and self._thread.is_alive():
                return
            self._thread = threading.Thread(target=self._run, name="webui-updater", daemon=True)
            self._thread.start()

    def stop(self):
        self._stop.set()
        self._wake.set()
        with self._lock:
            thread = self._thread
            connections = list(self._active_connections.values())
        for connection in connections:
            self._close_connection(connection)
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=5)
            if thread.is_alive():
                print("WebUI updater thread did not stop within five seconds", flush=True)

    def _run(self):
        while not self._stop.is_set():
            with self._lock:
                enabled = self._channel != "off"
            if enabled:
                try:
                    self.check_once()
                except Exception as error:
                    with self._lock:
                        self._update_in_progress = False
                        self._last_error = f"Updater worker error: {error}"[:500]
                        self._save_status_locked()
                    print(f"WebUI updater worker error: {error}", flush=True)
            self._wake.wait(self.interval_seconds)
            self._wake.clear()

    def _save_status_locked(self):
        status = self.status()
        try:
            atomic_write_json(self.status_path, status)
        except OSError as error:
            print(f"Could not persist WebUI updater status: {error}", flush=True)

    @staticmethod
    def _set_download_timeout(connection, deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(
                f"WebUI download exceeded {DOWNLOAD_TIMEOUT_SECONDS} seconds"
            )
        connection.timeout = remaining
        if connection.sock is not None:
            connection.sock.settimeout(remaining)

    def _download(self, url, headers, generation):
        results = queue.Queue(maxsize=1)

        def run_download():
            try:
                results.put(
                    (True, self._download_blocking(url, headers, generation))
                )
            except Exception as error:
                results.put((False, error))

        thread = threading.Thread(
            target=run_download, name="webui-download", daemon=True
        )
        thread.start()
        deadline = time.monotonic() + DOWNLOAD_TIMEOUT_SECONDS
        while True:
            with self._lock:
                stale = generation != self._generation
                connection = self._active_connections.get(thread.ident)
            if stale or self._stop.is_set():
                if connection is not None:
                    self._close_connection(connection)
                if stale:
                    raise ValueError("WebUI download is stale")
                raise http.client.HTTPException("WebUI updater stopped")
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                if connection is not None:
                    self._close_connection(connection)
                raise TimeoutError(
                    f"WebUI download exceeded {DOWNLOAD_TIMEOUT_SECONDS} seconds"
                )
            thread.join(min(0.1, remaining))
            if not thread.is_alive():
                try:
                    succeeded, payload = results.get_nowait()
                except queue.Empty as error:
                    raise http.client.HTTPException(
                        "WebUI downloader stopped unexpectedly"
                    ) from error
                if succeeded:
                    return payload
                raise payload

    def _download_blocking(self, url, headers, generation):
        parsed = urlsplit(url)
        if (
            parsed.scheme != "https"
            or not parsed.hostname
            or parsed.username is not None
            or parsed.password is not None
        ):
            raise ValueError("WebUI updates require a valid HTTPS URL")
        connection = http.client.HTTPSConnection(
            parsed.hostname,
            parsed.port or 443,
            timeout=DOWNLOAD_TIMEOUT_SECONDS,
        )
        response = None
        connection_key = threading.current_thread().ident
        deadline = time.monotonic() + DOWNLOAD_TIMEOUT_SECONDS
        try:
            with self._lock:
                if generation != self._generation:
                    raise ValueError("WebUI download is stale")
                if self._stop.is_set():
                    raise http.client.HTTPException("WebUI updater stopped")
                self._active_connections[connection_key] = connection
            path = parsed.path or "/"
            if parsed.query:
                path += "?" + parsed.query
            self._set_download_timeout(connection, deadline)
            connection.request("GET", path, headers=headers)
            self._set_download_timeout(connection, deadline)
            response = connection.getresponse()
            if response.status == 304:
                self._set_download_timeout(connection, deadline)
                response.read()
                return None, response.headers
            if response.status != 200:
                raise HTTPError(
                    url, response.status, response.reason, response.headers, response
                )

            chunks = []
            size = 0
            while True:
                self._set_download_timeout(connection, deadline)
                chunk = response.read(65536)
                if not chunk:
                    break
                size += len(chunk)
                if size > MAX_WEBUI_SIZE:
                    raise ValueError(
                        f"WebUI exceeds the {MAX_WEBUI_SIZE}-byte download limit"
                    )
                chunks.append(chunk)
            return b"".join(chunks), response.headers
        finally:
            if response is not None:
                response.close()
            self._close_connection(connection)
            with self._lock:
                if self._active_connections.get(connection_key) is connection:
                    del self._active_connections[connection_key]

    def check_once(self):
        if not self._check_lock.acquire(blocking=False):
            return "busy"
        try:
            with self._lock:
                if self._channel == "off":
                    return "disabled"
                channel = self._channel
                generation = self._generation
                url = self.source_url(channel)
                etag = self._etag
                last_modified = self._last_modified
                self._update_in_progress = True
                self._last_check_at = utc_now()
                self._last_error = None

            result = "error"
            try:
                self._probe_writable()
                headers = {
                    "User-Agent": "Waffle-WebUI-Updater/1.0",
                    "Accept": "text/html",
                }
                if etag:
                    headers["If-None-Match"] = etag
                if last_modified:
                    headers["If-Modified-Since"] = last_modified
                data, response_headers = self._download(url, headers, generation)
                if data is None:
                    with self._lock:
                        if generation == self._generation:
                            self._last_success_at = utc_now()
                            result = "unchanged"
                        else:
                            result = "stale"
                    return result
                validate_webui(data)
                digest = sha256_bytes(data)
                with self._lock:
                    if generation != self._generation:
                        result = "stale"
                    else:
                        atomic_write(self.html_path, data)
                        self._active_path = self.html_path
                        self._active_source = "download"
                        self._active_channel = channel
                        self._active_repository = self.repository
                        self._active_sha256 = digest
                        self._active_updated_at = utc_now()
                        self._etag = response_headers.get("ETag")
                        self._last_modified = response_headers.get("Last-Modified")
                        self._last_success_at = utc_now()
                        result = "updated"
                return result
            except (
                HTTPError,
                URLError,
                http.client.HTTPException,
                TimeoutError,
                OSError,
                ValueError,
            ) as error:
                with self._lock:
                    if generation == self._generation:
                        self._last_error = str(error)[:500]
                        result = "error"
                    else:
                        result = "stale"
                return result
            finally:
                with self._lock:
                    self._update_in_progress = False
                    self._save_status_locked()
        finally:
            self._check_lock.release()


class WebUIHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, updater, allowed_hosts=None):
        self.updater = updater
        self.allowed_hosts = set(
            allowed_hosts or parse_allowed_hosts(DEFAULT_ALLOWED_HOSTS)
        )
        super().__init__(address, WebUIHandler)


class WebUIHandler(SimpleHTTPRequestHandler):
    server_version = "WaffleWebUI/1.0"

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(TOOLS_DIR), **kwargs)

    def end_headers(self):
        path = urlsplit(self.path).path
        if path.endswith(".html") or path.startswith("/api/"):
            self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Content-Security-Policy", "frame-ancestors 'none'")
        super().end_headers()

    def _send_bytes(self, status, content_type, data, include_body=True):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if include_body:
            self.wfile.write(data)

    def _send_json(self, value, status=200, include_body=True):
        data = (json.dumps(value, sort_keys=True) + "\n").encode("utf-8")
        self._send_bytes(
            status, "application/json; charset=utf-8", data, include_body
        )

    def _request_allowed(self):
        host = hostname_from_authority(self.headers.get("Host"))
        if host not in self.server.allowed_hosts:
            self.send_error(403, "Host is not allowed; configure WEBUI_ALLOWED_HOSTS")
            return False
        origin = self.headers.get("Origin")
        if origin and origin_hostname(origin) not in self.server.allowed_hosts:
            self.send_error(403, "Origin is not allowed; configure WEBUI_ALLOWED_HOSTS")
            return False
        return True

    def do_GET(self):
        if not self._request_allowed():
            return
        path = urlsplit(self.path).path
        if path == "/":
            self.send_response(302)
            self.send_header("Location", "/webserial_config.html")
            self.end_headers()
            return
        if path == "/api/webui/status":
            self._send_json(self.server.updater.status())
            return
        if path in ("/index.html", "/webserial_config.html"):
            self.serve_webui_html()
            return
        if path.startswith("/release-assets/"):
            self.serve_release_asset(path)
            return
        super().do_GET()

    def do_HEAD(self):
        if not self._request_allowed():
            return
        path = urlsplit(self.path).path
        if path == "/":
            self.send_response(302)
            self.send_header("Location", "/webserial_config.html")
            self.end_headers()
            return
        if path == "/api/webui/status":
            self._send_json(self.server.updater.status(), include_body=False)
            return
        if path in ("/index.html", "/webserial_config.html"):
            self.serve_webui_html(include_body=False)
            return
        super().do_HEAD()

    def do_POST(self):
        if not self._request_allowed():
            return
        path = urlsplit(self.path).path
        if path != "/api/webui/settings":
            self.send_error(404)
            return
        if self.headers.get_content_type() != "application/json":
            self.send_error(415, "Settings require application/json")
            return
        try:
            length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            self.send_error(411, "Content-Length required")
            return
        if length < 0 or length > MAX_SETTINGS_BYTES:
            self.send_error(413, "Settings body is too large")
            return
        try:
            value = json.loads(self.rfile.read(length).decode("utf-8"))
            if not isinstance(value, dict) or set(value) != {"channel"}:
                raise ValueError("Expected exactly one channel field")
            status = self.server.updater.set_channel(value["channel"])
        except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as error:
            self._send_json({"error": str(error)}, status=400)
            return
        except OSError as error:
            self._send_json({"error": f"Could not persist settings: {error}"}, status=500)
            return
        self._send_json(status, status=202)

    def serve_webui_html(self, include_body=True):
        path = self.server.updater.active_html_path()
        try:
            data = path.read_bytes()
        except OSError:
            self.send_error(404, "WebUI HTML is unavailable")
            return
        self._send_bytes(
            200, "text/html; charset=utf-8", data, include_body=include_body
        )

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
            try:
                self.send_error(error.code, "GitHub release asset is unavailable")
            finally:
                error.close()
        except (URLError, TimeoutError, http.client.HTTPException, OSError):
            self.send_error(502, "GitHub download failed")


def main():
    parser = argparse.ArgumentParser(description="Serve and automatically update the Waffle WebUI")
    parser.add_argument("--host", default=os.environ.get("WEBUI_HOST", "127.0.0.1"))
    parser.add_argument("--port", type=int, default=int(os.environ.get("WEBUI_PORT", "8000")))
    parser.add_argument(
        "--data-dir",
        type=Path,
        default=Path(os.environ.get("WEBUI_DATA_DIR", str(TOOLS_DIR / ".webui-data"))),
    )
    parser.add_argument(
        "--channel",
        choices=CHANNELS,
        default=os.environ.get("WEBUI_CHANNEL", "off"),
    )
    parser.add_argument(
        "--update-interval",
        type=int,
        default=int(os.environ.get("WEBUI_UPDATE_INTERVAL_SECONDS", "900")),
    )
    parser.add_argument("--repository", default=os.environ.get("WEBUI_REPOSITORY", REPOSITORY))
    parser.add_argument(
        "--allowed-hosts",
        default=os.environ.get("WEBUI_ALLOWED_HOSTS", DEFAULT_ALLOWED_HOSTS),
        help="Comma-separated hostnames accepted in Host and Origin headers",
    )
    args = parser.parse_args()
    if args.update_interval < 1:
        parser.error("--update-interval must be at least one second")
    allowed_hosts = parse_allowed_hosts(args.allowed_hosts)
    if not allowed_hosts:
        parser.error("--allowed-hosts must contain at least one valid hostname")

    try:
        updater = WebUIUpdater(
            args.data_dir,
            repository=args.repository,
            channel=args.channel,
            interval_seconds=args.update_interval,
        )
    except (OSError, ValueError) as error:
        parser.error(str(error))

    server = WebUIHTTPServer((args.host, args.port), updater, allowed_hosts)
    updater.start()
    display_host = "127.0.0.1" if args.host in ("0.0.0.0", "::") else args.host
    print(
        f"Waffle WebUI: http://{display_host}:{args.port}/webserial_config.html "
        f"(channel={updater.status()['channel']}, interval={args.update_interval}s)",
        flush=True,
    )
    if args.host not in ("127.0.0.1", "::1"):
        print("Remote access is unauthenticated; use only a trusted SSH tunnel or HTTPS proxy", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        updater.stop()


if __name__ == "__main__":
    main()
