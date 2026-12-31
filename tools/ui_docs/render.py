#!/usr/bin/env python3
"""Compile the real Waffle UI and render its host framebuffers as PNG files."""

import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[2]
TOOL_DIR = ROOT / "tools" / "ui_docs"
BUILD_DIR = TOOL_DIR / ".build"
OUTPUT_DIR = ROOT / "docs" / "ui"
INCLUDE_DIR = TOOL_DIR / "include"
UI_DIR = ROOT / "waffle_platformio" / "lib" / "UIHandler"
U8G2_DIR = ROOT / "waffle_platformio" / "components" / "u8g2" / "csrc"
WIDTH = 128
HEIGHT = 64
FRAMEBUFFER_SIZE = WIDTH * HEIGHT // 8
PNG_SCALE = 4

# Only the real u8g2 compilation units needed by this display and UI are built.
# Function/data sections plus linker GC discard unrelated display setup routines.
U8G2_SOURCES = (
    "u8g2_bitmap.c",
    "u8g2_box.c",
    "u8g2_buffer.c",
    "u8g2_cleardisplay.c",
    "u8g2_d_memory.c",
    "u8g2_d_setup.c",
    "u8g2_font.c",
    "u8g2_fonts.c",
    "u8g2_hvline.c",
    "u8g2_intersection.c",
    "u8g2_kerning.c",
    "u8g2_line.c",
    "u8g2_ll_hvline.c",
    "u8g2_setup.c",
    "u8x8_8x8.c",
    "u8x8_byte.c",
    "u8x8_cad.c",
    "u8x8_display.c",
    "u8x8_d_st7567.c",
    "u8x8_gpio.c",
    "u8x8_setup.c",
    "u8x8_string.c",
    "u8x8_u16toa.c",
    "u8x8_u8toa.c",
)


def relative(path):
    return path.resolve().relative_to(ROOT).as_posix()


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def production_sources():
    paths = [
        UI_DIR / "UIHandler.cpp",
        UI_DIR / "UIHandler.h",
        UI_DIR / "graphics.h",
        ROOT / "waffle_platformio" / "src" / "config.h",
        ROOT / "waffle_platformio" / "platformio.ini",
        TOOL_DIR / "capture.cpp",
        TOOL_DIR / "render.py",
    ]
    paths.extend(U8G2_DIR / name for name in U8G2_SOURCES)
    paths.extend(sorted(path for path in INCLUDE_DIR.rglob("*") if path.is_file()))
    return paths


def source_hashes():
    return {
        relative(path): sha256(path.read_bytes())
        for path in sorted(production_sources(), key=relative)
    }


def _environment_command(name):
    value = os.environ.get(name)
    return shlex.split(value) if value else None


def compiler_commands():
    """Return (C compiler, C++ compiler, selection description)."""
    cc = _environment_command("CC")
    cxx = _environment_command("CXX")
    if bool(cc) != bool(cxx):
        raise RuntimeError("Set both CC and CXX, or neither")
    if cc and cxx:
        return cc, cxx, "CC/CXX environment override"

    zig = _environment_command("ZIG")
    if zig:
        return zig + ["cc"], zig + ["c++"], "ZIG environment override"

    system_cc = shutil.which("cc")
    system_cxx = shutil.which("c++")
    if system_cc and system_cxx:
        return [system_cc], [system_cxx], "system cc/c++"

    system_zig = shutil.which("zig")
    if system_zig:
        return [system_zig, "cc"], [system_zig, "c++"], "system zig"

    raise RuntimeError(
        "No host compiler found. Set CC and CXX, or set ZIG to a Zig executable."
    )


def run_checked(command, description):
    result = subprocess.run(
        [str(part) for part in command],
        cwd=ROOT,
        text=True,
        capture_output=True,
    )
    if result.returncode:
        raise RuntimeError(
            f"{description} failed ({result.returncode}):\n"
            f"{shlex.join(str(part) for part in command)}\n"
            f"{result.stdout}{result.stderr}"
        )
    return result


