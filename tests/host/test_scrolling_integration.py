import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "waffle_platformio" / "src" / "main.cpp"
UI_HEADER = ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.h"
MISSING = object()


def load_manifest_module():
    path = ROOT / "tools" / "build_release_manifest.py"
    spec = importlib.util.spec_from_file_location("scrolling_build_release_manifest", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def function_opening(source, signature):
    search = 0
    while True:
        start = source.index(signature, search)
        opening = source.index("{", start)
        if source.find(";", start, opening) == -1:
            return start, opening
        search = start + len(signature)  # Skip a forward declaration.


def function_body(source, signature):
    _, opening = function_opening(source, signature)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening:index + 1]
    raise AssertionError("Unterminated function body: " + signature)


def function_definition(source, signature):
    start, opening = function_opening(source, signature)
    return source[start:opening] + function_body(source, signature)


def compact(source):
    return re.sub(r"\s+", " ", source).strip()


def source_block(source, start_marker, end_marker):
    start = source.index(start_marker)
    return source[start:source.index(end_marker, start)]


def host_cxx_command():
    if os.environ.get("ZIG"):
        return [os.environ["ZIG"], "c++"]
    compiler = next(
        (shutil.which(name) for name in ("c++", "g++", "clang++") if shutil.which(name)),
        None,
    )
    if compiler:
        return [compiler]
    zig = shutil.which("zig") or next(
        iter(sorted((ROOT / ".venv").glob("lib/python*/site-packages/ziglang/zig"))),
        None,
    )
    return [zig, "c++"] if zig else []


class ScrollingFactoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.manifest = load_manifest_module()

    def test_factory_scroll_speed_is_fast_and_valid(self):
        config = json.loads((self.manifest.DATA_DIR / "config.json").read_text())
        self.assertIs(type(config["SCROLL_SPEED"]), int)
        self.assertEqual(config["SCROLL_SPEED"], 2)
        self.manifest.validate_factory_defaults()

    def test_factory_rejects_invalid_and_missing_scroll_speed(self):
        cases = {
            "missing": MISSING,
            "null": None,
            "negative": -1,
            "slow": 0,
            "normal": 1,
            "fastest": 3,
            "above_range": 4,
            "large": 99,
            "string": "2",
            "boolean": True,
        }
        for label, value in cases.items():
            with self.subTest(value=label), tempfile.TemporaryDirectory() as temporary:
                data_dir = Path(temporary) / "data"
                shutil.copytree(self.manifest.DATA_DIR, data_dir)
                config_path = data_dir / "config.json"
                config = json.loads(config_path.read_text())
                if value is MISSING:
                    del config["SCROLL_SPEED"]
                else:
                    config["SCROLL_SPEED"] = value
                config_path.write_text(json.dumps(config))
                with self.assertRaisesRegex(ValueError, "SCROLL_SPEED"):
                    self.manifest.validate_factory_defaults(data_dir)


class ScrollingFirmwareIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = MAIN.read_text()
        cls.header = UI_HEADER.read_text()
        cls.apply_call = "uiHandler.setScrollSpeed(static_cast<UIScrollSpeed>(SCROLL_SPEED));"

    def test_scroll_speed_is_serialized_in_both_config_documents(self):
        serialized = 'cJSON_AddNumberToObject(root, "SCROLL_SPEED", SCROLL_SPEED);'
        self.assertEqual(self.main.count(serialized), 2)
        for signature in ("static bool saveConfig", "static void serialSendConfig"):
            with self.subTest(function=signature):
                self.assertEqual(function_body(self.main, signature).count(serialized), 1)

    def test_legacy_default_and_missing_field_behavior(self):
        self.assertIn("#define UI_SCROLL_SPEED_DEFAULT UI_SCROLL_SPEED_FAST", self.header)
        self.assertIn("int SCROLL_SPEED = UI_SCROLL_SPEED_DEFAULT;", self.main)
        read_config = function_body(self.main, "void readConfig")
        default = "SCROLL_SPEED = UI_SCROLL_SPEED_DEFAULT;"
        self.assertIn(default, read_config)
        self.assertLess(
            read_config.index(default),
            read_config.index('fopen("/spiffs/config.json", "r")'),
        )
        self.assertIn("parseDisplayConfig(root);", read_config)

        parser = function_body(self.main, "static void parseDisplayConfig")
        parser_compact = compact(parser)
        self.assertIn(
            "cJSON *scrollSpeed = cJSON_GetObjectItem(root, \"SCROLL_SPEED\"); "
            "if (scrollSpeed != NULL && cJSON_IsNumber(scrollSpeed)) { "
            "SCROLL_SPEED = sanitizeScrollSpeed(scrollSpeed->valueint); }",
            parser_compact,
        )
        scroll_parser = parser[parser.index("cJSON *scrollSpeed"):]
        self.assertNotIn("else", scroll_parser)  # Missing/legacy fields leave the default intact.

    def test_boot_applies_configured_speed_before_message_loading(self):
        task = function_body(self.main, "void vUITask")
        self.assertEqual(task.count(self.apply_call), 1)
        self.assertLess(
            task.index("uiHandler.setDisplaySleepTime(DISPLAY_SLEEP_TIME);"),
            task.index(self.apply_call),
        )
        self.assertLess(task.index(self.apply_call), task.index("loadMessageSummaries();"))

    def test_config_end_applies_speed_after_save(self):
        block = source_block(
            self.main,
            '} else if (strncmp(cmd, "CONFIG_END", 10) == 0) {',
            '} else if (strncmp(cmd, "WIFI_BEGIN ", 11) == 0) {',
        )
        self.assertEqual(block.count(self.apply_call), 1)
        self.assertLess(block.index("saveConfig()"), block.index(self.apply_call))
        self.assertLess(block.index(self.apply_call), block.index("loadMessageSummaries();"))

    def test_config_set_parses_sanitizes_and_applies_speed(self):
        block = source_block(
            self.main,
            '} else if (strncmp(cmd, "CONFIG_SET ", 11) == 0) {',
            '} else if (strncmp(cmd, "MSG_GET", 7) == 0) {',
        )
        self.assertEqual(block.count(self.apply_call), 1)
        self.assertLess(block.index("parseDisplayConfig(root);"), block.index("saveConfig()"))
        self.assertLess(block.index("saveConfig()"), block.index(self.apply_call))
        self.assertLess(block.index(self.apply_call), block.index("loadMessageSummaries();"))

    def test_ui_action_sanitizes_reapplies_and_saves(self):
        actions = function_body(self.main, "static void handleUIActions")
        case = actions.split("case UI_ACTION_SCROLL_SPEED_CHANGED: {", 1)[1].split("}", 1)[0]
        case_compact = compact(case)
        sanitize = "SCROLL_SPEED = sanitizeScrollSpeed(uiHandler.getScrollSpeed());"
        self.assertIn(sanitize, case_compact)
        self.assertIn(self.apply_call, case_compact)
        self.assertIn("saveConfig();", case_compact)
        self.assertLess(case_compact.index(sanitize), case_compact.index(self.apply_call))
        self.assertLess(case_compact.index(self.apply_call), case_compact.index("saveConfig();"))
        self.assertEqual(self.main.count(self.apply_call), 4)

    def test_latest_message_uses_ric_comment_lookup(self):
        loader = function_body(self.main, "static int loadMessageSummaries")
        latest = function_body(loader, "if (validIndex == totalCount - 1)")
        self.assertIn(
            "uiHandler.setLastMessagePreview(parsed.text, parsed.address, "
            "findRicComment(parsed.address), parsed.rssi, parsed.timestamp);",
            compact(latest),
        )
        self.assertLess(
            loader.index("if (validIndex == totalCount - 1)"),
            loader.index("if (validIndex >= start && validIndex < end)"),
        )


class ScrollingCompiledBehaviorTests(unittest.TestCase):
    def test_actual_sanitizer_and_ric_lookup_functions(self):
        main = MAIN.read_text()
        header = UI_HEADER.read_text()
        enum_start = header.index("typedef enum {\n    UI_SCROLL_SPEED_SLOW")
        enum_end = header.index("} UIScrollSpeed;", enum_start) + len("} UIScrollSpeed;")
        enum_source = header[enum_start:enum_end]
        default_source = next(
            line for line in header.splitlines()
            if line.startswith("#define UI_SCROLL_SPEED_DEFAULT ")
        )
        sanitizer = function_definition(main, "static int sanitizeScrollSpeed")
        lookup = function_definition(main, "static const char *findRicComment")
        harness = r'''
#include <cstring>
#include <iostream>
''' + enum_source + "\n" + default_source + "\n" + sanitizer + r'''
constexpr int MAX_RICS = 3;
struct RicEntry {
    int address;
    char comment[32];
};
RicEntry rics[MAX_RICS] = {
    {123, "Alpha"}, {-1, "Invalid"}, {777, "Numeric"}
};
''' + lookup + r'''
int failures = 0;
void expect(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        failures++;
    }
}
int main() {
    const struct { int input; int expected; } cases[] = {
        {-99, 2}, {-1, 2}, {0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 2}, {99, 2}
    };
    for (const auto &item : cases) {
        expect(sanitizeScrollSpeed(item.input) == item.expected, "scroll-speed sanitization");
    }
    expect(std::strcmp(findRicComment(123), "Alpha") == 0, "RIC comment lookup");
    expect(std::strcmp(findRicComment(777), "Numeric") == 0, "second RIC comment lookup");
    expect(findRicComment(999)[0] == 0, "unknown RIC fallback");
    expect(findRicComment(-1)[0] == 0, "unused RIC slot fallback");
    if (failures == 0) std::cout << "Scrolling config behavior passed\n";
    return failures == 0 ? 0 : 1;
}
'''
        command = host_cxx_command()
        self.assertTrue(command, "A host C++ compiler or Zig is required")
        with tempfile.TemporaryDirectory(prefix="waffle-scrolling-config-") as temporary:
            source = Path(temporary) / "scrolling_config_test.cpp"
            executable = Path(temporary) / "scrolling_config_test"
            source.write_text(harness)
            compiled = subprocess.run(
                [*command, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 str(source), "-o", str(executable)],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run(
                [str(executable)], cwd=ROOT, check=False, capture_output=True, text=True
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("Scrolling config behavior passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
