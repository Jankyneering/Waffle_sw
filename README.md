# Waffle_sw

Software for Waffle, a compact Pager and general RF multitool.

Open-source POCSAG receiver with SX1278 transmit and ntfy-to-UHF bridge support, built on ESP32 + SX1278/SX1262 + LCD + 3 buttons.

## Table of Contents

- [What's New](#whats-new)
- [Hardware](#hardware)
- [Compiling & Installing](#compiling--installing)
  - [macOS PlatformIO](#macos-platformio)
  - [Erase and reflash](#erase-and-reflash)
  - [WebSerial Configuration Tool](#webserial-configuration-tool)
  - [POCSAG transmit and bridge](#pocsag-transmit-and-bridge)
  - [Firmware updates](#firmware-updates)
  - [config.json](#configjson)
  - [ntfy notifications](#ntfy-notifications)
  - [TTGO LoRa32](#ttgo-lora32)
- [Architecture](#architecture)
- [Serial Command Reference](#serial-command-reference)
- [Contributing](#contributing)
- [License & Acknowledgements](#license--acknowledgements)

## What's New

### Stability fixes (random resets)

- **ISR safety**: Button ISRs no longer call UI functions directly. They set volatile flags that are processed in the UI task context with software debounce (50ms).
- **Memory leaks**: `readConfig()` now frees `fileContent` and calls `cJSON_Delete()`. Static buffers replace heap-allocated globals.
- **Stack sizes**: Reduced from 100KB (UI) / 50KB (radio) to 8KB each. LED task reduced to 2KB.
- **Log spam**: Removed `esp_log_level_set("*", ESP_LOG_VERBOSE)` which set all tags to verbose.
- **I2C driver**: Replaced the legacy I2C API with the ESP-IDF master driver and dynamically sized display transfers.
- **Watchdog**: All tasks now subscribe to and feed the task watchdog (10s timeout).
- **Buffer overflow**: `displayMessage()` now properly null-terminates. Message buffer enlarged to 128 bytes.
- **u8g2 pass-by-value**: `drawRSSIbars()` and `createMenuBar()` now take `u8g2_t*` instead of copying the struct.
- **VLA removed**: Variable-length array in radio code replaced with fixed buffers.

### Lightweight radio drivers — SX1278 and SX1262

The RadioLib dependency (and the broken `RadioLib_esp32_hal`) has been replaced with two self-contained drivers sharing a common API, selectable via build flag:

**SX1278** (`-D SX1278`) — FSK packet mode, direct register access:
- 1200 baud, 4.5 kHz deviation, NRZ
- Hardware sync-word detection on POCSAG batch sync (`0x7CD215D8`)
- 64-byte FIFO = exactly one POCSAG batch (16 codewords)
- DIO0 (PayloadReady) interrupt
- Simpler SPI protocol (1 address byte + data)

**SX1262** (`-D SX1262`) — GFSK mode, command-based SPI:
- 1200 baud, 4.5 kHz deviation, NRZ, 11.7 kHz RX bandwidth
- Hardware sync-word detection on POCSAG batch sync (`0x7CD215D8`)
- Fixed-length 64-byte packets
- DIO1 interrupt + BUSY pin flow control
- Lower power consumption, smaller package

**Shared (both drivers):**
- Software BCH(32,21) decoding with single-bit error correction
- 7-bit ASCII message unpacking across codeword boundaries
- FreeRTOS queue for decoded messages
- No external dependencies beyond ESP-IDF SPI/GPIO drivers

### WebSerial configuration tool

`tools/webserial_config.html` — serve it with `tools/serve_webui.py`, then open it in Chrome/Edge and connect over USB serial.

**Features:**
- **📺 Live screen mirror** — see the device's LCD in real-time on an HTML canvas. Auto-refresh every 2s.
- **🕹️ Virtual buttons** — click ▲ ● ▼ in the browser to navigate the device UI remotely.
- **📨 Live message feed** — auto-polls for new POCSAG messages every 5s.
- **⚙️ Configuration** — edit callsign, RICs, and alert priorities without reflashing.
- **📡 POCSAG Transmit** — send a manual 80-character message or enable the all-RIC ntfy-to-UHF bridge.
- **🔄 Update channels** — select feature alpha, stable release, or the latest five nightly/RC builds.

### POCSAG transmit and bridge

The **📡 POCSAG Transmit** tab sends one alphanumeric message to a RIC from 1 through 2097151. Manual messages contain 1–80 printable ASCII characters and use the configured `FREQUENCY + OFFSET`. Configuration writes retune subsequent RX and TX operations and return an error if the new radio state cannot be applied. The firmware acknowledges the serial command after the timed over-air stream finishes or an SPI/timing error occurs. TX currently requires the `SX1278` driver; SX1262 and SX1278 direct-mode builds remain receive-only.

The bridge checkbox is saved as `POCSAG_BRIDGE_ENABLED` and applies through **Write Bridge Setting** or **Settings → Actions → Write to Device**. When enabled, Waffle continues WiFi/ntfy polling but disables RF reception. Every valid ntfy notification is sanitized and transmitted, **including RICs that are absent or disabled in the local slot list**. Local storage, popups, and ringtones still use the enabled-slot settings. Bridge text is limited to 80 bytes; line breaks are preserved, other unsupported characters are replaced, and long messages are truncated. The ntfy cursor advances only after successful delivery; a failed message is retried before later messages on subsequent polls.

The status bar shows `TX` instead of RF RSSI bars in bridge mode; the separate WiFi icon remains unchanged. Manual TX temporarily stops RX and restores it afterward only when bridge mode is off. The SX1278 TX path uses a software-generated 576-bit preamble, a sync codeword before every 16-codeword batch, BCH(32,21) with even parity, and direct carrier-frequency writes at 1200 baud with nominal 4.5 kHz shift and a conservative 10 dBm PA_BOOST setting. On the S3 Mini, the radio holds the shared SPI bus during TX and register restoration so display transactions cannot stretch the timed bits. Standby shutdown uses bounded retries with register readback, and bridge failures trigger another shutdown attempt. Only retransmit messages on frequencies and with content you are authorized to use. RF transmission and antenna/load requirements must be validated on the actual hardware.

### Display power, indicators, and scrolling

`BACKLIGHT_SLEEP_TIME` controls how long the backlight stays on after activity (10–120 seconds, default 10). `DISPLAY_SLEEP_TIME` controls LCD power saving (10–300 seconds); the default is `0` (never sleep), preserving the current always-on panel behavior. Both are editable in the device Settings menu and the Web UI. Adding `-D DISPLAY_ALWAYS_ON` to an environment's `build_flags` overrides the runtime LCD sleep setting and keeps the panel on.

Buttons and enabled, non-XTIME RIC messages wake the display and reset its inactivity timers. Clock updates, WiFi status, RSSI updates, and other redraws do not wake it. The idle **Last:** ticker continues advancing while the backlight is off. Message popups and detail views preserve explicit line breaks, wrap at spaces when possible, and loop their auto-scroll back to the top; embedded line breaks are shown as spaces only in the single-line idle ticker.

The clock appears only on the main idle screen. RF RSSI bars use UHF radio measurements only; network messages use the existing `-1` no-RF sentinel and do not show RF bars or numeric RSSI. The WiFi icon separately shows the connected AP's signal level, sampled with `esp_wifi_sta_get_ap_info()`.

### Time settings

**Settings → Time settings** selects the automatic clock source. `TIME_SOURCE: 0` uses the configured time RIC and is the default, including for older configurations; `TIME_SOURCE: 1` uses WiFi NTP. RIC mode ignores NTP. WiFi mode ignores time-RIC updates unless `TIME_RIC_FALLBACK` is enabled and NTP is unavailable. Changing the source invalidates the previous automatic clock until the new source or a manual update sets it.

RIC 200/216 XTIME messages are treated as UTC. RIC 208/224 messages are treated as local wall time and converted to the internal UTC clock using `TIMEZONE_OFFSET_H`; the same fixed offset is used for local display. The offset is expressed in hours and supports fractional values rounded to the nearest minute. Daylight saving time is not automatic, so the offset must match the time RIC's local timezone. WiFi mode uses NTP for the UTC clock and applies the saved offset for display. Optional `TIME_RIC_FALLBACK` allows direct RIC updates while WiFi or NTP is unavailable; a successful NTP sync suppresses fallback again. The option defaults to off.

Push-delivered XTIME messages from ntfy or DAPNET cannot initialize an invalid clock or move it backward. Fresh messages use their timestamp to compensate for transport delay and XTIME's minute precision, allowing a slow clock to be corrected without resetting it to an old minute. Messages more than 60 seconds old, timestamps more than 300 seconds ahead of the pager, content/timestamp mismatches over 90 seconds, and forward corrections over 300 seconds are rejected. Direct RF and simulated RF time messages retain the existing update behavior.

**Set time from WebUI** sends the browser's current Unix time with `SET_TIME <epoch> [offset-hours]`, regardless of the selected automatic source. When **Use the browser's current UTC offset when setting time** is enabled (the default), the WebUI detects the current browser offset, including fractional-hour and current DST offsets, sends it as the optional second argument, and saves it on the pager. Disable that option to retain the manually configured offset and use the legacy one-argument command. This manual update can initialize the clock before the first time RIC arrives, including the initial ntfy timestamp baseline; subsequent automatic updates still follow the selected source. NTP supplies UTC only and cannot detect an IANA region or DST rules, so the saved fixed offset must be refreshed after a DST change.

### RIC notification priorities, patterns, and melodies

Each RIC has a priority from 0 to 5 (5 is highest), a ringtone pattern, and a vibration pattern. A strictly higher-priority notification replaces the current popup or mark-read screen immediately; equal and lower-priority notifications remain pending. The replaced notification is requeued with its original order, and pending notifications retain FIFO order when no popup is active.

Ringtone patterns 0–4 select single, double, triple, long, and urgent fixed-frequency PWM rhythms at 2000 Hz. Vibration patterns 0–4 retain their GPIO rhythms. They apply when the corresponding Notify, Buzz, or Vib option is enabled. The WebUI **Settings → Notifications** collapsible section shows only RIC slots with **On** enabled and labels them `Slot X - <RIC> - <COMMENT>` when a comment is present. Use **Settings → Actions → Write to Device** to save the edited notification settings.

Ringtone pattern 5 plays three rising frequency sweeps from 500 to 2500 Hz. Every buzzer pattern uses LEDC PWM and requires a passive piezo buzzer on the BUZZER pin; the buzzer is not driven as a simple GPIO on/off output. Browser previews use Web Audio, and vibration previews use the browser vibration API when available.

Ringtone patterns 6–15 select ten shared custom melodies. Each slot has an optional name of up to 31 UTF-8 bytes and is blank and silent by default. The notes editor accepts tokens such as `C4:200`, `F#4:150`, `Bb3:300`, and `R:100` (rest), with at most 64 notes/rests, durations of 20–2000 ms, and 5000 ms total. Standard MIDI format 0/1 files with PPQN timing can be imported into the selected custom slot; tempo changes and multiple tracks are supported, and chords are flattened into a monophonic sequence. Larger imports are truncated to fit the entry and duration limits, with a warning showing the original and retained counts.

Custom names and melodies are stored separately from RIC settings in `/spiffs/ringtones.json`. A completed **Write to Device** stages all ten slots, commits the dedicated file with temporary/backup rotation, and reads the library back for verification when custom data is present. Both config-only and full-device backups include the `CUSTOM_RINGTONES` array, and restoring either backup writes it back to the pager. When an older backup with per-RIC `rt: 5`, `rn`, and `notes` is loaded, the WebUI migrates up to ten melodies into available custom slots; larger legacy libraries are rejected rather than silently reassigned.

## Hardware

| Component | Description |
|-----------|-------------|
| MCU | ESP32 (TTGO LoRa32 V1 or Lolin S3 Mini) |
| Radio | SX1278 **or** SX1262 (selected via build flag) |
| Display | SSD1306 (I2C) or ST7567 (SPI), 128x64 |
| Input | 3 buttons (UP, OK, DOWN) with interrupt + debounce |
| Storage | SPIFFS for config.json, ringtones.json, and messages.csv |

### Pin mapping (TTGO LoRa32 V1)

| Signal | GPIO | SX1278 | SX1262 | Notes |
|--------|------|--------|--------|-------|
| LORA_SCK | 5 | ✓ | ✓ | SPI clock |
| LORA_MISO | 19 | ✓ | ✓ | SPI MISO |
| LORA_MOSI | 27 | ✓ | ✓ | SPI MOSI |
| LORA_SS | 18 | ✓ | ✓ | CS (NSS) |
| LORA_DIO0 | 26 | ✓ | — | SX1278 PayloadReady IRQ |
| LORA_DIO1 | 26 | — | ✓ | SX1262 main IRQ |
| LORA_DIO1 | 35 | ✓ | — | SX1278 optional sync detect |
| LORA_BUSY | 35 | — | ✓ | SX1262 BUSY status |
| LORA_RST | 23 | ✓ | ✓ | Radio reset |
| PIN_SDA | 21 | ✓ | ✓ | SSD1306 I2C data |
| PIN_SCL | 22 | ✓ | ✓ | SSD1306 I2C clock |
| UP | 13 | ✓ | ✓ | Button (active low) |
| OK | 15 | ✓ | ✓ | Button (active low) |
| DOWN | 2 | ✓ | ✓ | Button (active low) |
| LED | 25 | ✓ | ✓ | Status LED |
| BUZZER | 4 | ✓ | ✓ | GPIO presets; PWM melodies with a passive piezo buzzer |

### Pin mapping (Lolin S3 Mini)

| Signal | GPIO | Notes |
|--------|------|-------|
| Shared SPI SCK / MOSI / MISO | 12 / 11 / 13 | Radio and ST7567 share SCK/MOSI; MISO is radio only |
| ST7567 CS / DC / RST / backlight | 18 / 21 / 16 / 17 | SPI display |
| Radio CS | 10 | Separate from display CS |
| Radio RST | Not connected | Internal power-on reset |
| SX1278 packet DIO0 | 14 | PayloadReady IRQ |
| SX1278 direct DIO1 / DIO2 | 38 / 7 | Recovered clock / demodulated data |
| SX1262 DIO1 / BUSY | 14 / 38 | Main IRQ / chip status |
| UP / OK / DOWN | 1 / 15 / 2 | Buttons, active low |
| LED / buzzer / vibrator | 5 / 4 / 6 | Notification outputs |

Use 3.3 V power and a common ground. GPIO13 is reserved for radio MISO; do not connect a button to it.

### Build environments

| Environment | Radio | Board | Display |
|-------------|-------|-------|---------|
| `lolin-s3-mini-sx1278-debug` | SX1278 | Lolin S3 Mini | ST7567 |
| `lolin-s3-mini-sx1278-release` | SX1278 | Lolin S3 Mini | ST7567 |

The debug environment uses `DEBUG` for alpha/nightly builds. The release environment uses exactly `RELEASE`, `ST7567`, `S3MINI`, and `SX1278` for stable builds. `sdkconfig.defaults` supplies the required 4MB flash, DIO mode, 80MHz flash frequency, and bootloader/partition offsets to newly generated environment configurations; an existing environment sdkconfig takes precedence.

## Compiling & Installing

### macOS PlatformIO

Install PlatformIO Core in a Python virtual environment:

```bash
brew install python
python3 -m venv "$HOME/.platformio-venv"
source "$HOME/.platformio-venv/bin/activate"
python -m pip install --upgrade pip platformio
pio --version
```

If Python was installed from python.org instead of Homebrew, skip `brew install python`. To make `pio` available in future terminals:

```bash
echo 'export PATH="$HOME/.platformio-venv/bin:$PATH"' >> ~/.zshrc
source ~/.zshrc
```

The VSCode **PlatformIO IDE** extension (`platformio.platformio-ide`) can also manage PlatformIO Core itself.

Update PlatformIO Core and the Espressif platform packages with:

```bash
source "$HOME/.platformio-venv/bin/activate"
python -m pip install --upgrade platformio
pio pkg update --global --platform espressif32
pio --version
pio pkg list --global
```

Clean and rebuild after updating so old objects and generated configuration are not reused:

```bash
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-debug -t clean
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-debug
pio run --project-dir waffle_platformio -e lolin-s3-mini-sx1278-release
```

### Erase and reflash

Some PlatformIO espressif32 versions do not provide an `erase_flash` project target. Use esptool directly instead:

```bash
source "$HOME/.platformio-venv/bin/activate"
python -m pip install --upgrade esptool

ENV=lolin-s3-mini-sx1278-debug
PORT=/dev/cu.usbmodem1101

python -m esptool --chip esp32s3 --port "$PORT" erase_flash
pio run -e "$ENV" --upload-port "$PORT" -t upload
pio run -e "$ENV" --upload-port "$PORT" -t uploadfs
```

`erase_flash` removes the firmware, configuration, messages, and NVS. To erase only SPIFFS, use the partition offset and size from `partitions.csv` instead:

```bash
python -m esptool --chip esp32s3 --port "$PORT" erase_region 0x210000 0xF0000
pio run -e "$ENV" --upload-port "$PORT" -t uploadfs
```

`uploadfs` replaces the files in `waffle_platformio/data`, including `config.json`, `ringtones.json`, and stored messages. Edit that directory first or rewrite your custom configuration through Web UI afterward.

### WebSerial Configuration Tool

From an up-to-date checkout, run `python3 tools/serve_webui.py` and open [the WebUI](http://127.0.0.1:8000/webserial_config.html) in Chrome or Edge. Do not open an older saved HTML file directly. Close VSCode/PlatformIO Monitor, esptool, and other browser tabs using the pager before clicking **Connect Device**; only one program can own the serial port.

Select the ESP32 serial port and use the UI to read/write configuration. The current WebUI sends `PING` first and retries for up to 15 seconds; it does not auto-load settings until it receives `PONG`. A log that begins with `VERSION` instead of `PING` is from an older cached WebUI. Serial write failures and timeouts are shown in the console; if one occurs, disconnect and reconnect before retrying.

The **Debug → Console** option **Hide automatic screen-capture messages** filters automatic connect/push capture commands and their firmware command echoes in the browser. Automatic captures still refresh the screen canvas. Manual **Capture Screen** commands and errors remain visible. The preference is saved in the browser and does not change firmware logging or pager configuration.

Supported commands (also usable from any serial terminal at 115200 baud):

| Command | Description |
|---------|-------------|
| `PING` | Returns `PONG` |
| `SPLASH` | Shows the splash screen until a pager button is pressed |
| `CONFIG_GET` | Returns current config as JSON |
| `CONFIG_SET {json}` | Writes config to SPIFFS |
| `RINGTONES_BEGIN` | Starts a staged custom-ringtone upload without changing the active library |
| `RINGTONE_SET <6-15> {json}` | Stages one named melody in the upload buffer |
| `RINGTONES_END` | Commits the dedicated ringtone store and activates the uploaded library |
| `MSG_GET` | Dumps stored messages |
| `MSG_CLEAR` | Clears message storage |
| `MSG_RESTORE_BEGIN` | Starts a transactional message restore |
| `MSG_RESTORE <canonical-v3-row>` | Validates and appends one row to the restore transaction |
| `MSG_RESTORE_END` | Commits the restored messages and returns the restored count |
| `STATUS` | Returns uptime, RSSI, heap info |
| `VERSION` | Returns the firmware `CODE_REV` version |
| `NTFY_STATUS` | Returns ntfy connection and polling state |
| `SCREEN_CAPTURE` | Sends framebuffer as hex (`SCREEN_BEGIN`…`SCREEN_END`) |
| `BTN_UP` / `BTN_OK` / `BTN_DOWN` | Simulate button presses |
| `REBOOT` | Restarts the device |

Stored messages use canonical version-3 CSV rows: `3,read,address,rssi,unix_timestamp,message`. A timestamp of `0` means the reception time is unknown. Backslashes, carriage returns, and line feeds are escaped as `\\`, `\r`, and `\n`, so multiline text occupies exactly one physical row. Existing version-2 rows are read and normalized to version 3 on export. `MSG_GET` skips malformed or obsolete rows.

#### Back up and restore a pager

In **Settings → Actions**:

- **Save Config to File** requests a fresh `CONFIG_GET` and downloads only the configuration. It includes the pager name, callsign, radio settings, RICs, notification/logger switches, custom ringtone names and notes, WiFi networks, DAPNET credentials, and ntfy credentials.
- **Save Full Backup** requests fresh configuration and all stored messages, then downloads one versioned JSON file named `backup-<pager_name>-<callsign>-<ISO8601-time>.json`. For example, `backup-Waffle-ON4PFD-20261228T192012123Z.json` uses the filesystem-safe basic ISO8601 form in the filename; `created_at` in the JSON retains the extended ISO8601 form.
- **Restore Backup from File** accepts either config-only backups or full backups. It validates the entire file and asks for confirmation before writing anything. Configuration uses the same validated upload sequence as **Write to Device**. Full restores then send messages individually with `MSG_RESTORE_BEGIN`, `MSG_RESTORE <row>`, and `MSG_RESTORE_END`, waiting for each acknowledgement.

A full backup has this shape:

```json
{
  "format": "waffle-full-backup",
  "version": 1,
  "pager_name": "Waffle",
  "callsign": "ON4PFD",
  "created_at": "2026-12-28T19:20:12.123Z",
  "firmware_version": "alpha-20261228-185513",
  "config": { "PAGER_NAME": "Waffle", "CALLSIGN": "ON4PFD" },
  "messages": [
    {
      "read": false,
      "address": 1004,
      "rssi": -73,
      "timestamp": 1767225600,
      "text": "meet at 18:00"
    }
  ]
}
```

The complete `config` object is included; the example above abbreviates it. RIC entries contain their selected `rt` value, while the top-level `CUSTOM_RINGTONES` array contains all ten custom names and melodies from the dedicated store. Message text, including multiline breaks, RIC, RSSI, Unix timestamp, and read/unread state are preserved. Canonical version-3 rows and current object-format `ADDRESSES` entries are accepted; existing version-2 message rows are imported and normalized during restore. A backup can contain at most 64 messages, and each message can contain at most 255 UTF-8 bytes.

Message restore writes a temporary file and commits it with a recoverable backup rotation. A malformed row, serial error, or interrupted transfer does not intentionally replace the existing messages. Startup recovers the old or newly committed file if power is lost during the commit. Configuration is written first, so if a later message command fails, the configuration may already have changed; reconnect and inspect the pager before retrying. Full message restore requires firmware with the `MSG_RESTORE` commands. Older firmware can still restore config-only backups.

**All backups contain WiFi, DAPNET, and ntfy credentials. Full backups also contain private message text. Store every backup securely and do not publish it.**

### Firmware updates

The workflows use a `main` / `dev` / feature-branch layout:

| Channel | Source and trigger | Tag format | Build environment |
|---------|--------------------|------------|-------------------|
| Stable release | `main`, manually or through a `v*` tag | `v0.0.1` (and later semantic versions) | `lolin-s3-mini-sx1278-release` |
| Nightly / RC | `dev`, scheduled at 03:00 UTC or manually | `nightly-YYYYMMDD-HHMMSS` | `lolin-s3-mini-sx1278-debug` |
| Feature alpha | Any branch other than `main` and `dev` | `alpha-<branch>-YYYYMMDD-HHMMSS` | `lolin-s3-mini-sx1278-debug` |

The timestamps are UTC basic ISO8601 values. Branch names are sanitized for use in tags. The shared workflow is `.github/workflows/build-release.yml`; the triggers are `release.yml`, `nightly-alpha.yml`, and `alpha.yml`. The nightly job checks out `dev`, fetches prior nightly/RC tags, and skips the build when the current commit or source tree is unchanged. Creating the `dev` branch, rewriting/squashing existing history, and publishing a stable tag are separate repository operations, not side effects of a feature build.

Each successful build creates a prerelease (or a stable release for the release channel) containing:

- `firmware.bin` for normal app-only updates
- `bootloader.bin`, `partitions.bin`, `ota_data_initial.bin`, and `spiffs.bin` for factory recovery
- `manifest.json` with the version, channel, commit, image offsets, sizes, flash settings, and SHA-256 hashes
- The exact sdkconfig and `partitions.csv` used for the build

The selected Lolin S3 Mini environments use 4MB flash, DIO mode, and 80MHz flash frequency. The release helper rejects incompatible partition layouts, flash settings, overlaps, and oversized images before publishing. Every channel's packaging requires blank RIC slots, messages, credentials, and custom ringtones, and rejects unknown or legacy fields; `N0CALL` and time RIC `208` are intentional factory defaults. The WebUI Update tab has an **Alpha / Release / Nightly-RC** selector and shows only the five newest nightly/RC entries; alpha and stable channels retain their older compatible builds for rollback.

Serve the tool from a secure local context:

```bash
python3 tools/serve_webui.py
```

Open [the WebUI](http://127.0.0.1:8000/webserial_config.html) in Chrome or Edge. The server binds only to `127.0.0.1`, disables caching of the HTML, and proxies the allowlisted Waffle release assets same-origin, so manifests and firmware images download automatically without browser CORS errors. Internet access is required for the GitHub release list, release assets, and the pinned `esptool-js` module. **VSCode, PlatformIO, and manual firmware downloads are not required.**

#### Normal update or rollback

1. Click **Connect Device**, open **Update**, and click **Check Device Version**. Older firmware reports `Unknown (no VERSION response)`; this does not prevent updating.
2. Choose **Alpha**, **Release**, or **Nightly / RC**, click **Refresh Releases**, and select the latest build or an older compatible build to roll back.
3. Click **Install Selected Release** and confirm. Keep the device connected and do not reset or unplug it during the write.
4. After the reset, click **Connect Device** and **Check Device Version** again.

Normal updates write only `firmware.bin` at `0x10000` with `eraseAll: false`. The bootloader, NVS, otadata, and SPIFFS configuration/messages are preserved. On the Lolin S3 Mini's native USB-Serial/JTAG port, the updater clears the forced-download flag and triggers the ESP32-S3 RTC watchdog after flashing instead of relying on the generic UART reset.

The provided server downloads manifests and firmware automatically. **Emergency local file fallback** is available only when the page is served by a different web server. The WebUI validates the manifest against the selected release and verifies the firmware SHA-256 before opening the serial port.

#### Factory recovery or a virgin ESP32

Factory recovery erases the **entire 4MB flash**, then writes the bootloader, partition table, initial otadata, application, and default SPIFFS image. It permanently removes all configuration, messages, custom ringtones, and NVS data. The default SPIFFS image is built from `waffle_platformio/data` and contains the current config schema, empty RIC and WiFi slots, ten blank custom ringtones, disabled wireless features, and no stored messages.

1. Click **Firmware Update / Recovery** in the Connection card. This works without a bootable device or an existing serial firmware connection.
2. Select a release with factory images and load its manifest automatically.
3. Click **Erase & Factory Flash** and type `FACTORY` to confirm. The server downloads `bootloader.bin`, `partitions.bin`, `ota_data_initial.bin`, `firmware.bin`, and `spiffs.bin` automatically; local file selection is only a fallback.
4. After the reset, connect and check the device version.

Every factory image is checked for its expected name, offset, size, release URL, and SHA-256 before the serial port is opened or the chip is erased. The updater also verifies the detected chip is ESP32-S3 with 4MB flash.

#### Erase the entire flash

Open **Firmware Update / Recovery**, click **Erase Entire Flash**, and type `ERASE`. No release files are needed. This wipes firmware, bootloader, NVS, otadata, and SPIFFS. The device remains blank and will not boot Waffle until factory recovery is performed.

### config.json

In the `waffle_platformio/data` folder, there's a `config.json` file that you can use to configure the device. Custom melodies are stored separately in `ringtones.json`; they are included in `CONFIG_GET` responses and backups as `CUSTOM_RINGTONES`, but are not duplicated in `config.json`.

```json
{
  "PAGER_NAME": "Waffle",
  "CALLSIGN": "N0CALL",
  "XTIME_ADDRESS": 208,
  "TIMEZONE_OFFSET_H": 0,
  "TIME_SOURCE": 0,
  "TIME_RIC_FALLBACK": false,
  "MSG_NEWEST_FIRST": true,
  "DEBUG_VERBOSE": 1,
  "BACKLIGHT_SLEEP_TIME": 10,
  "DISPLAY_SLEEP_TIME": 0,
  "FREQUENCY": 439.98750,
  "OFFSET": 0.00350,
  "LOGGERS": {
    "SYSTEM": true,
    "MAIN": true,
    "UI": true,
    "LED": true,
    "RADIO": true,
    "WIFI": true,
    "SPIFFS": true
  },
  "ADDRESSES": [
    {"a": 100, "en": 1, "no": 1, "vi": 0, "bu": 1, "fl": 1, "pr": 5, "rt": 6, "vb": 4, "c": "Emergency"},
    {"a": -1, "en": 0, "no": 0, "vi": 0, "bu": 0, "fl": 0, "pr": 0, "rt": 0, "vb": 0, "c": ""}
  ],
  "WIFI_ENABLED": false,
  "WIFI_CHECK_INTERVAL_MIN": 5,
  "DAPNET_USER": "",
  "DAPNET_PASS": "",
  "NTFY_ENABLED": false,
  "POCSAG_BRIDGE_ENABLED": false,
  "NTFY_URL": "https://ntfy.sh",
  "NTFY_USER": "",
  "NTFY_PASS": "",
  "NTFY_TOPIC": "",
  "NTFY_POLL_INTERVAL_SEC": 30,
  "WIFI_NETWORKS": [
    {"ssid": "", "pass": ""}
  ]
}
```

- `PAGER_NAME` : Optional pager name, up to 31 UTF-8 bytes, used in full-backup metadata and filenames. Defaults to `Waffle` when absent.
- `CALLSIGN` : Your callsign, will be displayed on the screen.
- `XTIME_ADDRESS` : The address of the XTIME POCSAG messages used when `TIME_SOURCE` is RIC. DAPNET uses RIC 200/216 for UTC and RIC 208/224 for local German time; the default is 208.
- `TIMEZONE_OFFSET_H` : Fixed UTC offset in hours (-12 to +14), rounded to the nearest minute and accepting fractional values, for local display and for converting local RIC timestamps to the internal UTC clock. Daylight saving time is not automatic.
- `TIME_SOURCE` : Automatic clock source: `0` selects the time RIC (default, including when absent from older configs), and `1` selects WiFi NTP. The unselected automatic source is ignored unless fallback is enabled. `SET_TIME <epoch> [offset-hours]` remains available as a one-shot manual update.
- `TIME_RIC_FALLBACK` : Optional boolean, default `false`. In WiFi/NTP mode, `true` allows direct time-RIC updates while WiFi is disconnected or NTP has not succeeded. A successful NTP sync suppresses fallback until the next outage. Fresh push-delivered updates are transport-adjusted; stale/backward time updates remain blocked.
- `MSG_NEWEST_FIRST` : Stored-message order. `true` shows newest messages first (default); `false` shows oldest first. Also editable in the device Settings menu and web UI.
- `DEBUG_VERBOSE` : Received-RIC debug logging: `0` disables per-RIC/message logs, `1` logs every decoded RIC and completed-message length without message text (default), and `2` includes detailed address and full-message logs. Also editable in the device Settings menu and web UI; changes apply immediately.
- `BACKLIGHT_SLEEP_TIME` : Backlight ON time after user or subscribed-RIC activity, from 10 to 120 seconds. Defaults to 10 when absent.
- `DISPLAY_SLEEP_TIME` : LCD power-saving delay from 10 to 300 seconds, or `0` for never. Defaults to `0` when absent, preserving the previous always-on panel behavior. The backlight timeout remains independent.
- `LOGGERS` : Independent enable switches for the ESP-IDF system logger (`SYSTEM`) and firmware tags `MAIN`, `UI`, `LED`, `RADIO`, `WIFI`, and `SPIFFS`. All default to `true` when absent. Editable under the Web UI Console tab's Logging section and applied and saved with **Write to Device**; this is independent of `DEBUG_VERBOSE`.
- `FREQUENCY` : Radio base frequency in MHz. `OFFSET` is the device-specific correction in MHz; the receiver and SX1278 transmitter use their sum. Reboot after changing either value. Both are editable in the web UI under Device Settings.
- `POCSAG_BRIDGE_ENABLED` : Optional boolean, default `false` for older configs. Enables all-RIC ntfy-to-UHF forwarding and disables RF reception while active. It is independent of the local `ADDRESSES` enable flags, which still control storage and alerts. Editable in the POCSAG Transmit tab and included in backups.
- `ADDRESSES` : Up to **32** RIC entries using the current object format:
  - `a` : POCSAG RIC address (`-1` disables the slot)
  - `en` : `1` stores matching messages; `0` ignores them
  - `no` : `1` enables the master notification switch
  - `vi`, `bu`, `fl` : `1` enables vibration, buzzer, and screen-flash notifications respectively
  - `pr` : Notification priority from 0 to 5; higher values preempt a displayed popup, default 0
  - `rt` : Ringtone ID from 0 to 15; 0–4 are fixed-frequency PWM presets, 5 is the triple sweep, and 6–15 select shared custom melodies, default 0
  - `vb` : Vibration pattern ID from 0 to 4, default 0
  - `c` : Optional description string (max 31 chars), shown in the web UI message feed and Notifications slot label

### ringtones.json

The dedicated `/spiffs/ringtones.json` store contains a `CUSTOM_RINGTONES` array with exactly ten entries, corresponding to ringtone IDs 6–15. Every entry has a `name` string of at most 31 UTF-8 bytes and a `notes` array. Each note is `{"n": MIDI note or -1 for rest, "d": duration ms}`; a melody can contain at most 64 entries and 5000 ms total. Missing files or entries default to blank, silent slots.

`CONFIG_GET` and config-only/full backups include the same top-level `CUSTOM_RINGTONES` array for portability. The WebUI writes the library with `RINGTONES_BEGIN`, one `RINGTONE_SET <6-15> {json}` command per slot, and `RINGTONES_END`. The firmware stages the upload, writes a temporary file with backup rotation, and activates the new library only after the dedicated store is saved.

### ntfy notifications

Waffle can poll an ntfy topic through the internet instead of receiving LAN-only webhooks. This replaces the earlier webhook receiver; the old `PUSH_*` settings are no longer used. The bridge publishes to ntfy, and Waffle reads new publications through its configured WiFi networks. No inbound port or public IP address is required on Waffle.

1. In the Web UI, open **Settings → WiFi / DAPNET / ntfy**.
2. Enable WiFi and configure every network SSID/password that Waffle may use. Waffle can only join configured networks; it does not join arbitrary unknown networks.
3. Enable **ntfy polling** and enter the same server URL, topic, username, and password used by the bridge's ntfy target.
4. Set the polling interval and click **Write to Device**.
5. Use **Check ntfy Status** to inspect the connection and latest polling error.

Example Waffle configuration (replace all placeholder values):

```json
{
  "NTFY_ENABLED": true,
  "NTFY_URL": "https://ntfy.example.com",
  "NTFY_USER": "your-username",
  "NTFY_PASS": "your-password",
  "NTFY_TOPIC": "your-long-random-topic",
  "NTFY_POLL_INTERVAL_SEC": 30
}
```

The bridge must include the RIC in a form Waffle can read. Waffle accepts structured `extra.ric` metadata when present; otherwise it looks for `RIC <address>` in the ntfy title, footer, or message body. The documented DAPNET title format, `DAPNET → RIC 1004 (func 3)`, is supported. For local storage and alerts, Waffle applies its own enabled-RIC filter after reading the publication. The optional POCSAG bridge does **not** apply that filter: every valid notification RIC is retransmitted so other pagers can benefit. When a plain ntfy body contains the documented bridge footer (`RIC … · function … · … UTC`) on a following line, Waffle uses that metadata for routing but excludes it from the displayed and stored pager text. Only the bridge's separator newline is removed; original line breaks and blank lines are preserved.

Polling uses ntfy's `poll=1` API with Basic Auth when credentials are configured. The last message ID and an initial timestamp baseline are persisted in `/spiffs/ntfy_last.txt`, preventing cached messages from being displayed again after a restart. Changing the server, topic, or username resets the cursor. On the first run, Waffle starts at the current time after a valid clock is available from the selected RIC/WiFi source or a manual WebUI update, rather than displaying the topic's old cache. Messages missed while offline can be recovered if the ntfy server still has them cached.

The default polling interval is 30 seconds; allowed values are 5–3600 seconds. Delivery can therefore be delayed by the polling interval and network conditions. ntfy mode keeps WiFi connected using minimum modem sleep where supported, which uses more power than periodic handover. Disable ntfy to restore periodic DAPNET API connect/fetch/disconnect behavior.

HTTPS is required whenever a username or password is set, and the ESP-IDF CA certificate bundle verifies the server certificate. Anonymous plain HTTP is supported for trusted local servers but is not recommended. Credentials are stored in `config.json`, like the existing DAPNET and WiFi credentials; protect configuration exports and SPIFFS images. Use a long, random, private topic as an additional precaution. Status responses do not include the server URL, topic, username, password, or message cursor.

Configuration keys:

- `NTFY_ENABLED` : Enables ntfy polling and persistent WiFi connection. Defaults to `false`.
- `NTFY_URL` : ntfy server base URL, such as `https://ntfy.sh` or a self-hosted server. Defaults to `https://ntfy.sh`.
- `NTFY_USER` : Optional Basic Auth username. Defaults to empty.
- `NTFY_PASS` : Optional Basic Auth password. Defaults to empty.
- `NTFY_TOPIC` : Topic to poll. Required when ntfy is enabled.
- `NTFY_POLL_INTERVAL_SEC` : Delay between polls, from 5 to 3600 seconds. Defaults to 30.

### TTGO LoRa32

Clone the repo and install the submodules :

```bash
git clone https://github.com/Jankyneering/Waffle_sw.git
cd Waffle_sw
git submodule update --init --recursive
```

Open the `waffle_platformio` folder in PlatformIO compile and upload the project.
You'll also need to upload the SPIFFS image to the board, you can do this by running the following command :

```bash
pio run -t uploadfs
```

## Architecture

```
┌─────────────────────────────────────────────────────┐
│                      app_main                       │
│  ├── vLedTask      (2KB stack, prio 1)             │
│  ├── vUITask       (8KB stack, prio 2)             │
│  │     ├── Button debounce (volatile flags from ISR)│
│  │     ├── Display sleep / backlight               │
│  │     └── Message display                          │
│  ├── vRadioTask    (8KB stack, prio 3)             │
│  │     ├── SX1278/SX1262 receiver                  │
│  │     ├── POCSAG BCH decode + message assembly    │
│  │     ├── Serialized SX1278 TX / bridge arbitration│
│  │     └── SPIFFS message storage                  │
│  └── vSerialTask   (4KB stack, prio 1)             │
│        └── WebSerial command interface             │
└─────────────────────────────────────────────────────┘
```

### Radio pipeline

```
SX1278 (FSK) or SX1262 (GFSK) ──DIO IRQ──> radioHandler
                                                │
                                                ├── Sync word detect (0x7CD215D8)
                                                ├── FIFO read (64 bytes = 16 codewords)
                                                ├── BCH(32,21) decode + 1-bit correction
                                                ├── Address/message codeword parsing
                                                ├── 7-bit ASCII unpacking
                                                └── FreeRTOS queue ──> vRadioTask ──> UI
```

Manual and ntfy bridge TX requests share a radio-operation mutex with RX polling. The self-contained encoder builds address/message codewords, BCH and parity, then serializes the preamble and sync-prefixed batches. The SX1278 driver writes each carrier frequency and requests TX mode for every bit, then restores the receive frequency and packet mode afterward. Bridge mode keeps the receiver stopped; manual TX restores it when bridging is disabled.

#### SX1278 driver (`radioHandler_sx1278.cpp`)
- Direct register access: `writeReg(addr, value)` — 1 SPI transaction per register
- FSK packet-mode RX with fixed 64-byte payloads and direct-frequency TX
- DIO0 → PayloadReady interrupt for RX
- RSSI via `RegRssiValue` (0x11)
- POCSAG encoder, software preamble/sync generation, 10 dBm PA_BOOST TX, and SPI error handling

#### SX1262 driver (`radioHandler_sx1262.cpp`)
- Command-based SPI: `writeCommand(opcode, params)` with BUSY pin flow control
- GFSK mode, fixed 64-byte payload
- DIO1 → RxDone/SyncWordValid interrupt
- RSSI via `CMD_GET_RSSI_INST` (0x15)

## Serial Command Reference

The device listens on UART0 at 115200 baud. Commands are newline-terminated ASCII strings. A command may contain at most 4095 UTF-8 bytes; oversized commands are discarded through the next newline and return `ERR:Command too long` rather than being parsed after truncation. The WebUI validates field and command sizes before upload and suspends screen captures while writing configuration so their responses cannot be confused with configuration acknowledgements.

```
PING                      -> PONG
CONFIG_GET                -> CONFIG:{"CALLSIGN":"...","XTIME_ADDRESS":208,...}
CONFIG_SET {"CALLSIGN":..} -> OK:Config saved
SET_TIME <unix-epoch> [offset-hours]
                           -> OK:SET_TIME or ERR:<reason>; optional offset is saved
MSG_GET                   -> MSGS_BEGIN\n<csv lines>\nMSGS_END
MSG_CLEAR                 -> OK:Messages cleared
MSG_RESTORE_BEGIN         -> OK:MSG_RESTORE_BEGIN
MSG_RESTORE <canonical-v3-row>
                          -> OK:MSG_RESTORE or ERR:<reason>
MSG_RESTORE_END           -> OK:MSG_RESTORE_END <count>
STATUS                    -> STATUS:uptime=123,rssi=-95,xtime=1,free_heap=180000
VERSION                   -> VERSION:alpha-20260101-030000
NTFY_STATUS               -> NTFY_STATUS:enabled=1,connected=1,state=NTFY,last_poll=1760000000,last_error=0,messages=4
POCSAG_TX <ric> <text>     -> OK:POCSAG_TX after TX, or ERR:<reason>; 1..80 printable ASCII characters
POCSAG_CW <seconds>        -> OK:POCSAG_CW after an unmodulated carrier at the configured frequency; 1..10 seconds, authorized bench testing only
POCSAG_STATUS             -> POCSAG_STATUS:bridge=0,ready=1,tx=0,rx=1
REBOOT                    -> OK:Rebooting
```

## Contributing

Thank you for your interest ! Please fork the repository and submit a pull request with a branch named after the feature you are working on. Use `main` for stable releases, `dev` for nightly integration, and focused feature branches for alpha builds. History squashing, force-pushes, and stable tag publication require explicit maintainer approval.
Please make sure to follow the coding style and conventions of the project, a clang format setting for VSCode is provided below :

VSCode `C_Cpp.clang_format_fallbackStyle`
Settings : `{ BasedOnStyle: LLVM, UseTab: Never, IndentWidth: 4, TabWidth: 4, AllowShortIfStatementsOnASingleLine: true, IndentCaseLabels: false, ColumnLimit: 0, AccessModifierOffset: -4, NamespaceIndentation: All, FixNamespaceComments: false, AlignConsecutiveAssignments: AcrossEmptyLines}`

## License & Acknowledgements

Made with ❤️, lots of ☕️, and lack of 🛌

[![License: AGPL v3](https://www.gnu.org/graphics/agplv3-155x51.png)](https://www.gnu.org/licenses/agpl-3.0.en.html)
[GNU AGPLv3](https://www.gnu.org/licenses/agpl-3.0.en.html)

Radio protocol reference: POCSAG (Post Office Code Standardisation Advisory Group), BCH(32,21) codeword format per ETSI EN 300 310.
