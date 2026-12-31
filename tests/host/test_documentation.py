import csv
import hashlib
import json
import re
import struct
import unittest
from pathlib import Path
from urllib.parse import unquote, urlsplit

ROOT = Path(__file__).resolve().parents[2]
README = ROOT / "README.md"
DEVELOPMENT = ROOT / "docs" / "development.md"
UI_DIR = ROOT / "docs" / "ui"

LICENSE_BLOCK = """## License & Acknowledgements

Made with ❤️, lots of ☕️, and lack of 🛌

[![License: AGPL v3](https://www.gnu.org/graphics/agplv3-155x51.png)](https://www.gnu.org/licenses/agpl-3.0.en.html)
[GNU AGPLv3](https://www.gnu.org/licenses/agpl-3.0.en.html)

Radio protocol reference: POCSAG (Post Office Code Standardisation Advisory Group), BCH(32,21) codeword format per ETSI EN 300 310."""


def documentation_files():
    return [
        README,
        *sorted((ROOT / "docs").glob("*.md")),
        UI_DIR / "index.md",
        ROOT / "tools" / "ui_docs" / "README.md",
        ROOT / "tests" / "host" / "README.md",
    ]


def local_destination(source, target):
    target = target.strip()
    if target.startswith("<") and ">" in target:
        target = target[1 : target.index(">")]
    else:
        target = target.split(maxsplit=1)[0]
    parsed = urlsplit(target)
    if parsed.scheme or parsed.netloc:
        return None
    if not parsed.path:
        return source.resolve()
    candidate = (source.parent / unquote(parsed.path)).resolve()
    try:
        candidate.relative_to(ROOT.resolve())
    except ValueError:
        raise AssertionError(
            f"{source.relative_to(ROOT)}: use an absolute GitHub URL for "
            f"cross-repository link {target!r}"
        )
    return candidate


