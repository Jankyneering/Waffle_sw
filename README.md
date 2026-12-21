# Waffle_sw

Software for Waffle, a compact Pager and general RF multitool.

Open-source POCSAG receiver built on ESP32 + SX1278/SX1262 + LCD + 3 buttons.

## Table of Contents

- [What's New](#whats-new)
- [Hardware](#hardware)
- [Compiling & Installing](#compiling--installing)
  - [macOS PlatformIO](#macos-platformio)
  - [Erase and reflash](#erase-and-reflash)
  - [WebSerial Configuration Tool](#webserial-configuration-tool)
  - [config.json](#configjson)
  - [DAPNET bridge push receiver](#dapnet-bridge-push-receiver)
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

`tools/webserial_config.html` — open in Chrome/Edge, connect to the device over USB serial.

**Features:**
- **📺 Live screen mirror** — see the device's LCD in real-time on an HTML canvas. Auto-refresh every 2s.
- **🕹️ Virtual buttons** — click ▲ ● ▼ in the browser to navigate the device UI remotely.
- **📨 Live message feed** — auto-polls for new POCSAG messages every 5s.
- **⚙️ Configuration** — edit callsign, RICs, and alert priorities without reflashing.

### DISPLAY_ALWAYS_ON build flag

Add `-D DISPLAY_ALWAYS_ON` to any environment's `build_flags` to keep the LCD panel always on (Flipper Zero style). The backlight still times out via `BACKLIGHT_SLEEP_TIME`. Enabled by default on all S3 Mini (ST7567 LCD) environments.

## Hardware

| Component | Description |
|-----------|-------------|
| MCU | ESP32 (TTGO LoRa32 V1 or Lolin S3 Mini) |
| Radio | SX1278 **or** SX1262 (selected via build flag) |
| Display | SSD1306 (I2C) or ST7567 (SPI), 128x64 |
| Input | 3 buttons (UP, OK, DOWN) with interrupt + debounce |
| Storage | SPIFFS for config.json and messages.csv |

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
| BUZZER | 4 | ✓ | ✓ | Piezo buzzer (not yet implemented) |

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

| Environment | Chip | Board | Display |
|-------------|------|-------|---------|
| `ttgo-lora32-v1-sx1278-debug` | SX1278 | TTGO LoRa32 V1 | SSD1306 |
| `ttgo-lora32-v1-sx1278-release` | SX1278 | TTGO LoRa32 V1 | SSD1306 |
| `ttgo-lora32-v1-sx1262-debug` | SX1262 | TTGO LoRa32 V1 | SSD1306 |
| `ttgo-lora32-v1-sx1262-release` | SX1262 | TTGO LoRa32 V1 | SSD1306 |
| `lolin-s3-mini-sx1278-debug` | SX1278 | Lolin S3 Mini | ST7567 |
| `lolin-s3-mini-sx1262-debug` | SX1262 | Lolin S3 Mini | ST7567 |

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

`uploadfs` replaces the files in `waffle_platformio/data`, including `config.json` and stored messages. Edit that directory first or rewrite your custom configuration through Web UI afterward.

### WebSerial Configuration Tool

Open `tools/webserial_config.html` in Chrome or Edge. Click "Connect Device", select the ESP32 serial port, and use the UI to read/write configuration. No installation needed.

Supported commands (also usable from any serial terminal at 115200 baud):

| Command | Description |
|---------|-------------|
| `PING` | Returns `PONG` |
| `CONFIG_GET` | Returns current config as JSON |
| `CONFIG_SET {json}` | Writes config to SPIFFS |
| `MSG_GET` | Dumps stored messages |
| `MSG_CLEAR` | Clears message storage |
| `STATUS` | Returns uptime, RSSI, heap info |
| `PUSH_STATUS` | Returns bridge receiver state and IP address |
| `SCREEN_CAPTURE` | Sends framebuffer as hex (`SCREEN_BEGIN`…`SCREEN_END`) |
| `BTN_UP` / `BTN_OK` / `BTN_DOWN` | Simulate button presses |
| `REBOOT` | Restarts the device |

Stored messages use versioned CSV rows: `2,read,address,rssi,unix_timestamp,message`. A timestamp of `0` means the reception time is unknown. The previous `read,address,rssi,message` and legacy `address,message,rssi` rows remain supported.

### config.json

In the `waffle_platformio/data` folder, there's a `config.json` file that you can use to configure the device.

```json
{
  "CALLSIGN": "ON4PFD",
  "XTIME_ADDRESS": 208,
  "TIMEZONE_OFFSET_H": 0,
  "MSG_NEWEST_FIRST": true,
  "DEBUG_VERBOSE": 1,
  "LOGGERS": {
    "SYSTEM": true,
    "MAIN": true,
    "UI": true,
    "LED": true,
    "RADIO": true,
    "WIFI": true,
    "SPIFFS": true
  },
  "FREQUENCY": 439.98750,
  "OFFSET": 0.00350,
  "ADDRESSES" : [
    [100, 1, "Emergency"],
    [420, 2, "Weather alert"],
    [-1, -1, ""]
  ]
}
```

- `CALLSIGN` : Your callsign, will be displayed on the screen.
- `XTIME_ADDRESS` : The address of the XTIME POCSAG messages. DAPNET uses RIC 200/216 for UTC and RIC 208/224 for local German time; the default is 208.
- `TIMEZONE_OFFSET_H` : Fixed UTC offset in hours (-12 to +14) for local time display and WiFi NTP synchronization. Daylight saving time is not automatic.
- `MSG_NEWEST_FIRST` : Stored-message order. `true` shows newest messages first (default); `false` shows oldest first. Also editable in the device Settings menu and web UI.
- `DEBUG_VERBOSE` : Received-RIC debug logging: `0` disables per-RIC/message logs, `1` logs every decoded RIC and completed-message length without message text (default), and `2` includes detailed address and full-message logs. Also editable in the device Settings menu and web UI; changes apply immediately.
- `LOGGERS` : Independent enable switches for the ESP-IDF system logger (`SYSTEM`) and firmware tags `MAIN`, `UI`, `LED`, `RADIO`, `WIFI`, and `SPIFFS`. All default to `true` for compatibility with older configs. Editable under the Web UI Debug tab and applied and saved immediately when toggled; this is independent of `DEBUG_VERBOSE`.
- `FREQUENCY` : Radio base frequency in MHz. `OFFSET` is the device-specific correction in MHz; the receiver uses their sum. Reboot after changing either value. Both are editable in the web UI under Device Settings.
- `ADDRESSES` : Up to **32** RIC entries. Each entry is `[address, priority, "comment"]`:
  - `address` : The POCSAG RIC address (-1 to ignore)
  - `priority` : Alert priority (-1: ignore, 0: store, 1: vibrate+screen, 2: buzzer+vibrate+screen)
  - `comment` : Optional description string (max 31 chars), shown in the web UI message feed

### DAPNET bridge push receiver

Waffle can receive instant pushes from an external DAPNET bridge instead of waiting for the periodic DAPNET API fetch. The bridge handles subscriber allowlists, function filters, deduplication, and retries. Waffle applies its own enabled-RIC filter and uses the same storage, display, and alert path as radio messages.

1. In the Web UI, open **Settings → WiFi / DAPNET**.
2. Enable WiFi and configure at least one known network.
3. Enable **bridge pushes** and optionally set an `X-Api-Key` token.
4. Click **Write to Device**, then **Check Push Status** to get the device IP address.
5. Configure a bridge subscriber with webhook URL `http://<device-ip>/page`.

Example `subscribers.json` (replace the address, RICs, and token):

```json
[
  {
    "name": "waffle",
    "rics": [1004, 4520],
    "push": {
      "target": "webhook",
      "webhook_url": "http://192.168.1.50/page",
      "webhook_header_name": "X-Api-Key",
      "webhook_header_value": "replace-with-your-token"
    }
  }
]
```

If `PUSH_TOKEN` is empty, omit `webhook_header_name` and `webhook_header_value`. The accepted JSON fields are `message` and `extra.ric`; `extra.received_at` is optional. Messages up to 255 characters and requests up to 2047 bytes are accepted. Valid pushes for RICs that are not enabled on Waffle are acknowledged but ignored.

Push mode keeps WiFi connected using minimum modem sleep where supported, which uses more power than periodic handover. DAPNET API credentials are optional in this mode; when present, API fetching continues at the configured interval. Disable bridge pushes to restore periodic connect/fetch/disconnect behavior.

The endpoint uses plain HTTP. Use it only on a trusted LAN or through an appropriately secured tunnel; do not expose it directly to the internet. The optional token is sent as `X-Api-Key` and is not included in status responses.

Configuration keys:

- `PUSH_ENABLED` : Enables the bridge webhook receiver and persistent WiFi listening. Defaults to `false`.
- `PUSH_TOKEN` : Optional shared token required in the `X-Api-Key` request header. Defaults to empty.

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
│  │     ├── SX1262 GFSK receiver                    │
│  │     ├── POCSAG BCH decode + message assembly    │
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

#### SX1278 driver (`radioHandler_sx1278.cpp`)
- Direct register access: `writeReg(addr, value)` — 1 SPI transaction per register
- FSK packet mode, fixed 64-byte payload
- DIO0 → PayloadReady interrupt
- RSSI via `RegRssiValue` (0x12)

#### SX1262 driver (`radioHandler_sx1262.cpp`)
- Command-based SPI: `writeCommand(opcode, params)` with BUSY pin flow control
- GFSK mode, fixed 64-byte payload
- DIO1 → RxDone/SyncWordValid interrupt
- RSSI via `CMD_GET_RSSI_INST` (0x15)

## Serial Command Reference

The device listens on UART0 at 115200 baud. Commands are newline-terminated ASCII strings.

```
PING                      -> PONG
CONFIG_GET                -> CONFIG:{"CALLSIGN":"...","XTIME_ADDRESS":208,...}
CONFIG_SET {"CALLSIGN":..} -> OK:Config saved
MSG_GET                   -> MSGS_BEGIN\n<csv lines>\nMSGS_END
MSG_CLEAR                 -> OK:Messages cleared
STATUS                    -> STATUS:uptime=123,rssi=-95,xtime=1,free_heap=180000
PUSH_STATUS               -> PUSH_STATUS:enabled=1,listening=1,ip=192.168.1.50,path=/page
REBOOT                    -> OK:Rebooting
```

## Contributing

Thank you for your interest ! Please fork the repository and submit a pull request with a branch named after the feature you are working on.
Please make sure to follow the coding style and conventions of the project, a clang format setting for VSCode is provided below :

VSCode `C_Cpp.clang_format_fallbackStyle`
Settings : `{ BasedOnStyle: LLVM, UseTab: Never, IndentWidth: 4, TabWidth: 4, AllowShortIfStatementsOnASingleLine: true, IndentCaseLabels: false, ColumnLimit: 0, AccessModifierOffset: -4, NamespaceIndentation: All, FixNamespaceComments: false, AlignConsecutiveAssignments: AcrossEmptyLines}`

## License & Acknowledgements

Made with ❤️, lots of ☕️, and lack of 🛌

[![License: GPL v3](https://www.gnu.org/graphics/gplv3-127x51.png)](https://www.gnu.org/licenses/gpl-3.0.en.html)
[GNU GPLv3](https://www.gnu.org/licenses/gpl-3.0.en.html)

Radio protocol reference: POCSAG (Post Office Code Standardisation Advisory Group), BCH(32,21) codeword format per ETSI EN 300 310.
