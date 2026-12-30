import hashlib
import http.client
import importlib.util
import json
import tempfile
import threading
import time
import unittest
from collections import Counter
from html.parser import HTMLParser
from pathlib import Path
from unittest import mock
from urllib.error import HTTPError
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("serve_webui", ROOT / "tools" / "serve_webui.py")
serve_webui = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(serve_webui)

ORIGINAL_HTML = b'<html lang="en"><head><title>Original</title></head><body>WebSerial serial</body></html>'
UPDATED_HTML = b'<html lang="en"><head><title>Updated</title></head><body>WebSerial serial updated</body></html>'
OTHER_HTML = b'<html lang="en"><head><title>Other</title></head><body>WebSerial serial other</body></html>'


class FakeSocket:
    def __init__(self):
        self.timeouts = []
        self.shutdown_calls = []

    def settimeout(self, value):
        self.timeouts.append(value)

    def shutdown(self, how):
        self.shutdown_calls.append(how)


class FakeDownloadResponse:
    def __init__(self, data=b"x", status=200):
        self.data = data
        self.status = status
        self.reason = "OK"
        self.headers = {}
        self.closed = False

    def read(self, limit=-1):
        data = self.data if limit < 0 else self.data[:limit]
        self.data = self.data[len(data):]
        return data

    def close(self):
        self.closed = True


class FakeConnection:
    def __init__(self, response=None, block=False):
        self.response = response
        self.block = block
        self.sock = FakeSocket()
        self.timeout = 30
        self.request_started = threading.Event()
        self.closed = threading.Event()

    def request(self, method, path, headers):
        self.request_started.set()

    def getresponse(self):
        if self.block:
            self.closed.wait(2)
            raise http.client.HTTPException("connection closed")
        return self.response

    def close(self):
        self.closed.set()


class UpdaterTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.data_dir = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def updater(self, channel="release", repository=serve_webui.REPOSITORY):
        return serve_webui.WebUIUpdater(
            self.data_dir,
            repository=repository,
            channel=channel,
            interval_seconds=900,
        )

    def wait_for(self, predicate, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.01)
        self.fail("Condition was not met before the test timeout")

    def test_release_download_is_atomic_and_persistent(self):
        updater = self.updater()
        headers = {"ETag": '"v1"', "Last-Modified": "yesterday"}
        with mock.patch.object(
            updater, "_download", return_value=(UPDATED_HTML, headers)
        ) as download:
            self.assertEqual(updater.check_once(), "updated")

        url, request_headers, generation = download.call_args.args
        self.assertIn("/main/tools/webserial_config.html", url)
        self.assertEqual(request_headers["Accept"], "text/html")
        self.assertEqual(generation, 0)
        self.assertEqual((self.data_dir / "webserial_config.html").read_bytes(), UPDATED_HTML)
        status = updater.status()
        self.assertEqual(status["activeSource"], "download")
        self.assertEqual(status["activeChannel"], "release")
        self.assertEqual(status["activeRepository"], serve_webui.REPOSITORY)
        self.assertEqual(status["activeSha256"], hashlib.sha256(UPDATED_HTML).hexdigest())
        self.assertIsNone(status["lastError"])
        self.assertFalse(status["updateInProgress"])
        self.assertTrue(status["persistent"])
        self.assertEqual(updater.active_html_path(), self.data_dir / "webserial_config.html")

        restored = self.updater(channel="off")
        self.assertEqual(restored.active_html_path(), self.data_dir / "webserial_config.html")
        self.assertEqual(restored.status()["activeChannel"], "release")
        self.assertEqual(restored.active_html_path().read_bytes(), UPDATED_HTML)
        self.assertFalse(list(self.data_dir.glob("*.tmp")))

    def test_saved_channel_overrides_environment(self):
        updater = self.updater(channel="off")
        updater.set_channel("nightly")
        self.assertEqual(
            json.loads((self.data_dir / "settings.json").read_text()),
            {"channel": "nightly"},
        )

        restored = self.updater(channel="release")
        self.assertEqual(restored.status()["channel"], "nightly")
        self.assertEqual(restored.status()["sourceBranch"], "dev")
        self.assertIn("/dev/tools/webserial_config.html", restored.source_url())

    def test_same_channel_save_is_persistent(self):
        updater = self.updater(channel="release")
        updater.set_channel("release")
        self.assertEqual(
            json.loads((self.data_dir / "settings.json").read_text()),
            {"channel": "release"},
        )

        restored = self.updater(channel="nightly")
        self.assertEqual(restored.status()["channel"], "release")

    def test_not_modified_uses_validators_and_preserves_html(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            return_value=(UPDATED_HTML, {"ETag": '"v1"'}),
        ):
            self.assertEqual(updater.check_once(), "updated")

        updater = self.updater()  # Verify validators survive a process restart.
        with mock.patch.object(
            updater, "_download", return_value=(None, {})
        ) as download:
            self.assertEqual(updater.check_once(), "unchanged")
        _, headers, _ = download.call_args.args
        self.assertEqual(headers["If-None-Match"], '"v1"')
        self.assertEqual((self.data_dir / "webserial_config.html").read_bytes(), UPDATED_HTML)
        self.assertIsNotNone(updater.status()["lastSuccessAt"])

    def test_invalid_update_preserves_previous_html(self):
        updater = self.updater()
        with mock.patch.object(
            updater, "_download", return_value=(UPDATED_HTML, {})
        ):
            self.assertEqual(updater.check_once(), "updated")
        previous_hash = updater.status()["activeSha256"]

        with mock.patch.object(
            updater,
            "_download",
            return_value=(b"<html><body>not a WebUI</body></html>", {}),
        ):
            self.assertEqual(updater.check_once(), "error")
        self.assertEqual((self.data_dir / "webserial_config.html").read_bytes(), UPDATED_HTML)
        self.assertEqual(updater.status()["activeSha256"], previous_hash)
        self.assertIn("recognizable", updater.status()["lastError"])

    def test_oversized_update_is_rejected(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            return_value=(b"x" * (serve_webui.MAX_WEBUI_SIZE + 1), {}),
        ):
            self.assertEqual(updater.check_once(), "error")
        self.assertFalse((self.data_dir / "webserial_config.html").exists())
        self.assertIn("download limit", updater.status()["lastError"])

    def test_incomplete_read_is_reported_and_next_check_succeeds(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            side_effect=http.client.IncompleteRead(b"partial"),
        ):
            self.assertEqual(updater.check_once(), "error")
        self.assertIn("IncompleteRead", updater.status()["lastError"])

        with mock.patch.object(
            updater, "_download", return_value=(UPDATED_HTML, {})
        ):
            self.assertEqual(updater.check_once(), "updated")
        self.assertIsNone(updater.status()["lastError"])

    def test_worker_wakes_for_same_channel_save_and_survives_errors(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            side_effect=[http.client.IncompleteRead(b"partial"), (UPDATED_HTML, {})],
        ) as download:
            updater.start()
            try:
                self.wait_for(lambda: updater.status()["lastError"] is not None)
                updater.set_channel("release")
                self.wait_for(lambda: updater.status()["activeSource"] == "download")
                self.assertEqual(download.call_count, 2)
                self.assertIsNone(updater.status()["lastError"])
            finally:
                updater.stop()
        self.assertFalse(updater._thread.is_alive())

    def test_stale_download_cannot_replace_new_channel(self):
        updater = self.updater()
        started = threading.Event()
        finish = threading.Event()
        results = []

        def blocked_download(url, headers, generation):
            started.set()
            if not finish.wait(2):
                raise TimeoutError("test download was not released")
            return UPDATED_HTML, {}

        with mock.patch.object(updater, "_download", side_effect=blocked_download):
            thread = threading.Thread(target=lambda: results.append(updater.check_once()))
            thread.start()
            self.assertTrue(started.wait(2))
            updater.set_channel("nightly")
            finish.set()
            thread.join(timeout=2)

        self.assertFalse(thread.is_alive())
        self.assertEqual(results, ["stale"])
        self.assertEqual(updater.status()["channel"], "nightly")
        self.assertEqual(updater.status()["activeSource"], "builtin")

    def test_restart_hash_mismatch_discards_stale_metadata_and_validators(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            return_value=(UPDATED_HTML, {"ETag": '"v1"', "Last-Modified": "yesterday"}),
        ):
            self.assertEqual(updater.check_once(), "updated")

        # Simulate a crash after the HTML rename but before the status rename.
        (self.data_dir / "webserial_config.html").write_bytes(OTHER_HTML)
        restored = self.updater()
        status = restored.status()
        self.assertEqual(status["activeSource"], "download")
        self.assertEqual(status["activeSha256"], hashlib.sha256(OTHER_HTML).hexdigest())
        self.assertIsNone(status["activeChannel"])
        self.assertIsNone(status["activeRepository"])
        self.assertIsNone(status["etag"])
        self.assertIsNone(status["lastModified"])

        with mock.patch.object(
            restored, "_download", return_value=(None, {})
        ) as download:
            self.assertEqual(restored.check_once(), "unchanged")
        _, headers, _ = download.call_args.args
        self.assertNotIn("If-None-Match", headers)
        self.assertNotIn("If-Modified-Since", headers)

    def test_channel_change_discards_old_validators_across_restart(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            return_value=(UPDATED_HTML, {"ETag": '"v1"'}),
        ):
            self.assertEqual(updater.check_once(), "updated")
        updater.set_channel("nightly")

        restored = self.updater(channel="release")
        self.assertEqual(restored.status()["channel"], "nightly")
        self.assertEqual(restored.status()["activeChannel"], "release")
        self.assertIsNone(restored.status()["etag"])
        with mock.patch.object(
            restored, "_download", return_value=(None, {})
        ) as download:
            self.assertEqual(restored.check_once(), "unchanged")
        _, headers, _ = download.call_args.args
        self.assertNotIn("If-None-Match", headers)

    def test_repository_change_discards_old_validators(self):
        updater = self.updater()
        with mock.patch.object(
            updater,
            "_download",
            return_value=(UPDATED_HTML, {"ETag": '"v1"'}),
        ):
            self.assertEqual(updater.check_once(), "updated")

        restored = self.updater(repository="Example/Other")
        self.assertEqual(restored.status()["activeRepository"], serve_webui.REPOSITORY)
        self.assertIsNone(restored.status()["etag"])
        with mock.patch.object(
            restored, "_download", return_value=(None, {})
        ) as download:
            self.assertEqual(restored.check_once(), "unchanged")
        _, headers, _ = download.call_args.args
        self.assertNotIn("If-None-Match", headers)

    def test_disabled_updater_does_not_download(self):
        updater = self.updater(channel="off")
        with mock.patch.object(updater, "_download") as download:
            self.assertEqual(updater.check_once(), "disabled")
        download.assert_not_called()

    def test_invalid_channel_is_rejected_without_persisting(self):
        updater = self.updater(channel="off")
        with self.assertRaises(ValueError):
            updater.set_channel("invalid")
        self.assertFalse((self.data_dir / "settings.json").exists())

    def test_persistence_is_probed_when_explicitly_enabled(self):
        data_dir = self.data_dir / "new" / "nested"
        updater = serve_webui.WebUIUpdater(data_dir, channel="off")
        self.assertFalse(data_dir.exists())
        self.assertFalse(updater.status()["persistent"])

        updater.set_channel("off")
        self.assertTrue((data_dir / "settings.json").is_file())
        self.assertTrue(updater.status()["persistent"])

    def test_unwritable_data_directory_fails_startup_clearly(self):
        with mock.patch.object(
            serve_webui.tempfile,
            "mkstemp",
            side_effect=PermissionError("denied"),
        ):
            with self.assertRaises(OSError) as raised:
                self.updater()
        message = str(raised.exception)
        self.assertIn(str(self.data_dir), message)
        self.assertIn("UID", message)
        self.assertIn("denied", message)

    def test_channel_change_closes_active_download(self):
        updater = self.updater()
        connection = FakeConnection(block=True)
        errors = []

        def download():
            try:
                updater._download("https://example.invalid/webui", {}, 0)
            except Exception as error:
                errors.append(error)

        with mock.patch.object(
            serve_webui.http.client, "HTTPSConnection", return_value=connection
        ):
            thread = threading.Thread(target=download)
            thread.start()
            self.assertTrue(connection.request_started.wait(2))
            updater.set_channel("nightly")
            thread.join(timeout=2)

        self.assertFalse(thread.is_alive())
        self.assertTrue(connection.closed.is_set())
        self.assertTrue(connection.sock.shutdown_calls)
        self.assertIsInstance(errors[0], (ValueError, http.client.HTTPException))

    def test_overlapping_downloads_track_connections_independently(self):
        updater = self.updater()
        first = FakeConnection(block=True)
        second = FakeConnection(block=True)
        errors = []

        def download():
            try:
                updater._download_blocking("https://example.invalid/webui", {}, 0)
            except Exception as error:
                errors.append(error)

        with mock.patch.object(
            serve_webui.http.client,
            "HTTPSConnection",
            side_effect=[first, second],
        ):
            first_thread = threading.Thread(target=download)
            first_thread.start()
            self.assertTrue(first.request_started.wait(2))
            second_thread = threading.Thread(target=download)
            second_thread.start()
            self.assertTrue(second.request_started.wait(2))
            self.assertEqual(len(updater._active_connections), 2)

            updater._close_connection(first)
            first_thread.join(timeout=1)
            self.assertFalse(first_thread.is_alive())
            self.assertNotIn(first, updater._active_connections.values())
            self.assertIn(second, updater._active_connections.values())

            updater.set_channel("nightly")
            second_thread.join(timeout=1)
            self.assertFalse(second_thread.is_alive())

        self.assertEqual(len(errors), 2)
        self.assertEqual(updater._active_connections, {})

    def test_blocking_download_has_a_total_deadline(self):
        updater = self.updater()
        connection = FakeConnection(response=FakeDownloadResponse(b"x"))
        with (
            mock.patch.object(
                serve_webui.http.client, "HTTPSConnection", return_value=connection
            ),
            mock.patch.object(
                serve_webui.time, "monotonic", side_effect=[0, 0, 0, 0, 31]
            ),
        ):
            with self.assertRaises(TimeoutError):
                updater._download_blocking("https://example.invalid/webui", {}, 0)
        self.assertTrue(connection.closed.is_set())

    def test_uncancellable_connect_cannot_hold_lock_or_write_stale_html(self):
        updater = self.updater()
        started = threading.Event()
        release = threading.Event()
        finished = threading.Event()
        results = []

        def blocked_download(url, headers, generation):
            started.set()
            try:
                release.wait(2)
                return UPDATED_HTML, {}
            finally:
                finished.set()

        with mock.patch.object(
            updater, "_download_blocking", side_effect=blocked_download
        ):
            thread = threading.Thread(target=lambda: results.append(updater.check_once()))
            thread.start()
            self.assertTrue(started.wait(2))
            updater.set_channel("nightly")
            thread.join(timeout=1)
            self.assertFalse(thread.is_alive())
            self.assertEqual(results, ["stale"])
            self.assertFalse(finished.is_set())

            with mock.patch.object(
                updater, "_download", return_value=(OTHER_HTML, {})
            ):
                self.assertEqual(updater.check_once(), "updated")
            release.set()
            self.assertTrue(finished.wait(2))

        self.assertEqual(
            (self.data_dir / "webserial_config.html").read_bytes(), OTHER_HTML
        )
        self.assertEqual(updater.status()["activeChannel"], "nightly")

    def test_download_watchdog_expires_during_uninterruptible_connect(self):
        updater = self.updater()
        release = threading.Event()
        finished = threading.Event()

        def blocked_download(url, headers, generation):
            try:
                release.wait(2)
                return UPDATED_HTML, {}
            finally:
                finished.set()

        with (
            mock.patch.object(
                updater, "_download_blocking", side_effect=blocked_download
            ),
            mock.patch.object(serve_webui, "DOWNLOAD_TIMEOUT_SECONDS", 0.1),
        ):
            started_at = time.monotonic()
            with self.assertRaises(TimeoutError):
                updater._download("https://example.invalid/webui", {}, 0)
            self.assertLess(time.monotonic() - started_at, 1)
            self.assertFalse(finished.is_set())
            release.set()
            self.assertTrue(finished.wait(2))

    def test_atomic_write_fsyncs_parent_directory(self):
        destination = self.data_dir / "settings.json"
        with mock.patch.object(
            serve_webui.os, "fsync", side_effect=[None, OSError("directory fsync failed")]
        ) as fsync:
            with self.assertRaises(OSError):
                serve_webui.atomic_write(destination, b"persistent")
        self.assertEqual(fsync.call_count, 2)
        self.assertEqual(destination.read_bytes(), b"persistent")