class DocumentationTests(unittest.TestCase):
    def test_local_markdown_links_and_images_resolve(self):
        pattern = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
        for source in documentation_files():
            self.assertTrue(source.is_file(), source)
            for target in pattern.findall(source.read_text(encoding="utf-8")):
                with self.subTest(source=source.relative_to(ROOT), target=target):
                    destination = local_destination(source, target)
                    if destination is not None:
                        self.assertTrue(destination.exists(), destination)

    def test_documented_environments_match_platformio(self):
        platformio = (ROOT / "waffle_platformio" / "platformio.ini").read_text(
            encoding="utf-8"
        )
        environments = set(re.findall(r"^\[env:([^\]]+)\]", platformio, re.MULTILINE))
        self.assertTrue(environments)
        for source in (README, DEVELOPMENT):
            documented = set(
                re.findall(
                    r"^\| `([^`]+)` \|",
                    source.read_text(encoding="utf-8"),
                    re.MULTILINE,
                )
            )
            with self.subTest(source=source.relative_to(ROOT)):
                self.assertEqual(documented, environments)

    def test_upload_examples_include_project_directory(self):
        for source in (README, DEVELOPMENT):
            text = source.read_text(encoding="utf-8")
            logical_lines = re.sub(r"\\\n\s*", " ", text).splitlines()
            for line in logical_lines:
                if "pio run" in line and re.search(r"-t\s+upload(?:fs)?\b", line):
                    with self.subTest(source=source.relative_to(ROOT), line=line):
                        self.assertIn("--project-dir waffle_platformio", line)

    def test_generated_ui_hashes_images_and_index_are_current(self):
        manifest = json.loads((UI_DIR / "manifest.json").read_text(encoding="utf-8"))
        for name, expected in manifest["sources"].items():
            with self.subTest(source=name):
                actual = hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
                self.assertEqual(actual, expected)

        captures = manifest["captures"]
        self.assertEqual(manifest["coverage"]["capture_count"], len(captures))
        expected_images = {capture["image"] for capture in captures}
        self.assertEqual(
            {path.name for path in UI_DIR.glob("*.png")}, expected_images
        )
        self.assertEqual(set(manifest["generated_files"]["images"]), expected_images)
        index = (UI_DIR / "index.md").read_text(encoding="utf-8")
        for capture in captures:
            image = UI_DIR / capture["image"]
            with self.subTest(image=image.name):
                data = image.read_bytes()
                self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
                self.assertEqual(struct.unpack(">II", data[16:24]), (512, 256))
                self.assertEqual(
                    hashlib.sha256(data).hexdigest(), capture["png"]["sha256"]
                )
                self.assertIn(f"]({image.name})", index)

    def test_serial_reference_covers_every_command_handler(self):
        source = (ROOT / "waffle_platformio" / "src" / "main.cpp").read_text(
            encoding="utf-8"
        )
        commands = set(
            re.findall(r'(?:strcmp|strncmp)\(cmd,\s*"([A-Z_]+)(?: )?"', source)
        )
        self.assertTrue(commands)
        reference = (ROOT / "docs" / "reference.md").read_text(encoding="utf-8")
        serial = reference.split("## Serial interface", 1)[1]
        documented = set(
            re.findall(r"^\| `([A-Z_]+)(?: [^`]*)?` \|", serial, re.MULTILINE)
        )
        self.assertEqual(documented, commands)

    def test_spiffs_reference_covers_every_literal_device_file(self):
        source = (ROOT / "waffle_platformio" / "src" / "main.cpp").read_text(
            encoding="utf-8"
        )
        paths = set(re.findall(r'"(/spiffs/[^"%\s]+)"', source))
        expected = {
            "/spiffs/config.json",
            "/spiffs/ringtones.json",
            "/spiffs/ringtones.json.tmp",
            "/spiffs/ringtones.json.bak",
            "/spiffs/messages.csv",
            "/spiffs/messages.restore",
            "/spiffs/messages.backup",
            "/spiffs/messages.temp",
            "/spiffs/dapnet_last.txt",
            "/spiffs/ntfy_last.txt",
        }
        self.assertEqual(paths, expected)
        reference = (ROOT / "docs" / "reference.md").read_text(encoding="utf-8")
        for path in sorted(paths):
            with self.subTest(path=path):
                self.assertIn(f"`{path}`", reference)

    def test_storage_reference_matches_partitions_and_mount_settings(self):
        partition_source = (
            ROOT / "waffle_platformio" / "partitions.csv"
        ).read_text(encoding="utf-8")
        rows = [
            [value.strip() for value in row]
            for row in csv.reader(partition_source.splitlines())
            if row and not row[0].lstrip().startswith("#")
        ]
        reference = (ROOT / "docs" / "reference.md").read_text(encoding="utf-8")
        for row in rows:
            name, _, _, offset, size = row[:5]
            with self.subTest(partition=name):
                self.assertIn(f"| `{name}` |", reference)
                self.assertIn(f"`{offset}`", reference)
                self.assertIn(f"`{size}`", reference)
        for setting in (
            'base_path = "/spiffs"',
            "partition_label = NULL",
            "max_files = 10",
            "format_if_mount_failed = true",
        ):
            with self.subTest(setting=setting):
                self.assertIn(f"`{setting}`", reference)
        self.assertIn("983040 bytes (960 KiB)", reference)

    def test_renderer_has_no_task_specific_compiler_fallback(self):
        for path in (ROOT / "tools" / "ui_docs").rglob("*"):
            if path.is_file() and path.suffix in {".py", ".cpp", ".md"}:
                text = path.read_text(encoding="utf-8")
                with self.subTest(path=path.relative_to(ROOT)):
                    self.assertNotIn("/tmp/waffle-ui-docs-venv", text)
                    self.assertNotIn("APPROVED_ZIG", text)
                    self.assertNotIn("ZIG=/", text)

    def test_license_and_acknowledgements_are_unchanged(self):
        self.assertEqual(README.read_text(encoding="utf-8").count(LICENSE_BLOCK), 1)


if __name__ == "__main__":
    unittest.main()
