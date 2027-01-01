# Firmware reference

This page records configuration formats, storage formats, the receive pipeline,
and the serial commands in the current source.

## Data files

### Host files and device paths

The host directory `waffle_platformio/data/` is not a directory on the ESP32.
`buildfs` packages its files into a SPIFFS image. At runtime, the firmware
mounts the SPIFFS partition at `/spiffs`.

| Host factory input | Device path | Contents |
|--------------------|-------------|----------|
| `waffle_platformio/data/config.json` | `/spiffs/config.json` | Pager, radio, RIC, display, logger, WiFi, DAPNET, and ntfy settings |
| `waffle_platformio/data/ringtones.json` | `/spiffs/ringtones.json` | Ten shared custom melodies |
| `waffle_platformio/data/messages.csv` | `/spiffs/messages.csv` | Stored messages; empty in factory data |
| `waffle_platformio/partitions.csv` | Not a SPIFFS file | Flash partition layout used by the build and flashing tools |

The firmware creates `/spiffs/dapnet_last.txt` and `/spiffs/ntfy_last.txt` at
runtime. They have no checked-in factory input.

The checked-in files are factory inputs. Do not add private credentials,
personal RICs, or private messages to them. Use the WebUI to configure a pager
and to create private backups.

### Flash partition layout

`waffle_platformio/partitions.csv` currently defines these partitions:

| Partition | Type | Offset | Size | End, exclusive |
|-----------|------|--------|------|----------------|
| `nvs` | data, NVS | `0x9000` | `0x5000` | `0xe000` |
| `otadata` | data, OTA | `0xe000` | `0x2000` | `0x10000` |
| `app0` | application, `ota_0` | `0x10000` | `0x200000` | `0x210000` |
| `spiffs` | data, SPIFFS | `0x210000` | `0xF0000` | `0x300000` |

The SPIFFS partition is 983040 bytes (960 KiB). These offsets identify whole
partitions, not individual files. SPIFFS manages object placement inside its
partition. Do not assign a fixed flash address to `config.json`, a message, or
another file.

`firmware.bin` is an application image for `app0` at `0x10000`. `spiffs.bin` is
an image of the SPIFFS partition at `0x210000`, built from `data/`. Neither
image is a file inside `/spiffs`.

The firmware uses these mount settings:

- `base_path = "/spiffs"` sets the device-side VFS path.
- `partition_label = NULL` selects the first SPIFFS partition. The current CSV
  contains one SPIFFS partition, at `0x210000`.
- `max_files = 10` limits simultaneously open files. It is not a limit of ten
  stored files.
- `format_if_mount_failed = true` can format the partition when mounting fails.
  A mount failure can therefore cause data loss.

### Persistent files on the ESP32

| Device path | Format and contents | Normal write behavior |
|-------------|---------------------|-----------------------|
| `/spiffs/config.json` | JSON object with the configuration keys listed below. This includes RICs, WiFi passwords, and DAPNET/ntfy credentials. | Direct truncate-and-write. No temporary or backup file is used. |
| `/spiffs/ringtones.json` | JSON object with the `CUSTOM_RINGTONES` array for IDs 6–15. | Writes a temporary file, rotates the old file to a backup, then renames the new file. |
| `/spiffs/messages.csv` | One stored message per physical row. Canonical rows use version 3; the parser also accepts version 2. | Every append, clear, read/unread, and delete edit streams a complete replacement through a temporary file. At 256 valid messages, an append replaces the oldest. |
| `/spiffs/messages.temp` | Temporary canonical message CSV used by appends, clears, and read/unread/delete edits. | After a complete rewrite, commit removes the old current name, copies into a newly created current, byte-verifies it, removes staging, and reads current back. Failure leaves evidence for explicit reset. |
| `/spiffs/messages.restore` | Temporary canonical CSV for an active staged restore. | Written one row at a time, then committed by `MSG_RESTORE_END` using the same remove-current/new-current copy and readback sequence. |
| `/spiffs/messages.backup` | Legacy message-rotation name. | Never automatically restored or removed during probing; its presence is ambiguous and triggers the explicit message-only reset policy. |
| `/spiffs/dapnet_last.txt` | One newline-terminated decimal Unix timestamp. It records the newest fetched DAPNET timestamp. | Direct truncate-and-write after the timestamp advances. |
| `/spiffs/ntfy_last.txt` | Three newline-terminated text lines: configuration hash, last message ID, and timestamp baseline. | Direct truncate-and-write when the polling state changes. |

`saveConfig()` does not write `CUSTOM_RINGTONES` into `config.json`. The custom
melodies have their own file. `CONFIG_GET` and WebUI configuration backups add
`CUSTOM_RINGTONES` to the returned configuration object from
`/spiffs/ringtones.json`.

The two state-file formats are:

