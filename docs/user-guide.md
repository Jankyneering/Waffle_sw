# Pager user guide

The pager has a 128 × 64 display and three buttons: **UP**, **OK**, and **DOWN**.
This guide follows the current `UIHandler` state machine.

## Screenshot provenance

The images in this guide are **code-generated host renders with example dynamic
data**. They are not hardware photos and are not hardware-verified.

The renderer executes the real `UIHandler.cpp` and `u8g2` sources. It drives the
real button handlers and captures the real framebuffer. Callsigns, messages,
RICs, RSSI values, counts, and timestamps are labeled example fixtures.

The images show the logical `U8G2_R0` framebuffer. Physical panel orientation,
flip mode, contrast, backlight, and electrical behavior are not simulated.

- [Complete generated screen inventory](ui/index.md)
- [Source hashes, navigation, fixtures, and limitations](ui/manifest.json)
- [Renderer guide](../tools/ui_docs/README.md)

## Buttons and menu geometry

- **UP** moves to the previous item or scrolls up.
- **DOWN** moves to the next item or scrolls down.
- **OK** opens the selected item or confirms an action.
- Root, settings, message, RIC, and option lists wrap at both ends.
- Three rows are visible at once. A filled selection box marks the current row.
- A right-edge scrollbar appears when more rows are available. Its thumb follows
  the selected row, including **Back**, so movement remains visible between
  similar rows. Message detail and popup views keep their existing arrows.

On the idle screen, **OK** opens the root menu. **UP** and **DOWN** do nothing
on that screen.

## Idle screen

The idle screen shows:

- A 7-character top-left ticker with `<CALLSIGN>-<PAGER NAME>-<REPEATER NAME>`.
  The repeater component is omitted until a name is learned.
- `N unread` or `No new messages`.
- The last message preview, followed by its RIC name or numeric RIC, reception
  time, and RSSI when those values are available.
- WiFi state, an unread envelope, and RSSI bars when those inputs are present.
- Local `HH:MM` only when a valid system clock is available. The clock can be
  set by a time RIC, WiFi/NTP, or `SET_TIME`.

![Idle screen with example unread message](ui/idle_example.png)

At the default Fast speed, the identity ticker advances one character every
300 ms when the combined text is longer than 7 characters. Clipping keeps it out
of the clock and status icons. **Settings → Scroll speed** changes this timer.

![Scrolled idle identity ticker](ui/idle_status_scrolled.png)

The default idle timeout is 30 seconds. Firmware activity and automatic
scrolling also affect when the pager returns to idle.

### Top-bar indicators

- The envelope appears when the unread count is greater than zero.
- WiFi icons show active, signal-strength, idle, and error states when WiFi is
  enabled. No WiFi icon is drawn when WiFi is disabled.
- RSSI bars use live radio RSSI, or the stored message RSSI in message detail.
- Network messages with RSSI `-1` do not show RF bars or a numeric RSSI.

For valid RF RSSI values, the bars use these ranges:

| RSSI range | Bars |
|------------|------|
| `RSSI > -102 dBm` | 4 |
| `-126 dBm < RSSI ≤ -102 dBm` | 3 |
| `-150 dBm < RSSI ≤ -126 dBm` | 2 |
| `-174 dBm < RSSI ≤ -150 dBm` | 1 |
| `RSSI ≤ -174 dBm` | 0 |

After 600 seconds without an RF RSSI update, the bars clear and an RF-learned
repeater name is forgotten at the same time. This does not clear a WiFi-learned
name. A WiFi-learned name is instead forgotten on WiFi disconnect or AP loss.

## Splash and blank screens

The release splash contains the Waffle logo, `Waffle`, `POCSAG`, the callsign,
the reset reason, and the code revision. A button dismisses a held splash.

![Release splash with example fixture data](ui/splash.png)

`blankScreen()` clears the framebuffer. Sleep, wake, and backlight operations
control power; they are not additional menu screens.

## Root menu

The root menu contains **Messages**, **Settings**, **Network**, **About**, and **Back**.

![Root menu with Messages selected](ui/root_00_messages.png)

**Back** returns to idle. **About** shows `Waffle POCSAG`, the code revision,
and the RIC and message counts. **UP**, **OK**, or **DOWN** leaves About and
returns to the previous menu context.

![About screen](ui/about_from_root.png)

### Network status

**Network** shows the current WiFi state or WiFi RSSI, live RF RSSI, the
repeater-name sync RIC, and the learned name. It shows `Name: Unknown` when no
name is available. At the default Fast speed, long names scroll in a 21-character
window every 200 ms. **UP**, **OK**, or **DOWN** returns to the root menu.

![Network status with example repeater name](ui/network_initial.png)

![Scrolled Network repeater name](ui/network_scrolled.png)

## Messages

