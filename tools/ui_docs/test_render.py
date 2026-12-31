import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zlib

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
TOOL_DIR = ROOT / "tools" / "ui_docs"
OUTPUT_DIR = ROOT / "docs" / "ui"
SPEC = importlib.util.spec_from_file_location("ui_docs_render", TOOL_DIR / "render.py")
render = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(render)


def read_png(path):
    data = path.read_bytes()
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise AssertionError(f"{path.name}: invalid PNG signature")
    offset = 8
    chunks = []
    while offset < len(data):
        length = struct.unpack(">I", data[offset : offset + 4])[0]
        kind = data[offset + 4 : offset + 8]
        payload = data[offset + 8 : offset + 8 + length]
        crc = struct.unpack(">I", data[offset + 8 + length : offset + 12 + length])[0]
        if zlib.crc32(kind + payload) & 0xFFFFFFFF != crc:
            raise AssertionError(f"{path.name}: bad {kind!r} CRC")
        chunks.append((kind, payload))
        offset += length + 12
    if offset != len(data) or chunks[-1][0] != b"IEND":
        raise AssertionError(f"{path.name}: incomplete PNG")
    header = chunks[0][1]
    width, height, depth, color, compression, filtering, interlace = struct.unpack(
        ">IIBBBBB", header
    )
    if (depth, color, compression, filtering, interlace) != (8, 0, 0, 0, 0):
        raise AssertionError(f"{path.name}: unexpected PNG format")
    compressed = b"".join(payload for kind, payload in chunks if kind == b"IDAT")
    scanlines = zlib.decompress(compressed)
    stride = width + 1
    if len(scanlines) != stride * height:
        raise AssertionError(f"{path.name}: wrong decompressed size")
    for y in range(height):
        if scanlines[y * stride] != 0:
            raise AssertionError(f"{path.name}: unexpected row filter")
    return data, width, height, scanlines


def read_ui_pixels(path):
    """Sample the 4x PNG back to one boolean per original UI pixel."""
    _, width, height, scanlines = read_png(path)
    if (width, height) != (512, 256):
        raise AssertionError(f"{path.name}: unexpected rendered dimensions")
    stride = width + 1
    scale = 4
    return [
        [
            scanlines[(y * scale) * stride + 1 + x * scale] != 0
            for x in range(128)
        ]
        for y in range(64)
    ]


