# UI documentation renderer

This directory contains a host renderer for the real Waffle UI. It compiles
`waffle_platformio/lib/UIHandler/UIHandler.cpp` and the required sources from
`waffle_platformio/components/u8g2/csrc` unchanged. It defines `ST7567`,
`RELEASE`, and `S3MINI`.

`capture.cpp` directly includes the real `UIHandler.cpp`. Capture labels and
loop bounds therefore use the firmware's actual menu arrays and counts. Only
ESP-IDF, FreeRTOS, GPIO, timing, and display-hardware callbacks are stubbed.
The C++ driver navigates through public `UIHandler` methods. Python does not
implement menus or drawing.

**All PNGs are code-generated host renders with clearly labeled EXAMPLE fixture
data. They are not hardware photos. No hardware verification is performed.**
Callsigns, messages, RICs, RSSI values, counts, and timestamps are invented
examples in `capture.cpp`.

## Dependencies

- Python 3. The renderer uses only the Python standard library and no network
  access.
- A host C99/C++17 compiler and linker. It must support `-ffunction-sections`,
  `-fdata-sections`, and `--gc-sections`. Typical choices are GCC, Clang, or Zig.
- No ESP-IDF, PlatformIO, display, or radio installation is needed.

Compiler selection uses this order:

1. `CC` and `CXX` together.
2. `ZIG`.
3. System `cc` and `c++`.
4. `zig` on `PATH`.

There is no machine-specific compiler fallback.

## Regenerate and test

From the repository root:

```sh
python3 tools/ui_docs/render.py
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tools/ui_docs -p 'test_*.py' -v
```

Examples with explicit compiler overrides:

```sh
CC=cc CXX=c++ python3 tools/ui_docs/render.py
ZIG=zig python3 tools/ui_docs/render.py
```

The renderer uses `.build/` under this directory for objects, the executable,
and raw framebuffers. It removes this directory after success. Pass
`--keep-build` to retain it for debugging. Generated files are written only to
`docs/ui/`:

- `*.png`: 512×256, 4× nearest-neighbor grayscale renders of the actual 128×64
  u8g2 framebuffer.
- `manifest.json`: screen inventory, menu paths, button sequences,
  firmware-derived menu labels/counts, state coverage, fixture disclosure,
  limitations, and SHA-256 hashes for production sources, raw framebuffers,
  and PNGs.
- `index.md`: generated linked screen inventory and regeneration instructions.

The tests check current source hashes, framebuffer/PNG dimensions and hashes,
menu/state coverage, captured menu counts/indices/labels against the firmware
arrays, selected-row scrollbar geometry, short-list scrollbar omission, Last
Message ticker wrapping and metadata, scrolling-speed settings coverage, PNG
structure, the u8g2 vertical-LSB bit order, generated file consistency, and
compiler overrides.

## Coverage and limitations

Captures include splash, blank, and idle variants, including scrolled identity
and Last Message tickers, ticker wrapping, and Last Message metadata. They also
include every root, settings, and message-options selection, plus all four
scrolling-speed labels. Other captures cover the Network screen and its scrolled
repeater name, empty and scrolled message/RIC lists, message detail and manual
scrolling, confirmations, popup-driven mark-read choices, RICs, and About paths.

`SET_CALLSIGN` is documented as unreachable because no current public handler
enters it. Its source says callsign editing is web-UI-only.

PNGs show the logical `U8G2_R0` framebuffer. ST7567 flip mode, contrast,
SPI/GPIO electrical behavior, and panel timing are not emulated. Host time is
fixed except for explicit ticker-phase advances, which keeps output
reproducible. Idle wall-clock time is hidden. Manual detail scrolling and
selected idle/Network ticker phases are captured; other animation phases are
not exhaustive.
