# Firmware development quick start

Use this guide to build, test, flash, and package the Waffle firmware. Run
commands from the `Waffle_sw` repository root unless a section says otherwise.

## Supported build environments

The current `waffle_platformio/platformio.ini` defines exactly two environments:

| Environment | Board | Framework | Defines | Main use |
|-------------|-------|-----------|---------|----------|
| `lolin-s3-mini-sx1278-debug` | Lolin S3 Mini | ESP-IDF | `DEBUG`, `ST7567`, `S3MINI`, `SX1278` | Debug, alpha, and nightly builds |
| `lolin-s3-mini-sx1278-release` | Lolin S3 Mini | ESP-IDF | `RELEASE`, `ST7567`, `S3MINI`, `SX1278` | Stable releases |

Both environments use a 128 × 64 ST7567 display, 4 MB flash, DIO mode, and an
80 MHz flash frequency. The monitor speed is 115200 baud.

Older TTGO, SSD1306, and SX1262 source files and pin maps remain in the
repository. They are not environments in the current `platformio.ini`. Do not
select them as if they were current release targets.

## Requirements

- Git with recursive submodule support.
- Python 3, `venv`, and `pip`.
- PlatformIO Core. The first build downloads the Espressif32 platform, ESP-IDF,
  and toolchain packages.
- `esptool` for direct erase operations.
- Bash and `sed` on `PATH` for the host tests. These are standard on macOS and
  Linux. On Windows, use Git Bash or WSL.
- A Lolin S3 Mini board, an ST7567 display, an SX1278 radio, and a data-capable
  USB cable for hardware tests.
- Chrome or Edge for the separate WebUI.

The `u8g2` display library is a Git submodule. A recursive clone is required.

## macOS setup

1. Install Git and Python with Homebrew:

   ```bash
   brew install git python
   ```

   If Python came from python.org, you can skip the Python package.

2. Clone the firmware and its submodules:

   ```bash
   git clone --recursive https://github.com/Jankyneering/Waffle_sw.git
   cd Waffle_sw
   ```

3. Create and activate an isolated Python environment:

   ```bash
   python3 -m venv "$HOME/.platformio-venv"
   source "$HOME/.platformio-venv/bin/activate"
   python -m pip install --upgrade pip platformio esptool
   pio --version
   ```

For an existing checkout, initialize the submodules with:

```bash
git submodule update --init --recursive
```

## Linux setup

1. Install Git, Python, `venv`, `pip`, Bash, and `sed` with your package
   manager. For example:

   ```bash
   # Fedora, Rocky Linux, or RHEL
   sudo dnf install git python3 python3-pip bash sed
   ```

   ```bash
   # Debian or Ubuntu
   sudo apt update
   sudo apt install git python3 python3-venv python3-pip bash sed
   ```

2. Clone the firmware and its submodules:

   ```bash
   git clone --recursive https://github.com/Jankyneering/Waffle_sw.git
   cd Waffle_sw
   ```

3. Create and activate the Python environment:

   ```bash
   python3 -m venv "$HOME/.platformio-venv"
   source "$HOME/.platformio-venv/bin/activate"
   python -m pip install --upgrade pip platformio esptool
   pio --version
   ```

The release workflow runs on `ubuntu-latest` with Python 3.12. Local Linux
flash commands depend on your distribution and serial device name.

## Windows build setup

The repository has no Windows CI runner or verified Windows flash procedure.
The following build steps are provided for convenience and are not represented
as CI-verified.

1. Install Git for Windows and Python 3 from python.org. Enable the `py`
   launcher.
2. Open PowerShell and clone the repository:

   ```powershell
   git clone --recursive https://github.com/Jankyneering/Waffle_sw.git
   cd Waffle_sw
   ```

3. Create and activate the Python environment:

   ```powershell
   py -3 -m venv "$HOME\.platformio-venv"
   & "$HOME\.platformio-venv\Scripts\Activate.ps1"
   python -m pip install --upgrade pip platformio esptool
   pio --version
   ```