class GeneratedUiDocsTests(unittest.TestCase):
    def setUp(self):
        manifest_path = OUTPUT_DIR / "manifest.json"
        if not manifest_path.is_file():
            self.fail("docs/ui/manifest.json is missing; run python3 tools/ui_docs/render.py")
        self.manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.captures = self.manifest["captures"]

    def test_source_hashes_match_real_sources(self):
        sources = self.manifest["sources"]
        required = {
            "waffle_platformio/lib/UIHandler/UIHandler.cpp",
            "waffle_platformio/lib/UIHandler/UIHandler.h",
            "waffle_platformio/lib/UIHandler/graphics.h",
            "tools/ui_docs/capture.cpp",
            "tools/ui_docs/render.py",
        }
        required.update(
            f"waffle_platformio/components/u8g2/csrc/{name}"
            for name in render.U8G2_SOURCES
        )
        self.assertTrue(required.issubset(sources))
        for name, expected in sources.items():
            with self.subTest(source=name):
                self.assertRegex(expected, r"^[0-9a-f]{64}$")
                actual = hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
                self.assertEqual(actual, expected)

    def test_framebuffer_dimensions_and_png_files(self):
        ids = set()
        for capture in self.captures:
            with self.subTest(capture=capture["id"]):
                self.assertNotIn(capture["id"], ids)
                ids.add(capture["id"])
                framebuffer = capture["framebuffer"]
                self.assertEqual(framebuffer["width"], 128)
                self.assertEqual(framebuffer["height"], 64)
                self.assertEqual(framebuffer["size"], 1024)
                self.assertRegex(framebuffer["sha256"], r"^[0-9a-f]{64}$")
                image = OUTPUT_DIR / capture["image"]
                data, width, height, _ = read_png(image)
                self.assertEqual((width, height), (512, 256))
                self.assertEqual(capture["png"]["width"], width)
                self.assertEqual(capture["png"]["height"], height)
                self.assertEqual(capture["png"]["scale"], 4)
                self.assertEqual(hashlib.sha256(data).hexdigest(), capture["png"]["sha256"])

    def test_menu_and_state_coverage(self):
        states = {capture["state"] for capture in self.captures}
        required_states = {
            "IDLE",
            "MENU",
            "MESSAGES",
            "MESSAGE_DETAIL",
            "MESSAGE_OPTIONS",
            "MARK_READ",
            "CONFIRM_DELETE",
            "SETTINGS",
            "SET_RICS",
            "CONFIRM_ERASE",
            "CONFIRM_FACTORY",
            "NETWORK",
            "ABOUT",
            "POPUP_MESSAGE",
            "SPLASH",
            "BLANK",
        }
        self.assertTrue(required_states.issubset(states))
        self.assertNotIn("SET_CALLSIGN", states)
        unreachable = self.manifest["coverage"]["unreachable_states"]
        self.assertEqual([item["state"] for item in unreachable], ["SET_CALLSIGN"])

        ids = {capture["id"] for capture in self.captures}
        required_ids = {
            "splash",
            "blank",
            "idle_empty",
            "idle_example",
            "idle_last_message_scrolled",
            "idle_last_message_wrapped",
            "idle_last_message_metadata",
            "idle_status_scrolled",
            "network_initial",
            "network_scrolled",
            "messages_empty",
            "message_detail_initial",
            "message_detail_scrolled",
            "message_detail_back",
            "popup_message",
            "mark_read_yes",
            "mark_read_no",
            "confirm_delete_no",
            "confirm_delete_yes",
            "confirm_erase_no",
            "confirm_erase_yes",
            "confirm_factory_no",
            "confirm_factory_yes",
            "rics_empty",
            "about_from_root",
            "about_from_settings",
            "settings_mode_auto",
            "settings_mode_wifi_rf",
            "settings_mode_wifi_only",
            "settings_mode_rf_only",
            "settings_06_scroll_speed",
            "settings_06_scroll_speed_changed",
            "settings_scroll_slow",
            "settings_scroll_normal",
            "settings_scroll_fast",
            "settings_scroll_fastest",
        }
        required_ids.update(f"messages_0{i}" for i in range(6))
        required_ids.update(f"rics_0{i}" for i in range(6))
        self.assertTrue(required_ids.issubset(ids), required_ids - ids)
        for capture in self.captures:
            self.assertTrue(capture["menu_path"])
            self.assertIsInstance(capture["navigation_buttons"], list)

    def test_last_message_ticker_wrap_and_metadata(self):
        by_id = {capture["id"]: capture for capture in self.captures}

        def lower_region(capture_id):
            rows = read_ui_pixels(OUTPUT_DIR / by_id[capture_id]["image"])
            return [row[:126] for row in rows[41:]]

        initial = lower_region("idle_example")
        self.assertNotEqual(initial, lower_region("idle_last_message_scrolled"))
        self.assertEqual(initial, lower_region("idle_last_message_wrapped"))
        self.assertNotEqual(initial, lower_region("idle_last_message_metadata"))

    def test_scrollbars_follow_selected_rows(self):
        selections = []
        for group in ("root", "settings", "message_options"):
            menu = self.manifest["firmware_menus"][group]
            for capture in self.captures:
                if capture.get("capture_group") == group:
                    selections.append((capture, capture["menu_index"], menu["count"]))

        by_id = {capture["id"]: capture for capture in self.captures}
        for prefix in ("messages_", "rics_"):
            for selected in range(6):  # Five fixture rows plus Back.
                capture_id = f"{prefix}0{selected}"
                selections.append((by_id[capture_id], selected, 6))

        for capture, selected, total in selections:
            with self.subTest(capture=capture["id"]):
                rows = read_ui_pixels(OUTPUT_DIR / capture["image"])
                actual_thumb = {
                    y for y in range(17, 63) if rows[y][125] and rows[y][126]
                }
                thumb_height = max(4, 46 * 3 // total)
                thumb_y = 17 + (46 - thumb_height) * selected // (total - 1)
                expected_thumb = set(range(thumb_y, thumb_y + thumb_height))
                self.assertEqual(actual_thumb, expected_thumb)

    def test_scrollbars_absent_for_short_lists(self):
        by_id = {capture["id"]: capture for capture in self.captures}
        for capture_id in ("messages_empty", "rics_empty"):
            with self.subTest(capture=capture_id):
                rows = read_ui_pixels(OUTPUT_DIR / by_id[capture_id]["image"])
                self.assertFalse(
                    any(rows[y][x] for y in range(17, 63) for x in (125, 126))
                )

    def test_scroll_speed_cycle_coverage(self):
        by_id = {capture["id"]: capture for capture in self.captures}
        expected_labels = {
            "settings_scroll_slow": "Slow",
            "settings_scroll_normal": "Normal",
            "settings_scroll_fast": "Fast",
            "settings_scroll_fastest": "Fastest",
        }
        for capture_id, label in expected_labels.items():
            with self.subTest(capture=capture_id):
                self.assertTrue(
                    by_id[capture_id]["menu_path"].endswith(
                        f"Scroll speed > {label}"
                    )
                )
        self.assertEqual(
            by_id["settings_06_scroll_speed"]["framebuffer"]["sha256"],
            by_id["settings_scroll_fast"]["framebuffer"]["sha256"],
        )

    def test_capture_counts_and_labels_match_firmware_arrays(self):
        capture_source = (TOOL_DIR / "capture.cpp").read_text(encoding="utf-8")
        self.assertIn(
            '#include "../../waffle_platformio/lib/UIHandler/UIHandler.cpp"',
            capture_source,
        )
        for group, menu in self.manifest["firmware_menus"].items():
            with self.subTest(group=group):
                entries = [
                    capture for capture in self.captures
                    if capture.get("capture_group") == group
                ]
                self.assertEqual(menu["count"], len(menu["items"]))
                self.assertEqual(len(entries), menu["count"])
                self.assertEqual(
                    sorted(capture["menu_index"] for capture in entries),
                    list(range(menu["count"])),
                )
                for capture in entries:
                    index = capture["menu_index"]
                    self.assertEqual(capture["menu_label"], menu["items"][index])
                    self.assertIn(menu["items"][index], capture["menu_path"])

    def test_generated_file_set_index_and_disclosure(self):
        expected_images = {capture["image"] for capture in self.captures}
        actual_images = {path.name for path in OUTPUT_DIR.glob("*.png")}
        self.assertEqual(actual_images, expected_images)
        self.assertEqual(set(self.manifest["generated_files"]["images"]), expected_images)
        index_path = OUTPUT_DIR / "index.md"
        index_data = index_path.read_bytes()
        index = index_data.decode("utf-8")
        self.assertEqual(
            hashlib.sha256(index_data).hexdigest(),
            self.manifest["generated_files"]["index_sha256"],
        )
        self.assertIn("not hardware photos", index)
        self.assertIn("EXAMPLE", index)
        self.assertIn("SET_CALLSIGN", index)
        for image in expected_images:
            self.assertIn(f"]({image})", index)
        self.assertIs(self.manifest["hardware_verified"], False)
        self.assertIn("EXAMPLE FIXTURE DATA", self.manifest["fixture_disclosure"]["label"])


class ScrollingRegressionTests(unittest.TestCase):
    def test_real_capture_scrolling_regressions(self):
        original_build_dir = render.BUILD_DIR
        try:
            with tempfile.TemporaryDirectory(prefix="waffle-scrolling-tests-") as temporary:
                render.BUILD_DIR = Path(temporary) / "build"
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    render.compile_capture()
                report_path = render.BUILD_DIR / "scrolling_regressions.txt"
                report = dict(
                    line.split("=", 1)
                    for line in report_path.read_text(encoding="utf-8").splitlines()
                )
                expected = {
                    "status": "PASS",
                    "automatic_timers": "5",
                    "speeds": "4",
                    "timer_interval_cases": "20",
                    "timer_boundary_checks": "40",
                    "fast_bases": "3000,200,300,200",
                    "ticker_wrap_spacing": "3",
                    "metadata_cases": "5",
                    "settings_action": "13",
                }
                for key, value in expected.items():
                    with self.subTest(check=key):
                        self.assertEqual(report.get(key), value)
                self.assertEqual(set(report), set(expected))
                self.assertIn("Scrolling regression checks passed", output.getvalue())
        finally:
            render.BUILD_DIR = original_build_dir


class RendererUnitTests(unittest.TestCase):
    def test_u8g2_vertical_lsb_bit_order(self):
        data = bytearray(1024)
        data[0] = 0b00000001      # x=0, y=0
        data[1] = 0b00000010      # x=1, y=1
        data[7] = 0b10000000      # x=7, y=7
        data[8] = 0b00000001      # x=8, y=0 (next tile)
        data[128] = 0b00000001    # x=0, y=8 (next tile band)
        rows = render.decode_framebuffer(data)
        self.assertEqual(rows[0][0], 255)
        self.assertEqual(rows[1][1], 255)
        self.assertEqual(rows[7][7], 255)
        self.assertEqual(rows[0][8], 255)
        self.assertEqual(rows[8][0], 255)
        self.assertEqual(rows[0][1], 0)
        self.assertEqual(rows[1][0], 0)
        self.assertEqual(sum(pixel != 0 for row in rows for pixel in row), 5)

    def test_framebuffer_size_is_enforced(self):
        with self.assertRaisesRegex(ValueError, "Expected 1024"):
            render.decode_framebuffer(bytes(1023))

    def test_compiler_environment_overrides(self):
        with mock.patch.dict(os.environ, {"CC": "my cc", "CXX": "my c++"}, clear=True):
            cc, cxx, selection = render.compiler_commands()
            self.assertEqual(cc, ["my", "cc"])
            self.assertEqual(cxx, ["my", "c++"])
            self.assertIn("CC/CXX", selection)
        with mock.patch.dict(os.environ, {"ZIG": "/opt/zig/zig"}, clear=True):
            cc, cxx, selection = render.compiler_commands()
            self.assertEqual(cc, ["/opt/zig/zig", "cc"])
            self.assertEqual(cxx, ["/opt/zig/zig", "c++"])
            self.assertIn("ZIG", selection)
        with mock.patch.dict(os.environ, {}, clear=True), mock.patch.object(
            render.shutil, "which", side_effect=lambda name: "/usr/bin/zig" if name == "zig" else None
        ):
            cc, cxx, selection = render.compiler_commands()
            self.assertEqual(cc, ["/usr/bin/zig", "cc"])
            self.assertEqual(cxx, ["/usr/bin/zig", "c++"])
            self.assertIn("system zig", selection)
        with mock.patch.dict(os.environ, {}, clear=True), mock.patch.object(
            render.shutil, "which", return_value=None
        ):
            with self.assertRaisesRegex(RuntimeError, "No host compiler found"):
                render.compiler_commands()


if __name__ == "__main__":
    unittest.main()