```text
/spiffs/dapnet_last.txt:
<decimal-unix-timestamp>

/spiffs/ntfy_last.txt:
<8-lowercase-hex-digit-configuration-hash>
<last-ntfy-message-id>
<decimal-unix-timestamp-baseline>
```

The angle brackets show placeholders; they are not file contents. The ntfy
message-ID line can be empty. The hash covers `NTFY_URL`, `NTFY_TOPIC`, and
`NTFY_USER`. A hash mismatch clears the saved cursor and baseline, then writes
a new state file. Neither state file uses temporary-file rotation.

### Temporary and recovery files

| Device path | Purpose |
|-------------|---------|
| `/spiffs/ringtones.json.tmp` | Staged replacement for the custom-ringtone store |
| `/spiffs/ringtones.json.bak` | Previous custom-ringtone store during replacement |
| `/spiffs/messages.restore` | Staged canonical v3 rows during message restore |
| `/spiffs/messages.backup` | Legacy message-rotation name; treated as ambiguous rather than automatically restored |
| `/spiffs/messages.temp` | Staged canonical v3 rows during appends, clears, and read/unread/delete edits |

These files are normally absent after a successful operation. Custom-ringtone
temporary/backup handling is separate from the message-store policy below.

Message commits never rename a staged file over current. After validating both
names, commit removes the old current name and verifies it is absent before
creating the replacement. This prevents destination truncation of a possibly
aliased object. The staged bytes are copied and compared, staging is removed,
and current is read back; success requires a readable committed file. An alias
therefore fails the copy/readback instead of being acknowledged as committed.

The library recovery probe is read-only: it rejects staged-name ambiguity and
checks the complete current file for read errors. At boot, or before a pager
action, an ambiguous message state causes an explicit reset of
`messages.restore`, `messages.backup`, `messages.temp`, and `messages.csv`,
followed by creation of an empty current file. An ordinary action that discovers
ambiguity aborts; on-demand recovery retries before later radio/serial use.
This favors availability over salvaging message history after an interrupted
write. The reset does not remove or rewrite `config.json` or `ringtones.json`.
That preservation guarantee is specific to message recovery: the pre-existing
`format_if_mount_failed = true` mount policy can still format the whole
partition after a mount failure, as noted above.

An active staged restore is not treated as stale merely because it exists.
Ordinary actions, including `MSG_GET` and competing radio/UI/serial mutations,
are blocked without resetting its staged file. `MSG_RESTORE_END` uses a separate
non-destructive validator. `MSG_RESTORE_ABORT` explicitly resets message history;
60 seconds without restore activity also triggers that reset when the pager next
checks the store, allowing later messages to be received. Aborted and boot-time
stale restores use the same on-demand recovery path.

Recovery compacts a clean legacy oversized message store to the newest 256 valid
rows. A failed mount/recovery attempt returns `ERR:Storage not ready`, but it
does not permanently latch that state: later radio and serial users retry
SPIFFS registration and message-only recovery, marking storage ready only after
success. Every on-demand recovery attempt and every restore-begin attempt
reloads summaries and advances the generation before any following command,
because current may already have changed on either outcome.

An interrupted direct write to `config.json`, `dapnet_last.txt`, or
`ntfy_last.txt` has no equivalent backup recovery.

### Updates, reset, and erasure

- A normal application update does not replace the SPIFFS image. It preserves
  the device configuration, messages, ringtones, and state files.
