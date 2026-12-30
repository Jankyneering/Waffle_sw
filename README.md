# Waffle_sw

Firmware for Waffle, a compact POCSAG pager. The current firmware receives and
decodes POCSAG messages, stores them in SPIFFS, and shows them on a 128 × 64
display with three buttons.

## Documentation

- [Development quick start](docs/development.md) — macOS, Linux, and convenience
  Windows setup, builds, tests, flashing, packaging, and release channels.
- [Pager user guide](docs/user-guide.md) — buttons, menus, messages, settings,
  and code-generated display screenshots.
- [Firmware reference](docs/reference.md) — configuration, storage formats,
  ntfy, the receive pipeline, and all serial commands.
- [UI renderer guide](tools/ui_docs/README.md) — regenerate the display images
  from the real `UIHandler` and `u8g2` sources.

## Current build targets

The current `waffle_platformio/platformio.ini` defines two environments:

| Environment | Board and radio | Display | Use |
|-------------|-----------------|---------|-----|
| `lolin-s3-mini-sx1278-debug` | Lolin S3 Mini + SX1278 | ST7567, 128 × 64 | Debug, alpha, and nightly |
| `lolin-s3-mini-sx1278-release` | Lolin S3 Mini + SX1278 | ST7567, 128 × 64 | Stable releases |

Both targets use ESP-IDF, 4 MB flash, DIO mode, and an 80 MHz flash frequency.
Pin assignments are in [`waffle_platformio/src/config.h`](waffle_platformio/src/config.h).

Older TTGO, SSD1306, and SX1262 source files remain for reference. They are not
current PlatformIO environments.

## Quick start

Requirements: Git, Python 3, PlatformIO Core, and recursive submodules. The
first build downloads the Espressif32 platform and ESP-IDF toolchain.

### macOS or Linux

```bash
git clone --recursive https://github.com/Jankyneering/Waffle_sw.git
cd Waffle_sw
python3 -m venv "$HOME/.platformio-venv"
source "$HOME/.platformio-venv/bin/activate"
python -m pip install --upgrade pip platformio esptool
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-debug
```

Run the host tests with:

```bash
python tests/host/run_tests.py
```

See the [development guide](docs/development.md) for Linux packages, release
builds, SPIFFS images, corrected upload commands, and packaging.

### Windows

Convenience build steps are in the
[Windows development section](docs/development.md#windows-build-setup). The
repository does not run Windows CI and does not provide a verified Windows
flash procedure.

## WebUI

The WebUI is maintained in
[`Waffle-WebUI`](https://github.com/Jankyneering/Waffle-WebUI). It provides
configuration, backups, a live display mirror, virtual buttons, message tools,
and firmware updates.

```bash
git clone https://github.com/Jankyneering/Waffle-WebUI.git
cd Waffle-WebUI
python3 tools/serve_webui.py --host 127.0.0.1 --port 8000
```

Open <http://127.0.0.1:8000/webserial_config.html> in Chrome or Edge. Use
`py -3` instead of `python3` in Windows PowerShell. WebSerial requires HTTPS or
localhost. The browser connects directly to the pager at 115200 baud.

See the [WebUI user guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/user-guide.md)
and [WebUI development guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/development.md).

## Source layout

- `waffle_platformio/` — ESP-IDF/PlatformIO firmware, UI, radio, and data files.
- `waffle_platformio/lib/UIHandler/` — menu state, button handling, and display
  drawing.
- `tools/build_release_manifest.py` — release validation and packaging.
- `tools/ui_docs/` — host renderer for code-generated UI documentation images.
- `tests/host/` — standard-library host tests.
- `.github/workflows/` — alpha, nightly, and stable build workflows.

## Contributing

Use `main` for stable releases, `dev` for nightly integration, and focused
feature branches for alpha builds. History squashing, force-pushes, and stable
tag publication require explicit maintainer approval. See the
[development guide](docs/development.md#contributing) for the project style.

## License & Acknowledgements

Made with ❤️, lots of ☕️, and lack of 🛌

[![License: AGPL v3](https://www.gnu.org/graphics/agplv3-155x51.png)](https://www.gnu.org/licenses/agpl-3.0.en.html)
[GNU AGPLv3](https://www.gnu.org/licenses/agpl-3.0.en.html)

Radio protocol reference: POCSAG (Post Office Code Standardisation Advisory Group), BCH(32,21) codeword format per ETSI EN 300 310.