The message list contains up to 256 valid stored messages and a final **Back**
row. Three rows are visible at a time, with a selected-row scrollbar at the
right edge. An empty list shows `No messages` and **Back**. When all 256 slots
are full, a new message replaces the oldest stored message.

Each message row can contain:

- A filled dot for an unread message.
- The RIC comment when one is available, otherwise the numeric RIC address.
- Numeric RSSI when the supplied value is not `-1`.

![Message list with example data](ui/messages_00.png)

**OK** on a valid message opens its detail. **OK** on **Back** returns to the
root menu.

### Message detail

Detail view wraps message text and adds a timestamp row and a **Back** row.
The timestamp uses local time. A nonpositive timestamp produces `Time unknown`.

![Message detail with example text](ui/message_detail_initial.png)

- **UP** scrolls up one line. If **Back** is selected, the first **UP** only
  clears that selection. At the top with **Back** not selected, **UP** returns
  to the message list.
- **DOWN** scrolls down one line. At the bottom, **DOWN** selects **Back**.
- **OK** on **Back** returns to the message list.
- **OK** elsewhere in the detail opens message options.
- Manual **UP** or **DOWN** pauses automatic detail scrolling.

Unpaused detail and popup scrolling wraps to the top. The idle, identity, and
Network tickers advance independently. **Settings → Scroll speed** controls all
of these automatic intervals; see [Automatic scrolling](#automatic-scrolling)
below.

### Message options

The options are **Mark as read**, **Mark as unread**, **Delete**, and **Back**.

![Message options](ui/message_options_02_delete.png)

**Mark as read** and **Mark as unread** request the corresponding firmware
action and return to the message list. **Back** returns to detail.

**Delete** opens a confirmation with **No** selected by default. **UP** or
**DOWN** toggles Yes/No. **OK** returns to the message list. Only **Yes**
requests deletion.

![Delete confirmation with No selected](ui/confirm_delete_no.png)

## New-message popup

An external new-message event opens the popup. It shows three rows of wrapped
text and scroll arrows. It has no timestamp or **Back** row.

![New-message popup with example text](ui/popup_message.png)

Any button dismisses the popup. A valid message index opens **Mark as read?**
with **Yes** selected. An invalid index returns to idle.

![Mark-as-read confirmation](ui/mark_read_yes.png)

**UP** or **DOWN** toggles Yes/No. **OK** returns to idle. Only **Yes** requests
the mark-read action. A store-generation change cancels stale popup actions and
queued notifications from older generations, so an old index cannot act on a
different message after a rollover or restore. The firmware checks the
notification generation again after ringtones or screen flashes and before it
opens the popup.

## Automatic scrolling

**Settings → Scroll speed** changes automatic timers only. Button-driven menu
movement stays at one row per button press. **Fast** is the default, preserves
the previous timing, and is the second-fastest option.

| Automatic display area | Slow | Normal | Fast (default) | Fastest |
|------------------------|-----:|-------:|---------------:|--------:|
| Message detail and popup | 6000 ms | 4500 ms | 3000 ms | 1500 ms |
| Idle Last Message | 400 ms | 300 ms | 200 ms | 100 ms |
| Idle identity banner | 600 ms | 450 ms | 300 ms | 150 ms |
| Network name | 400 ms | 300 ms | 200 ms | 100 ms |

Horizontal tickers longer than their display window contain two copies of the
text with three spaces between them. The offset wraps after the original text
length plus those three spaces, so a short blank gap appears before the text
repeats. Text that fits remains static.

### Last Message metadata

The idle Last Message ticker uses:

```text
<message> - <RIC comment or numeric RIC> - <YYYY-MM-DD HH:MM> <RSSI dBm>
```

The reception time uses the pager's local timezone. An unavailable or
nonpositive timestamp produces `Time unknown`; RSSI `-1` produces
`RSSI unknown`. Metadata is added before ticker construction, so it remains in
the scrolling text instead of being cut off from a long message.

![Last Message metadata at the end of the ticker](ui/idle_last_message_metadata.png)

## Settings

The settings list contains eleven entries. Dynamic values appear in the row text.

| Entry | Display and OK behavior |
|-------|-------------------------|
| `RICs` | Opens the RIC list |
| `WiFi` | Shows `Mode: Auto`, `Mode: WiFi+RF`, `Mode: WiFi only`, or `Mode: RF only`; OK cycles through the four modes, then saves |
| `Message order` | Shows `Order: Newest` or `Order: Oldest`; OK toggles it |
| `Debug log` | Cycles `Debug: Off`, `Debug: RIC`, and `Debug: Message` |
| `Backlight` | Shows seconds; OK steps through 10–120 and wraps to 10 |
| `LCD sleep` | Shows `Never` or seconds; OK steps 0 → 10…300 → 0 |
| `Scroll speed` | Shows `Scroll: Slow`, `Normal`, `Fast`, or `Fastest`; OK cycles through the four speeds and saves |
| `Erase messages` | Opens erase confirmation with **No** selected |
| `Factory reset` | Opens factory confirmation with **No** selected |
| `About` | Opens About and returns to Settings |
| `Back` | Returns to the root menu |

![Settings with RICs selected](ui/settings_00_rics.png)

![Backlight setting and selected-row scrollbar](ui/settings_04_backlight.png)

![Scroll speed set to Fast](ui/settings_06_scroll_speed.png)

Value changes remain in Settings and request the corresponding firmware
action.

### WiFi and RF handoff

Use the WebUI's **RF / WiFi mode** selector to choose **Auto**, **WiFi + RF**,
**WiFi only**, or **RF only**. Auto keeps RF receiving and starts a full no-RF
timer at boot or when the mode is applied. WiFi turns on at the exact timeout.
Any valid decoded RF POCSAG message turns runtime WiFi off and restarts the
full timer. Carrier noise, RSSI alone, and the message simulator do not count
as RF activity. The default timeout is 600 seconds; valid values are whole
numbers from 30 through 86400 seconds.

**WiFi + RF** enables both transports. **WiFi only** enables WiFi and sleeps RF.
**RF only** enables RF and disables WiFi. Auto runtime transitions do not write
flash. DAPNET, ntfy, and NTP operate only while runtime WiFi is enabled;
blocking network operations can delay the physical disconnect, and late push
messages are ignored after runtime WiFi is disabled.

The physical **Settings → WiFi** row is a four-mode selector. OK cycles through
**Auto → WiFi+RF → WiFi only → RF only** and saves the selected mode. The row
shows the configured mode; the WiFi status icon shows the live runtime request,
so the icon can change while the Auto row remains selected. See the
[firmware reference](reference.md#wifirf-handoff-modes) for the legacy
`WIFI_ENABLED` projection, migration, older-firmware behavior, and serial status
fields.

### Callsign and time settings

The current device menu has no **Time settings** item. The compiled callsign
screen only says `Edit via web UI`, and no current public button transition
enters that state.

Use the [WebUI user guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/user-guide.md)
to edit the callsign and to configure the time RIC, WiFi/NTP, fallback, and UTC
offset.

### Repeater name sync

Use the WebUI's **Repeater name sync** card to set the sync RIC. The default is
`8`; valid values are `0`–`2097151`. Apply the change with **Write to Device**.
Older backups without this field default to `8`.

A sync message updates only the runtime name. It is not stored and does not
trigger a notification or display wakeup. Payloads are trimmed to 31 bytes of
printable ASCII; empty payloads are ignored. Changing the RIC clears the old
name. Keep this RIC distinct from the time RIC and normal message RICs.

The name appears in the idle identity ticker and the **Network** screen. It is
not saved in SPIFFS. RF-learned names expire with RF RSSI decay; WiFi-learned
names expire on WiFi disconnect or AP loss.

### RIC list

The RIC list contains RIC rows and a final **Back** row. Three rows are visible
at a time. An empty list shows `No RICs configured` and **Back**.

A filled box means that the RIC is enabled. An empty box means that it is
disabled. The row shows the comment or RIC address. **OK** on a RIC requests a
toggle and remains in the list. Main performs the actual toggle and refreshes
the summaries.

![RIC list with example entries](ui/rics_00.png)

### Erase messages

**Erase messages** opens `Erase ALL` / `messages?` with **No** selected. Only
**Yes** requests erasure of all stored messages. **OK** returns to Settings.
Configuration is not the target of this action.

![Erase-messages confirmation](ui/confirm_erase_no.png)

### Factory reset

**Factory reset** opens `Erase EVERYTHING?` / `Config + msgs` with **No**
selected. Only **Yes** requests the factory-reset action. **OK** returns to
Settings. Main removes configuration, custom ringtones, and messages, then
restarts the pager.

![Factory-reset confirmation with No selected](ui/confirm_factory_no.png)

Back up configuration and messages with the WebUI before you confirm a factory
reset. Backups contain credentials, and full backups also contain private
messages. Full-backup validation accepts at most 256 messages. Boot/recovery
compacts a legacy larger store before storage commands are enabled. See
[Stored messages and backups](reference.md#stored-messages-and-backups).

## WebUI and further reference

- [WebUI user guide](https://github.com/Jankyneering/Waffle-WebUI/blob/main/docs/user-guide.md)
  — configuration, backups, screen mirror, virtual buttons, and firmware updates.
- [Firmware reference](reference.md) — configuration fields, storage formats,
  ntfy, and every serial command.
- [Development quick start](development.md) — builds, tests, flashing, and
  packaging.