- `uploadfs` writes the host `waffle_platformio/data/` image. It can replace the
  device configuration, ringtones, and messages. Back up the pager first. See
  [Erase operations](development.md#erase-operations).
- `MSG_CLEAR` is rejected while a staged restore is active; otherwise it commits
  an empty staged file as the new `/spiffs/messages.csv` using the same checked
  copy as other message edits. Other files remain.
- `FACTORY_RESET` removes `/spiffs/config.json`, `/spiffs/messages.csv`, the
  active/temporary/backup custom-ringtone files, and the message
  restore/backup/temporary files. It then restarts. It does not remove
  `/spiffs/dapnet_last.txt` or `/spiffs/ntfy_last.txt`. It is not an NVS or
  whole-chip erase.
- Full factory recovery or `erase_flash` can erase the application, SPIFFS, and
  NVS. Use it only when you intend to remove all of them.
- `SPIFFS_LS` lists the names and available sizes of files currently in
  `/spiffs`.

WebUI backup downloads are host-side files. Restoring a backup writes its
contents to the device files above; it does not save the downloaded backup JSON
as a file. The firmware's `.bak` and `.backup` files are internal recovery
files, not WebUI backup downloads.

## Configuration keys

The checked-in `config.json` contains these defaults:

| Key | Factory value | Meaning |
|-----|---------------|---------|
| `PAGER_NAME` | `"Waffle"` | Name used in full-backup metadata and filenames |
| `CALLSIGN` | `"N0CALL"` | Callsign shown on the display |
| `XTIME_ADDRESS` | `208` | Time RIC address |
| `REPEATER_NAME_SYNC_RIC` | `8` | Repeater-name sync RIC address, 0–2097151 |
| `TIMEZONE_OFFSET_H` | `0` | Fixed UTC offset in hours; fractions are rounded to the nearest minute |
| `TIME_SOURCE` | `0` | `0` = time RIC; `1` = WiFi/NTP |
| `TIME_RIC_FALLBACK` | `false` | Permit time-RIC updates during WiFi/NTP outages |
| `MSG_NEWEST_FIRST` | `true` | Show newest stored messages first |
| `DEBUG_VERBOSE` | `1` | `0` = off; `1` = RIC detail; `2` = RIC and message detail |
| `BACKLIGHT_SLEEP_TIME` | `10` | Backlight timeout in seconds, 10–120 |
| `DISPLAY_SLEEP_TIME` | `0` | LCD sleep in seconds, 10–300; `0` = never |
| `SCROLL_SPEED` | `2` | Automatic scrolling: `0` = Slow, `1` = Normal, `2` = Fast, `3` = Fastest |
| `FREQUENCY` | `439.98750` | Base radio frequency in MHz |
| `OFFSET` | `0.00350` | Device-specific frequency correction in MHz |
| `LOGGERS` | All `true` | Independent SYSTEM, MAIN, UI, LED, RADIO, WIFI, and SPIFFS loggers |
| `ADDRESSES` | 32 blank slots | RIC configuration entries |
| `WIFI_RF_MODE` | `"rf_only"` | WiFi/RF mode: `auto`, `wifi_rf`, `wifi_only`, or `rf_only` |
| `WIFI_RF_HANDOFF_TIMEOUT_SEC` | `600` | Auto no-RF timeout in seconds; integer 30–86400 |
| `WIFI_ENABLED` | `false` | Legacy mode projection and migration fallback; see below |
| `WIFI_CHECK_INTERVAL_MIN` | `5` | Periodic WiFi check interval in minutes |
| `DAPNET_USER` | Empty | DAPNET username |
| `DAPNET_PASS` | Empty | DAPNET password |
| `NTFY_ENABLED` | `false` | Enable ntfy polling |
| `NTFY_URL` | `"https://ntfy.sh"` | ntfy server base URL |
| `NTFY_USER` | Empty | Optional ntfy Basic Auth username |
| `NTFY_PASS` | Empty | Optional ntfy Basic Auth password |
| `NTFY_TOPIC` | Empty | ntfy topic; required when ntfy is enabled |
| `NTFY_POLL_INTERVAL_SEC` | `30` | Poll interval in seconds, 5–3600 |
| `WIFI_NETWORKS` | 32 blank entries | SSID/password pairs |

The receiver uses `FREQUENCY + OFFSET`. Reboot after changing either value.
Daylight saving time is not automatic. Update the fixed offset after a
daylight-saving change. Saved fractional offsets are rounded to the nearest
whole minute.

Current DAPNET requests use Basic Auth with the hardcoded
`http://hampager.de/api/calls` endpoint. Credentials are sent over plaintext
HTTP. Use DAPNET only on a trusted network. HTTPS guidance for credentials
applies to the configurable ntfy endpoint, not this DAPNET endpoint.

### WiFi/RF handoff modes

`WIFI_RF_MODE` accepts these case-sensitive strings:

| Mode | RF receiver | Runtime WiFi request |
|------|-------------|----------------------|
| `auto` | Always enabled | Off during the no-RF timeout; on at the timeout; off again after valid RF activity |
| `wifi_rf` | Enabled | Enabled |
| `wifi_only` | Asleep | Enabled |
| `rf_only` | Enabled | Disabled |

`WIFI_RF_HANDOFF_TIMEOUT_SEC` defaults to 600 seconds. It must be an integer
from 30 through 86400 seconds, inclusive.

Auto keeps RF receiving and starts a full no-RF timer at boot or when the mode
is applied. It enables runtime WiFi at the exact timeout. Any valid decoded RF
POCSAG message disables runtime WiFi and resets the full timer. Carrier noise,
RSSI updates alone, and `SIM_MSG` do not count as RF activity. Auto runtime
transitions change runtime requests only; they do not write flash or change the
persisted mode or timeout.

There are no WiFi-priority or RF-priority variants. The firmware does not
perform cross-transport arbitration or deduplication between RF and WiFi messages.

`WIFI_ENABLED` remains as a legacy projection of the configured mode: `true`
for `auto`, `wifi_rf`, and `wifi_only`, and `false` for `rf_only`. It is not the
live Auto runtime state. Use the `enabled` field in `WIFI_STATUS` for the
current runtime WiFi request.

When loading a configuration without `WIFI_RF_MODE`, legacy `WIFI_ENABLED=false`
migrates to `rf_only`, and `true` migrates to `wifi_rf`. During a `WIFI_BEGIN`
upload, a supplied new mode wins over legacy `enabled`. Older firmware ignores
the new keys. Because it cannot sleep RF, Auto and WiFi-only configurations
degrade to legacy WiFi+RF on that firmware.

DAPNET, ntfy, and NTP operate only while runtime WiFi is enabled. Blocking scan,
connect, HTTP, or NTP operations can delay the physical disconnect after the
runtime request turns off. Push messages that arrive after runtime WiFi is
disabled are ignored.

### Automatic scrolling and Last Message metadata

`SCROLL_SPEED` changes automatic timers only. Button-driven menu movement stays
at one row per button press. A missing key in an older backup defaults to `2`;
an invalid saved value also falls back to `2`. Factory images require `2`.
Older firmware ignores the new key.

| Automatic display area | Slow (`0`) | Normal (`1`) | Fast (`2`, default) | Fastest (`3`) |
|------------------------|-----------:|-------------:|--------------------:|--------------:|
| Message detail and popup | 6000 ms | 4500 ms | 3000 ms | 1500 ms |
| Idle Last Message | 400 ms | 300 ms | 200 ms | 100 ms |
| Idle identity banner | 600 ms | 450 ms | 300 ms | 150 ms |
| Network name | 400 ms | 300 ms | 200 ms | 100 ms |

Fast preserves the previous timing and is the second-fastest option. Horizontal
tickers longer than their display window contain two copies of the text with
three spaces between them. The offset wraps after the original text length plus
those three spaces, so a short blank gap appears before the text repeats. Text
that fits remains static.

For a stored latest message, the idle Last Message ticker uses:

```text
<message> - <RIC comment or numeric RIC> - <YYYY-MM-DD HH:MM> <RSSI dBm>
```

The time uses the pager's local timezone. An unavailable or nonpositive
timestamp produces `Time unknown`; RSSI `-1` produces `RSSI unknown`. The
metadata is added before ticker construction, so it remains in the scrolling
text instead of being cut off from a long message.

### RIC entries

Each `ADDRESSES` entry uses the current object format:

| Field | Meaning |
|-------|---------|
| `a` | RIC address; `-1` disables the slot |
| `en` | `1` stores matching messages; `0` ignores them |
| `no` | `1` enables the master notification switch |
| `vi` | `1` enables vibration when Notify is on |
| `bu` | `1` enables the buzzer when Notify is on |
| `fl` | `1` enables screen flash when Notify is on |
| `pr` | Notification priority, 0–5; higher values preempt a popup |
| `rt` | Ringtone ID, 0–15 |
| `vb` | Vibration pattern ID, 0–4 |
| `c` | Optional comment, up to 31 bytes |

The comment storage does not guarantee truncation at a UTF-8 character
boundary. Use short ASCII comments when you edit configuration directly.

Ringtone IDs 0–4 are 2000 Hz pulse patterns. ID 5 is a triple frequency sweep.
IDs 6–15 select the shared custom melodies.

### Repeater name sync

`REPEATER_NAME_SYNC_RIC` selects the RIC that carries repeater-name status. Its
default is `8`; valid values are `0`–`2097151`. There is no disable sentinel.
Changing the RIC clears the current learned name.

A sync payload is trimmed and limited to 31 bytes. Printable ASCII is preserved,
control bytes become spaces, and other bytes become `?`. Empty or control-only
payloads are ignored. Sync messages are consumed before the normal `ADDRESSES`
loop: they do not create stored messages, notifications, or display wakeups.
Use a distinct RIC for time sync, repeater-name sync, and normal messages. If the
time and repeater RICs collide, both special handlers run and the message is then
consumed as status traffic.

Direct radio and `SIM_MSG` input marks the name as RF-learned. DAPNET and ntfy
push input marks it as WiFi-learned; a DAPNET sync RIC does not require an
enabled normal `ADDRESSES` slot. The name is runtime state and is not written to
SPIFFS.

- An RF-learned name is forgotten when the existing 600-second RF RSSI decay
  clears the RSSI bars. WiFi-learned names are not cleared by RF decay.
- A WiFi-learned name is forgotten on the station-disconnected event, when a
  reconnect starts, and on explicit WiFi disconnect. RF-learned names are not
  cleared by these WiFi transitions.

The idle title scrolls through `<CALLSIGN>-<PAGER NAME>-<REPEATER NAME>` when a
name is available. The root **Network** screen shows WiFi status, RF RSSI, the
sync RIC, and the current name or `Name: Unknown`.

## Custom ringtones

`ringtones.json` contains a `CUSTOM_RINGTONES` array with exactly ten entries
for IDs 6–15. Each entry has:

- `name`: an optional name of at most 31 UTF-8 bytes.
- `notes`: an array of `{"n": note, "d": duration_ms}` objects. Note `-1`
  means a rest.

A melody can contain at most 64 notes or rests and 5000 ms in total. Notes use
MIDI values 0–127, or `-1` for a rest. The WebUI accepts durations of 20–2000 ms
per entry. Missing entries default to blank, silent slots.

The serial `RINGTONE_SET` helper also accepts legacy `rn` as a name alias when
`name` is absent. Use `name` for current WebUI files and backups. Serial parsing
can skip invalid notes and truncate excess entries or duration while it returns
`OK:RINGTONE`. Verify the result with `CONFIG_GET`.

`CONFIG_GET` and backups also include `CUSTOM_RINGTONES`. The firmware stages
changes with `RINGTONES_BEGIN`, `RINGTONE_SET`, and `RINGTONES_END` before it
activates the dedicated store. These three commands enforce the upload-active
state.

## Stored messages and backups

Canonical version-3 CSV rows have this form:

```text
3,read,address,rssi,unix_timestamp,message
```

- `read` is exactly `0` for unread or `1` for read.
- `address` is 0–2097151.
- `unix_timestamp` is 0–2147483647. Zero means that the reception time is unknown.
- Backslashes, carriage returns, and line feeds are escaped as `\\`, `\r`, and
  `\n`. Multiline text therefore occupies one physical row.
- Message text is limited to 255 UTF-8 bytes.
- The store holds at most 256 valid messages. When full, a new append removes
  the oldest valid row and keeps the newest 256. The same append migrates an
  older oversized store down to this limit.
- The pager UI exposes all 256 valid messages plus **Back**. Invalid physical
  CSV rows are ignored. UI and serial edit indices count valid messages, so
  they match the zero-based rows returned by `MSG_GET`.
- `MSG_GET` returns every valid stored row. Staged message restore accepts at
  most 256 messages.
- Using the 640-byte row-buffer limit as a conservative bound, 256 rows occupy
  at most 163840 bytes of payload per file before SPIFFS overhead. The
  partition is 983040 bytes. Normal edit/restore copy needs two complete
  copies; the host capacity test conservatively reserves three copies plus 25%
  for filesystem overhead and other data.

A full WebUI backup uses `"format": "waffle-full-backup"` and `"version": 1`.
It contains the complete configuration and message objects. Config-only and
full backups contain credentials. Full backups also contain private messages.
WebUI full-backup validation accepts at most 256 messages. Boot/recovery
compacts a legacy oversized store before reading it; the WebUI does not
truncate a backup to make it fit.

Every append, read/unread, delete, and clear canonicalizes the valid rows into a
complete staged file and drops invalid physical rows. Commit validates the
staged and current files, removes the old current name, and copies the staged
bytes into a newly created current. It byte-compares the copy, removes staging,
and reads current back. A failure before commit leaves the original in place;
a power loss or write failure after current removal can leave a partial new
current plus the staged file. The next recovery explicitly resets all message
names rather than risking alias cleanup or permanently blocking storage.
Message history can therefore be lost after an interrupted commit; the
message-only reset preserves configuration and custom ringtones. Invalid
outgoing addresses, timestamps, read flags, and unterminated text are rejected
before modification. Every append still rewrites the store, increasing SPIFFS
write amplification; device wear testing remains necessary.

A store-generation change cancels stale pager popup actions, queued actions,
and notifications from older generations. The firmware rebuilds the summary and
index map before publishing a new generation; a summary read, seek, or close
failure clears the map instead of publishing partial indices. Recovery runs
before action validation and `MSG_GET`. An explicit message-only reset rebuilds
the empty map before advancing the generation and aborts the ordinary action
that discovered the ambiguity; if that rebuild fails, the old generation is
still invalidated. Every radio/UI/serial mutation attempt also reloads the map
and advances the generation, even when commit reports failure, because current
may already have been removed or replaced. Summary validity stays latched false
until a complete reload succeeds, so later actions and `MSG_GET` retry the
rebuild instead of using an empty or partial map. Notification dequeue
and popup publication use the same store lock, with a final generation check after
ringtones or flashes. These rules prevent a rollover, restore, recovery, or
message-order change from turning an old message index into an action on a
different row. WebUI edits also supply the generation
returned by `MSG_GET`; a stale generation is rejected before the device mutates
the store. Boot holds the store lock through recovery, configuration loading,
final summary reload, and generation publication so the early diagnostic serial
task cannot observe an intermediate index map.

Message restore uses the same checked new-current copy-and-readback commit as
other edits. Any append, read/unread, delete, or clear is rejected while a
restore is active, preserving the staged file instead of cancelling it.
`MSG_RESTORE_ABORT` explicitly discards message history and resets the four
message names; 60 seconds of restore inactivity has the same effect when the
store is next checked. Factory reset remains an intentional separate
destructive operation. Configuration is written before messages during a full
WebUI restore. A later message failure can therefore leave the new
configuration active.

## ntfy operation

Waffle polls an ntfy topic through a configured WiFi network. It does not need
an inbound port or a public IP address.

- The bridge and pager must use the same server, topic, and credentials.
- Waffle accepts structured `extra.ric` metadata. Without it, Waffle looks for
  `RIC <address>` in the title, footer, or body.
- The enabled-RIC filter still applies after a publication is read. A
  publication without a RIC, or without a matching enabled RIC, is ignored. It
  is not stored as an unaddressed message.
- Polling uses the ntfy `poll=1` API and Basic Auth when credentials are set.
- `/spiffs/ntfy_last.txt` stores the configuration hash, message cursor, and
  initial timestamp baseline in the three-line format above. This prevents
  cached messages from appearing again after restart.
- Changing the server, topic, or username resets the cursor.
- Polling can delay delivery by the poll interval and network conditions.
- ntfy mode keeps WiFi connected and can use more power than periodic DAPNET
  handover.

HTTPS is required when credentials are set. Credentials are stored in
`config.json`. Protect configuration exports and SPIFFS images. Status responses
do not include the server URL, topic, username, password, or message cursor.

## Receive and UI pipeline

```text
SX1278/SX1262 radio
  → on-air sync-word detection (inverted value 0x832DEA27)
  → 64-byte FIFO read (16 codewords)
  → bitwise inversion to logical POCSAG codewords (sync 0x7CD215D8)
  → BCH(32,21) decode with single-bit correction
  → address and message codeword parsing
  → 7-bit ASCII unpacking
  → FreeRTOS queue
  → message storage, notifications, and UIHandler
  → u8g2 framebuffer on the 128 × 64 display
```

The current PlatformIO environments select the SX1278. SX1262 driver source is
also present, but it is not a current build environment.

`UIHandler` owns the menu state and button handling. `u8g2` draws text,
bitmaps, boxes, and frames into the framebuffer. The WebUI reads that same
framebuffer for screen mirroring.

Current workflows are POCSAG receive workflows. The message simulator injects
a fake received message; it does not transmit POCSAG.

## Serial interface

Command names are case-sensitive. LF or CR terminates a command. The firmware
does not trim leading or trailing whitespace. A command can contain at most
4095 UTF-8 bytes. Oversized commands are discarded through the next line ending
and return `ERR:Command too long`. Unknown commands return
`ERR:Unknown command`.

Only `MSG_RESTORE_BEGIN`, `MSG_RESTORE_END`, `RINGTONES_BEGIN`, and
`RINGTONES_END` require an exact full-command match. The other handlers use
prefix matching. For no-argument prefix-matched commands, trailing text is
ignored. For example, `MSG_CLEARjunk`, `FACTORY_RESETjunk`, and `REBOOTjunk`
still execute those operations. Do not append comments or other text to a
command.

`RIC_SET`, `WIFI_SET`, `RINGTONE_SET`, and `SIM_MSG` parse numbers with
`atoi`. A numeric prefix is accepted, and a nonnumeric or empty argument becomes
zero. Always supply valid decimal arguments. `MSG_DELETE` and `MSG_READ` instead
require a complete nonnegative decimal index; trailing non-space text is
rejected. `MSG_READ` accepts only read state `0` or `1`, defaulting to `1` when
omitted. Invalid arguments return `ERR:Invalid index`.

The serial transport depends on the build target:

| Environment | Console transport |
|-------------|-------------------|
| `lolin-s3-mini-sx1278-debug` | ESP32-S3 USB Serial/JTAG |
| `lolin-s3-mini-sx1278-release` | UART0 at 115200 baud |

The WebUI opens the selected serial port at 115200 baud for both targets.

The WebUI custom-command field trims leading and trailing whitespace. It does
not confirm destructive commands automatically. Use the commands carefully.

### Information and control commands

| Command | Action and response |
|---------|---------------------|
| `PING` | Return `PONG`. |
| `VERSION` | Return `VERSION:<CODE_REV>`. |
| `STATUS` | Return uptime, RSSI, the raw `gotXTIME` pending flag as `xtime`, and free heap. This is not the separate `clockValid` flag. |
| `WIFI_STATUS` | Return `WIFI_STATUS:enabled=<enabled> state=<state> last_fetch=<timestamp> mode=<mode> timeout=<seconds> rf=<rf>`. This retains the original prefix and first three fields, then appends mode, timeout, and RF request. `enabled` is the runtime WiFi request. |
| `NTFY_STATUS` | Return enabled, connected, state, last-poll, last-error, and message-count fields. Credentials and the message cursor are not included. |
| `SPIFFS_LS` | List `/spiffs` names and available sizes between `FILES_BEGIN` and `FILES_END`. |
| `SPLASH` | Hold the splash until a button event. A ready display also returns `OK:Splash shown` and `EVT:SCREEN`. |
| `REBOOT` | Restart the pager. |
| `SCREEN_CAPTURE` | Send the framebuffer between `SCREEN_BEGIN` and `SCREEN_END` as uppercase hex, 32 bytes per line. |
| `BTN_UP` | Inject an Up button event. |
| `BTN_OK` | Inject an OK button event. |
| `BTN_DOWN` | Inject a Down button event. |
| `SIM_MSG <ric> <rssi> <text>` | Inject a fake message through the normal incoming-message path. This does not transmit RF. Use a RIC in 0–2097151 and text of at most 255 bytes. The RIC must match a configured slot or the repeater sync RIC; storage requires an enabled normal slot. A matched but disabled slot can return `OK:Simulated` without storage. Repeater sync input returns `OK:Simulated` without storage, notification, or display wakeup. |

### Time commands

| Command | Action |
|---------|--------|
| `SET_TIME <epoch>` | Set the clock from a positive Unix timestamp. |
| `SET_TIME <epoch> <offset-hours>` | Set the clock and save a fixed UTC offset from -12 to +14. Fractional offsets are rounded to the nearest whole minute. |

### Configuration commands

| Command | Action |
|---------|--------|
| `CONFIG_GET` | Return the current configuration as `CONFIG:<json>`. |
| `CONFIG_SET <json>` | Apply and save the supported general and optional `ADDRESSES` fields. |
| `CONFIG_BEGIN <header-json>` | Immediately apply supported general header fields and clear all 32 RIC slots in RAM. |
| `RIC_SET <index> <entry-json>` | Set one RIC slot. Index is 0–31; the entry uses the RIC fields documented above. |
| `CONFIG_END` | Save the current general and RIC configuration, then refresh message and RIC summaries. |
| `WIFI_BEGIN <header-json>` | Stage handoff mode/timeout, immediately apply other WiFi, DAPNET, ntfy, and time header fields, then clear all 32 network slots in RAM. |
| `WIFI_SET <index> <network-json>` | Set one network. Index is 0–31. The object has `ssid` and `pass` strings of at most 31 and 63 bytes. |
| `WIFI_END` | Apply staged handoff settings, save the current configuration, and signal a WiFi reconfiguration. |
| `RINGTONES_BEGIN` | Clear the staged library and start an active-checked custom-ringtone upload. |
| `RINGTONE_SET <6-15> <entry-json>` | Stage one custom melody during the active upload. The entry uses the format documented above. |
| `RINGTONES_END` | Save and activate the staged melody library. An active upload is required. |

`CONFIG_BEGIN` and `CONFIG_SET` support `PAGER_NAME`, `CALLSIGN`,
`XTIME_ADDRESS`, `REPEATER_NAME_SYNC_RIC`, `TIMEZONE_OFFSET_H`, `TIME_SOURCE`, `TIME_RIC_FALLBACK`,
`FREQUENCY`, `OFFSET`, `MSG_NEWEST_FIRST`, `DEBUG_VERBOSE`,
`BACKLIGHT_SLEEP_TIME`, `DISPLAY_SLEEP_TIME`, and `LOGGERS`. `CONFIG_SET` also
accepts up to 32 `ADDRESSES` entries. If that array is present, unused slots are
cleared. If it is absent, existing RICs remain. `CONFIG_BEGIN` clears all RICs
instead of consuming an `ADDRESSES` array.

`REPEATER_NAME_SYNC_RIC` must be an integer from `0` through `2097151`. An
invalid serial value returns `ERR:Invalid repeater sync RIC` before the other
header fields are applied. A missing field preserves the current value. The
WebUI uses `8` when an older backup does not contain the field.

`CONFIG_SET` is not a full `CONFIG_GET` restore. It does not apply WiFi, DAPNET,
ntfy, WiFi-network, or custom-ringtone fields. It also does not refresh the RIC
summaries.

`WIFI_BEGIN` uses the lowercase header keys `mode`, `handoffTimeoutSec`,
`enabled`, `interval`, `user`, `pass`, `ntfyEnabled`, `ntfyUrl`, `ntfyUser`,
`ntfyPass`, `ntfyTopic`, `ntfyPollInterval`, and `timezone`. It also accepts
`TIME_SOURCE` and `TIME_RIC_FALLBACK`. The interval is clamped to at least 1
minute, the ntfy poll interval to 5–3600 seconds, and the timezone to -12–+14
hours with minute rounding.

`mode` accepts `auto`, `wifi_rf`, `wifi_only`, or `rf_only`.
`handoffTimeoutSec` must be an integer from 30 through 86400. A missing timeout
preserves the current timeout. If `mode` is missing, legacy `enabled=true` maps
to `wifi_rf` and `false` maps to `rf_only`; a supplied `mode` wins over
`enabled`. An invalid mode returns `ERR:Invalid WiFi RF mode`, and an invalid
timeout returns `ERR:Invalid WiFi RF handoff timeout`, before the other header
fields are applied. `WIFI_END` applies and saves the staged handoff settings.

Configuration and WiFi staging is not enforced or atomic. `RIC_SET`,
`CONFIG_END`, `WIFI_SET`, and `WIFI_END` work without a preceding `BEGIN`.
Each `END` saves current global state. Each `BEGIN` changes its non-handoff RAM
fields immediately; staged handoff settings apply at `WIFI_END`. Only ringtone
upload and message restore enforce an active flag.

Use a JSON object with the required fields. Some configuration handlers accept
other JSON roots or missing fields and can return `OK` without applying the
requested change. A `BEGIN` command can still clear slots in that case. Verify
the result with `CONFIG_GET`; do not treat `OK` as proof that every field
changed.

The WebUI writes configuration in stages. It sends `CONFIG_BEGIN`, all 32
`RIC_SET` entries, and `CONFIG_END`. It then sends `WIFI_BEGIN`, all 32
`WIFI_SET` entries, and `WIFI_END`. Custom melodies use their own active-checked
sequence. Do not replace this sequence with `CONFIG_GET` → `CONFIG_SET` for a
full restore.

### Message commands

| Command | Action |
|---------|--------|
| `MSG_GET` | Return every parseable v2/v3 row, reformatted as canonical v3, between `MSGS_BEGIN <generation>` and `MSGS_END <generation>`. The rolling store contains at most 256 valid rows. A missing file returns an empty list after checked recovery. The command is rejected while a restore is active. Recovery failure returns `ERR:Message read failed` before the begin marker; later commands retry recovery. Read/format/close failures after the begin marker return the same error followed by the matching end marker so the transport can drain; every error stream must be rejected. |
| `MSG_CLEAR [generation]` | Reject the command while a restore is active; otherwise commit an empty staged file over `messages.csv`. Refresh UI summaries and return success only after the commit succeeds. |
| `MSG_DELETE <index> [generation]` | Delete the zero-based valid-message index at `index`, matching `MSG_GET`, through a streamed temporary-file rewrite. |
| `MSG_READ <index> [read-state] [generation]` | Set the zero-based valid-message index read state through a streamed rewrite. The state is optional and defaults to `1`; only `0` (unread) and `1` (read) are accepted. Supply the state when supplying a generation. |
| `MSG_RESTORE_BEGIN` | Start an empty, active-checked transactional message restore. |
| `MSG_RESTORE <canonical-v3-row>` | Append one exact canonical version-3 row to the active staged restore, up to 256 rows. |
| `MSG_RESTORE_END` | Replace the active message store with the staged rows through the checked new-current copy/readback commit and return the restored count. An active restore is required. Failure invalidates the generation and forces recovery on the next storage user. |
| `MSG_RESTORE_ABORT` | Explicitly discard message history, reset all four message names, rebuild summaries, and advance the generation. Configuration and custom ringtones are not targets of this message-only reset. |
| `FACTORY_RESET` | Remove configuration, messages, custom-ringtone files, and message restore/backup/temporary files, then restart. |

`MSG_CLEAR`, `MSG_RESTORE_ABORT`, and `FACTORY_RESET` are destructive.
`MSG_DELETE` and `MSG_READ` use the same valid-message indices as `MSG_GET`;
invalid physical CSV rows do
not consume an index. A successful edit canonicalizes the valid rows and drops
invalid physical rows.

The generation argument is optional for legacy raw-command compatibility. The
WebUI sends the generation from the latest completely validated `MSG_GET`
response. A malformed generation returns `ERR:Invalid generation`; a generation
that does not match the current store returns `ERR:Stale message index`. Either
error leaves the store and any active restore unchanged. The begin/end markers
from one `MSG_GET` carry the same generation. Device message actions must not be
enabled for a stream without a valid, matching generation pair.

An out-of-range edit returns `ERR:Invalid index` without changing current. A
read, write, close, copy, cleanup, or readback failure returns an operation
error. Failure before commit preserves the original; failure after current
removal can replace or damage it, so every attempt refreshes summaries and
advances the generation and the next storage user performs checked recovery.
Success is returned only after the new current passes post-cleanup readback.

`MSG_DELETE`, `MSG_READ`, and `MSG_CLEAR` refresh the UI summaries and index map
after every mutation attempt, not only successful ones. A clear staging, close,
or commit failure returns `ERR:Message clear failed`.

A staged restore can contain at most 256 rows. Any inactive-state, row-limit,
parse, canonical-format, write, or close error aborts the active session but
leaves its staged name for checked recovery instead of removing a possible
alias. The next storage user performs message-only recovery. `MSG_RESTORE_END`
accepts an empty staged restore and commits zero rows. Use
`MSG_RESTORE_ABORT` to discard the staged restore immediately; 60 seconds of
inactivity also expires it when the store is next checked.

`FACTORY_RESET` is not a whole-chip or NVS erase. Other SPIFFS files remain.
No current serial command transmits POCSAG or a carrier. `SIM_MSG` only injects
a received-message event into the firmware.