class IdParser(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = []

    def handle_starttag(self, tag, attrs):
        for key, value in attrs:
            if key == "id":
                self.ids.append(value)


class ContainerFileTests(unittest.TestCase):
    def test_dockerfile_is_lightweight_and_non_root(self):
        dockerfile = (ROOT / "docker" / "webui" / "Dockerfile").read_text()
        self.assertIn("FROM python:3.14-alpine", dockerfile)
        self.assertIn("USER waffle", dockerfile)
        self.assertNotIn("USER root", dockerfile)
        self.assertIn('VOLUME ["/data"]', dockerfile)
        self.assertIn("HEALTHCHECK", dockerfile)
        self.assertIn("/api/webui/status", dockerfile)
        self.assertIn('ENTRYPOINT ["python", "/app/serve_webui.py"]', dockerfile)

    def test_compose_is_persistent_read_only_and_localhost_only(self):
        compose = (ROOT / "docker" / "webui" / "compose.yaml").read_text()
        self.assertIn('"127.0.0.1:8000:8000"', compose)
        self.assertIn("webui-data:/data", compose)
        self.assertIn("read_only: true", compose)
        self.assertIn("no-new-privileges:true", compose)
        self.assertIn("WEBUI_CHANNEL: release", compose)
        self.assertIn('WEBUI_UPDATE_INTERVAL_SECONDS: "900"', compose)
        self.assertIn("WEBUI_ALLOWED_HOSTS", compose)

    def test_docker_context_is_limited_to_required_tools(self):
        self.assertEqual(
            (ROOT / ".dockerignore").read_text(),
            "**\n!tools/\n!tools/serve_webui.py\n!tools/webserial_config.html\n",
        )

    def test_webui_contains_updater_controls_and_unique_ids(self):
        html = (ROOT / "tools" / "webserial_config.html").read_text()
        for element_id in (
            "webuiAutoUpdateCard",
            "webuiUpdateForm",
            "webuiUpdateChannel",
            "btnWebuiUpdateSave",
            "btnWebuiUpdateRefresh",
            "webuiUpdateStatus",
            "webuiUpdateDetails",
        ):
            self.assertEqual(html.count(f'id="{element_id}"'), 1)
        self.assertIn("Release — main", html)
        self.assertIn("Nightly — dev", html)
        self.assertIn("/api/webui/status", html)
        self.assertIn("/api/webui/settings", html)
        self.assertIn("saveWebuiUpdateChannel", html)
        self.assertIn("let webuiUpdateRequestSerial = 0;", html)
        self.assertIn("requestSerial !== webuiUpdateRequestSerial", html)

        parser = IdParser()
        parser.feed(html)
        duplicates = [value for value, count in Counter(parser.ids).items() if count > 1]
        self.assertEqual(duplicates, [])


class ApiTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.data_dir = Path(self.temporary.name)
        self.updater = serve_webui.WebUIUpdater(self.data_dir, channel="off")
        self.server = serve_webui.WebUIHTTPServer(("127.0.0.1", 0), self.updater)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)
        self.updater.stop()
        self.temporary.cleanup()

    def wait_for(self, predicate, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.01)
        self.fail("Condition was not met before the test timeout")

    def get(self, path, headers=None):
        request = Request(self.base + path, headers=headers or {})
        try:
            with urlopen(request, timeout=5) as response:
                return response.status, response.read()
        except HTTPError as error:
            try:
                return error.code, error.read()
            finally:
                error.close()

    def post(self, value, content_type="application/json", headers=None):
        data = value if isinstance(value, bytes) else json.dumps(value).encode("utf-8")
        request_headers = {"Content-Type": content_type, **(headers or {})}
        request = Request(
            self.base + "/api/webui/settings",
            data=data,
            headers=request_headers,
            method="POST",
        )
        try:
            with urlopen(request, timeout=5) as response:
                return response.status, response.read()
        except HTTPError as error:
            try:
                return error.code, error.read()
            finally:
                error.close()

    def test_status_and_builtin_html(self):
        status_code, body = self.get("/api/webui/status")
        self.assertEqual(status_code, 200)
        status = json.loads(body)
        self.assertEqual(status["channel"], "off")
        self.assertEqual(status["activeSource"], "builtin")
        self.assertFalse(status["autoUpdate"])

        status_code, body = self.get("/webserial_config.html")
        self.assertEqual(status_code, 200)
        self.assertEqual(body, serve_webui.BUILTIN_HTML.read_bytes())

    def test_settings_api_persists_channel_and_wakes_worker(self):
        with mock.patch.object(
            self.updater, "_download", return_value=(UPDATED_HTML, {})
        ) as download:
            self.updater.start()
            status_code, body = self.post(
                {"channel": "nightly"}, headers={"Origin": self.base}
            )
            self.assertEqual(status_code, 202)
            status = json.loads(body)
            self.assertEqual(status["channel"], "nightly")
            self.assertEqual(status["sourceBranch"], "dev")
            self.wait_for(lambda: self.updater.status()["activeChannel"] == "nightly")
            download.assert_called()

        self.assertEqual(
            json.loads((self.data_dir / "settings.json").read_text()),
            {"channel": "nightly"},
        )
        status_code, body = self.get("/api/webui/status")
        self.assertEqual(status_code, 200)
        self.assertEqual(json.loads(body)["channel"], "nightly")

    def test_downloaded_html_is_served(self):
        with mock.patch.object(
            self.updater, "_download", return_value=(UPDATED_HTML, {})
        ):
            self.updater.set_channel("release")
            self.assertEqual(self.updater.check_once(), "updated")
        status_code, body = self.get("/webserial_config.html")
        self.assertEqual(status_code, 200)
        self.assertEqual(body, UPDATED_HTML)

    def test_head_uses_active_html_and_host_allowlist(self):
        with mock.patch.object(
            self.updater, "_download", return_value=(UPDATED_HTML, {})
        ):
            self.updater.set_channel("release")
            self.assertEqual(self.updater.check_once(), "updated")

        request = Request(self.base + "/webserial_config.html", method="HEAD")
        with urlopen(request, timeout=5) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.headers["Content-Length"], str(len(UPDATED_HTML)))
            self.assertEqual(response.read(), b"")

        request = Request(
            self.base + "/webserial_config.html",
            headers={"Host": "evil.example"},
            method="HEAD",
        )
        with self.assertRaises(HTTPError) as raised:
            urlopen(request, timeout=5)
        self.assertEqual(raised.exception.code, 403)
        raised.exception.close()

    def test_responses_deny_framing(self):
        with urlopen(self.base + "/api/webui/status", timeout=5) as response:
            self.assertEqual(response.headers["X-Frame-Options"], "DENY")
            self.assertEqual(
                response.headers["Content-Security-Policy"], "frame-ancestors 'none'"
            )
            response.read()

    def test_settings_api_rejects_invalid_requests(self):
        status_code, _ = self.post(b"{}", content_type="text/plain")
        self.assertEqual(status_code, 415)
        status_code, _ = self.post({"channel": "invalid"})
        self.assertEqual(status_code, 400)
        status_code, _ = self.post({"channel": "release", "extra": True})
        self.assertEqual(status_code, 400)
        status_code, _ = self.post(b"x" * (serve_webui.MAX_SETTINGS_BYTES + 1))
        self.assertEqual(status_code, 413)

    def test_untrusted_host_and_origin_are_rejected(self):
        status_code, _ = self.get(
            "/api/webui/status", headers={"Host": "evil.example"}
        )
        self.assertEqual(status_code, 403)
        status_code, _ = self.post(
            {"channel": "release"}, headers={"Origin": "https://evil.example"}
        )
        self.assertEqual(status_code, 403)
        self.assertFalse((self.data_dir / "settings.json").exists())


if __name__ == "__main__":
    unittest.main()