The host tests also invoke Bash and `sed`. Stock PowerShell does not provide
these tools. Use Git Bash or WSL for the host tests. Windows test execution is
not verified by repository automation.

Use the separate [WebUI development guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/development.md)
for WebUI setup on Windows. Browser and USB steps also require local
verification. Install the board's USB driver if Windows does not show the
serial port.

## Build the firmware

Activate the Python environment first. Then run:

```bash
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-debug
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-release
```

Build the default SPIFFS image for an environment with:

```bash
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-debug -t buildfs
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-release -t buildfs
```

The SPIFFS image uses `waffle_platformio/data/config.json`,
`messages.csv`, and `ringtones.json`. Review these files before you build or
upload the image.

Build outputs are under `waffle_platformio/.pio/build/<environment>/`.
PlatformIO also generates `sdkconfig.<environment>`. An existing environment
`sdkconfig` takes precedence over `sdkconfig.defaults`. Review it after a
platform or ESP-IDF update. A clean target does not make the configuration
rely on defaults.

Both S3 Mini environments must use `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` as the
primary console. The secondary USB serial console is output-only and cannot
receive WebUI commands. Keep `CONFIG_ESP_CONSOLE_SECONDARY_NONE=y` and the
matching `CONFIG_CONSOLE_UART_NUM=-1` alias.

## Run the host tests

With the Python environment active, run:

```bash
python tests/host/run_tests.py
```

The Python code uses the standard library. Workflow tests also invoke the
Bash and `sed` executables, so both must be on `PATH`. A host C++ compiler or
Zig is required for the compiled repeater-name, radio-handoff,
scrolling-configuration, and message-store behavior tests. On Windows, use Git
Bash or WSL; Windows test execution is not verified by repository automation.

The tests check packaging rules, factory data privacy, workflow syntax, WebUI
controls, repeater-name sanitization and expiry, radio-handoff policy (mode
strings, timeout limits, exact timer boundaries, and RF-activity timer reset),
handoff integration/source checks for factory defaults, legacy migration,
runtime guards, and serial upload/status, scrolling-speed configuration and
pager/WebUI application, rolling 256-message append/migration, valid-index
read/unread/delete edits, staged append/clear failure preservation, read-only
ambiguity checks, explicit message-only reset, SPIFFS shared-object alias and
interrupted-copy and aliased-restore commit regressions, four-name reset,
boot compaction, on-demand mount/ready recovery, active-restore mutation blocking,
explicit abort and idle expiration, empty-alias and cleanup-failure regressions,
failed-mutation generation invalidation,
summary-read failure handling, validity-latched rebuild retries,
map-before-generation publication, notification store-lock/generation checks,
store-generation invalidation,
generation-checked serial edits, embedded-HTML bulk identity/generation checks,
strict serial parsing, write-failure preservation, SPIFFS capacity reserves,
radio stop/start driver source invariants, the known RX start sequence, and
documentation consistency. They do not exercise physical radio registers,
over-air reception, actual RSSI/WiFi expiry, RF sleep/wake, WiFi disconnect
timing, SPIFFS wear from staged full-store rewrites, task stack high-water
marks, or on-pager behavior. Auto handoff, RF sleep/wake, rolling storage on the
device, and the new scrolling/display behavior still require hardware verification.

Test the code-generated UI documentation separately with a host C++ compiler:

```bash
python3 tools/ui_docs/render.py
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tools/ui_docs -p 'test_*.py' -v
```

See the [UI renderer guide](../tools/ui_docs/README.md) for compiler selection,
fixture disclosures, and verification limits.

## Flash the firmware

Replace `PORT` with your actual serial port. Close PlatformIO Monitor, esptool,
the WebUI, and other serial terminals first.

macOS example from the existing documentation:

```bash
PORT=/dev/cu.usbmodem1101
```

Linux example only; replace it with the port on your system:

```bash
PORT=/dev/ttyACM0
```

Set the environment and upload the application:

```bash
ENV=lolin-s3-mini-sx1278-debug
pio run --project-dir waffle_platformio -e "$ENV" --upload-port "$PORT" -t upload
```

Upload the SPIFFS image only when you intend to replace the device's SPIFFS
contents:

```bash
pio run --project-dir waffle_platformio -e "$ENV" --upload-port "$PORT" -t uploadfs
```

`uploadfs` writes the host `waffle_platformio/data` image to the device. It can
replace the device's configuration, ringtones, and stored messages. Back up the
pager first with the WebUI.

## Erase operations

**Erase the entire flash only when necessary.** This removes firmware,
configuration, messages, ringtones, and NVS data:

```bash
python -m esptool --chip esp32s3 --port "$PORT" erase_flash
```

To erase only the current SPIFFS region, use the offset and size from
`waffle_platformio/partitions.csv`. The current layout uses `0x210000` and
`0xF0000`:

```bash
python -m esptool --chip esp32s3 --port "$PORT" erase_region 0x210000 0xF0000
```

Check `partitions.csv` before you use these values on another revision. Factory
recovery through the WebUI is the documented way to restore a blank device. See
the [WebUI user guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/user-guide.md#factory-recovery).

## Package a release locally

The packaging tool validates the channel, environment, partition layout, image
sizes, flash settings, hashes, and factory data. It writes release artifacts to
`release/`.

Example only; set the values for your intended build:

```bash
VERSION=v1.2.3
BUILT_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
COMMIT="$(git rev-parse HEAD)"
ENVIRONMENT=lolin-s3-mini-sx1278-release
CHANNEL=release

python3 tools/build_release_manifest.py \
  --version "$VERSION" \
  --built-at "$BUILT_AT" \
  --commit "$COMMIT" \
  --repository "Jankyneering/Waffle_sw" \
  --environment "$ENVIRONMENT" \
  --channel "$CHANNEL"
```

CI sets `CODE_REV` in `waffle_platformio/src/config.h` before compilation. Set a
deliberate local version before building if you need one. Do not accidentally
commit a generated version change.

Factory packaging requires clean factory data: blank RIC and WiFi slots, no
private credentials or messages, and blank custom ringtones. The intentional
factory defaults include `N0CALL` and time RIC `208`. Packaging rejects unknown
or legacy fields.

The output includes the application and factory binaries, `manifest.json`, the
exact `sdkconfig.<environment>`, `partitions.csv`, and `notes.md`. Review these
files before publication. Stable tags and releases require maintainer approval.

## Release channels

| Channel | Source | Tag format | Environment |
|---------|--------|------------|-------------|
| Stable | `main` | `v0.0.1` and later semantic versions | `lolin-s3-mini-sx1278-release` |
| Nightly / RC | `dev` | `nightly-YYYYMMDD-HHMMSS` | `lolin-s3-mini-sx1278-debug` |
| Feature alpha | Feature branches | `alpha-<branch>-YYYYMMDD-HHMMSS` | `lolin-s3-mini-sx1278-debug` |

The shared workflow is `.github/workflows/build-release.yml`. The trigger
workflows are `release.yml`, `nightly-alpha.yml`, and `alpha.yml`. Timestamps
are UTC. The nightly job skips a build when the commit or source tree is
unchanged.

## Contributing

Use `main` for stable releases, `dev` for nightly integration, and focused
feature branches for alpha builds. History squashing, force-pushes, and stable
tag publication require explicit maintainer approval.

The project VSCode C++ fallback style is:

```json
{
  "BasedOnStyle": "LLVM",
  "UseTab": "Never",
  "IndentWidth": 4,
  "TabWidth": 4,
  "AllowShortIfStatementsOnASingleLine": true,
  "IndentCaseLabels": false,
  "ColumnLimit": 0,
  "AccessModifierOffset": -4,
  "NamespaceIndentation": "All",
  "FixNamespaceComments": false,
  "AlignConsecutiveAssignments": "AcrossEmptyLines"
}
```