def compile_capture():
    cc, cxx, selection = compiler_commands()
    print(f"Compiler: {selection}", flush=True)
    if BUILD_DIR.exists():
        shutil.rmtree(BUILD_DIR)
    BUILD_DIR.mkdir(parents=True)

    common_c = [
        "-std=c99",
        "-O1",
        "-ffunction-sections",
        "-fdata-sections",
        f"-I{INCLUDE_DIR}",
        f"-I{U8G2_DIR}",
    ]
    common_cxx = [
        "-std=gnu++17",
        "-O1",
        "-ffunction-sections",
        "-fdata-sections",
        "-DST7567",
        "-DRELEASE",
        "-DS3MINI",
        f"-I{INCLUDE_DIR}",
        f"-I{UI_DIR}",
        f"-I{ROOT / 'waffle_platformio' / 'src'}",
        f"-I{U8G2_DIR}",
    ]

    objects = []

    def compile_one(compiler, flags, source, name):
        objective = BUILD_DIR / f"{name}.o"
        run_checked(
            compiler + flags + ["-c", str(source), "-o", str(objective)],
            f"Compiling {relative(source)}",
        )
        objects.append(objective)

    for index, name in enumerate(U8G2_SOURCES):
        compile_one(cc, common_c, U8G2_DIR / name, f"u8g2_{index:02d}")
    # capture.cpp directly includes the real UIHandler.cpp. Besides avoiding
    # duplicate symbols, this gives the driver the firmware's actual menu arrays.
    compile_one(cxx, common_cxx, TOOL_DIR / "capture.cpp", "capture")

    executable = BUILD_DIR / "capture"
    run_checked(
        cxx + ["-Wl,--gc-sections"]
        + [str(path) for path in objects]
        + ["-o", str(executable)],
        "Linking host capture driver",
    )
    environment = os.environ.copy()
    environment.update({"TZ": "UTC", "LC_ALL": "C"})
    result = subprocess.run(
        [str(executable), str(BUILD_DIR)],
        cwd=ROOT,
        env=environment,
        text=True,
        capture_output=True,
    )
    if result.returncode:
        raise RuntimeError(
            f"Capture driver failed ({result.returncode}):\n"
            f"{result.stdout}{result.stderr}"
        )
    print(result.stdout.strip(), flush=True)


def decode_framebuffer(data, width=WIDTH, height=HEIGHT):
    """Decode u8g2's row-of-tiles, vertical-top-LSB full-buffer layout."""
    if width % 8 or height % 8:
        raise ValueError("u8g2 tile dimensions must be multiples of eight")
    expected = width * height // 8
    if len(data) != expected:
        raise ValueError(f"Expected {expected} framebuffer bytes, got {len(data)}")
    tiles_x = width // 8
    rows = []
    for y in range(height):
        row = bytearray(width)
        for x in range(width):
            tile = (y // 8) * tiles_x + x // 8
            column = x % 8
            bit = y % 8
            row[x] = 255 if (data[tile * 8 + column] & (1 << bit)) else 0
        rows.append(bytes(row))
    return rows


def png_chunk(kind, data):
    return (
        struct.pack(">I", len(data))
        + kind
        + data
        + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    )


def framebuffer_to_png(data, scale=PNG_SCALE):
    """Convert an actual u8g2 framebuffer to a deterministic grayscale PNG."""
    rows = decode_framebuffer(data)
    scanlines = bytearray()
    for row in rows:
        expanded = b"".join(bytes((pixel,)) * scale for pixel in row)
        scanline = b"\x00" + expanded
        for _ in range(scale):
            scanlines.extend(scanline)
    width = WIDTH * scale
    height = HEIGHT * scale
    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    return b"".join(
        (
            b"\x89PNG\r\n\x1a\n",
            png_chunk(b"IHDR", header),
            png_chunk(b"IDAT", zlib.compress(bytes(scanlines), 9)),
            png_chunk(b"IEND", b""),
        )
    )


def load_captures():
    records = []
    seen = set()
    metadata_path = BUILD_DIR / "captures.jsonl"
    for line in metadata_path.read_text(encoding="utf-8").splitlines():
        record = json.loads(line)
        capture_id = record["id"]
        if not capture_id or capture_id in seen:
            raise ValueError(f"Duplicate or empty capture id: {capture_id!r}")
        if not all(c.islower() or c.isdigit() or c == "_" for c in capture_id):
            raise ValueError(f"Unsafe capture id: {capture_id!r}")
        seen.add(capture_id)

        framebuffer = record["framebuffer"]
        if (framebuffer["width"], framebuffer["height"]) != (WIDTH, HEIGHT):
            raise ValueError(f"{capture_id}: wrong framebuffer dimensions")
        if framebuffer["size"] != FRAMEBUFFER_SIZE:
            raise ValueError(f"{capture_id}: wrong framebuffer size")
        raw_path = BUILD_DIR / framebuffer["file"]
        raw = raw_path.read_bytes()
        if len(raw) != FRAMEBUFFER_SIZE:
            raise ValueError(f"{capture_id}: truncated framebuffer")
        png = framebuffer_to_png(raw)
        capture = {
            "id": capture_id,
            "state": record["state"],
            "menu_path": record["menu_path"],
            "fixture": record["fixture"],
            "navigation_buttons": record["navigation"],
            "image": f"{capture_id}.png",
            "framebuffer": {
                "width": WIDTH,
                "height": HEIGHT,
                "size": FRAMEBUFFER_SIZE,
                "layout": "u8g2 full buffer; row-major tiles; vertical top LSB",
                "sha256": sha256(raw),
            },
            "png": {
                "width": WIDTH * PNG_SCALE,
                "height": HEIGHT * PNG_SCALE,
                "scale": PNG_SCALE,
                "color": "8-bit grayscale",
                "sha256": sha256(png),
            },
            "_png_data": png,
        }
        for key in ("capture_group", "menu_index", "menu_label"):
            if key in record:
                capture[key] = record[key]
        records.append(capture)
    if not records:
        raise ValueError("Capture driver produced no frames")
    return records


def load_firmware_menus():
    menus = json.loads((BUILD_DIR / "firmware_menus.json").read_text(encoding="utf-8"))
    for name, menu in menus.items():
        if menu["count"] != len(menu["items"]) or menu["count"] <= 0:
            raise ValueError(f"Invalid firmware menu metadata for {name}")
    return menus


def build_manifest(captures, firmware_menus):
    states = sorted({capture["state"] for capture in captures})
    return {
        "schema_version": 1,
        "render_type": "code-generated host render of the real u8g2 framebuffer",
        "hardware_verified": False,
        "display": {
            "controller": "ST7567 enhanced DG128064I",
            "setup": "u8g2_Setup_st7567_enh_dg128064i_f",
            "firmware_defines": ["ST7567", "RELEASE", "S3MINI"],
            "logical_rotation": "U8G2_R0",
            "firmware_flip_mode": 1,
            "firmware_contrast": 200,
            "width": WIDTH,
            "height": HEIGHT,
        },
        "fixture_disclosure": {
            "label": "EXAMPLE FIXTURE DATA - NOT HARDWARE DATA",
            "callsign": "EXAMPLE",
            "code_revision": "host-render",
            "detail_timestamp": "2025-01-01T00:00:00Z",
            "reset_reason": "Power on (stubbed)",
            "dynamic_values": (
                "All callsign, pager-name, repeater-name, message, RIC, RSSI, "
                "unread-count and Wi-Fi values are invented examples defined in "
                "tools/ui_docs/capture.cpp."
            ),
            "wall_clock": "Disabled with setXTIME(false); host time advances only for explicit ticker captures.",
        },
        "coverage": {
            "capture_count": len(captures),
            "captured_states": states,
            "unreachable_states": [
                {
                    "state": "SET_CALLSIGN",
                    "reason": (
                        "Drawing and button handlers exist, but no current public "
                        "UIHandler transition enters this state; callsign editing "
                        "is identified in the source as web-UI-only."
                    ),
                }
            ],
        },
        "limitations": [
            "These are code-generated host renders, not hardware photos; no hardware verification was performed.",
            "PNGs show the logical U8G2_R0 framebuffer. ST7567 flip mode, contrast, SPI/GPIO electrical behavior and panel timing are not emulated.",
            "Host time is fixed except for explicit ticker-phase advances. Manual detail scrolling and selected idle/Network ticker phases are captured; other animation phases are not exhaustive.",
            "Idle wall-clock time is hidden for determinism; the example detail timestamp is rendered in UTC.",
        ],
        "firmware_menus": firmware_menus,
        "sources": source_hashes(),
        "captures": captures,
    }


def build_index(manifest):
    captures = manifest["captures"]
    lines = [
        "# Waffle UI host renders",
        "",
        "> **Code-generated host renders with EXAMPLE dynamic data — not hardware photos and not hardware-verified.**",
        "",
        "The images are decoded directly from framebuffers produced by the real "
        "`UIHandler.cpp` and u8g2 sources. Navigation uses the public `UIHandler` "
        "button handlers; `capture.cpp` directly includes `UIHandler.cpp` for the "
        "firmware's actual menu labels and counts. See `manifest.json` for source "
        "SHA-256 hashes, raw framebuffer hashes, PNG hashes, navigation buttons, "
        "firmware menu metadata and fixture disclosure.",
        "",
        "## Regenerate",
        "",
        "```sh",
        "python3 tools/ui_docs/render.py",
        "PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tools/ui_docs -p 'test_*.py' -v",
        "```",
        "",
        "## Display and fixtures",
        "",
        f"- Logical framebuffer: **{WIDTH}×{HEIGHT}**; PNGs are **{WIDTH * PNG_SCALE}×{HEIGHT * PNG_SCALE}** (nearest-neighbor, {PNG_SCALE}×).",
        "- Firmware configuration: `ST7567`, `RELEASE`, `S3MINI`; full-buffer `u8g2_Setup_st7567_enh_dg128064i_f`.",
        "- Callsign `EXAMPLE`, revision `host-render`, reset reason `Power on`; all names, messages, RICs, RSSI values and counts are invented examples.",
        "- Detail timestamp is fixed at `2025-01-01T00:00:00Z`; idle wall-clock time is hidden and ticker phases use explicit host-timer advances.",
        "",
        "## Coverage and limitations",
        "",
        f"Captured **{len(captures)} screens** in states: "
        + ", ".join(f"`{state}`" for state in manifest["coverage"]["captured_states"])
        + ".",
        "",
        "- `SET_CALLSIGN` is not captured: its draw/handler functions exist, but no current public handler transition reaches it; the source marks callsign editing as web-UI-only.",
        "- The PNG is the logical `U8G2_R0` framebuffer. Hardware flip mode, contrast, SPI/GPIO and panel timing are stubbed, so these are not electrical or physical panel simulations.",
        "- Host time advances only for explicit captures. Manual detail scrolling and selected idle/Network ticker phases are included; other auto-scroll phases are not exhaustive.",
        "",
        "## Screen inventory",
        "",
        "| Capture | State | Menu path | PNG |",
        "|---|---|---|---|",
    ]
    for capture in captures:
        path = capture["menu_path"].replace("|", "\\|")
        lines.append(
            f"| `{capture['id']}` | `{capture['state']}` | {path} | "
            f"[{capture['image']}]({capture['image']}) |"
        )
    lines.append("")
    return "\n".join(lines)


def write_outputs(manifest, index):
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    for old_image in OUTPUT_DIR.glob("*.png"):
        old_image.unlink()
    for capture in manifest["captures"]:
        (OUTPUT_DIR / capture["image"]).write_bytes(capture.pop("_png_data"))
    index_data = index.encode("utf-8")
    (OUTPUT_DIR / "index.md").write_bytes(index_data)
    manifest["generated_files"] = {
        "index": "index.md",
        "index_sha256": sha256(index_data),
        "images": [capture["image"] for capture in manifest["captures"]],
    }
    (OUTPUT_DIR / "manifest.json").write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )


def main():
    compile_capture()
    captures = load_captures()
    manifest = build_manifest(captures, load_firmware_menus())
    index = build_index(manifest)
    write_outputs(manifest, index)
    print(f"Wrote {len(captures)} PNGs, manifest.json and index.md to {relative(OUTPUT_DIR)}")
    if "--keep-build" not in sys.argv[1:]:
        shutil.rmtree(BUILD_DIR)
    else:
        print(f"Kept raw framebuffers and objects in {relative(BUILD_DIR)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
