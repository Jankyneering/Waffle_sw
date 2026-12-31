# Waffle UI host renders

> **Code-generated host renders with EXAMPLE dynamic data — not hardware photos and not hardware-verified.**

The images are decoded directly from framebuffers produced by the real `UIHandler.cpp` and u8g2 sources. Navigation uses the public `UIHandler` button handlers; `capture.cpp` directly includes `UIHandler.cpp` for the firmware's actual menu labels and counts. See `manifest.json` for source SHA-256 hashes, raw framebuffer hashes, PNG hashes, navigation buttons, firmware menu metadata and fixture disclosure.

## Regenerate

```sh
python3 tools/ui_docs/render.py
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tools/ui_docs -p 'test_*.py' -v
```

## Display and fixtures

- Logical framebuffer: **128×64**; PNGs are **512×256** (nearest-neighbor, 4×).
- Firmware configuration: `ST7567`, `RELEASE`, `S3MINI`; full-buffer `u8g2_Setup_st7567_enh_dg128064i_f`.
- Callsign `EXAMPLE`, revision `host-render`, reset reason `Power on`; all names, messages, RICs, RSSI values and counts are invented examples.
- Detail timestamp is fixed at `2025-01-01T00:00:00Z`; idle wall-clock time is hidden and ticker phases use explicit host-timer advances.

## Coverage and limitations

Captured **72 screens** in states: `ABOUT`, `BLANK`, `CONFIRM_DELETE`, `CONFIRM_ERASE`, `CONFIRM_FACTORY`, `IDLE`, `MARK_READ`, `MENU`, `MESSAGES`, `MESSAGE_DETAIL`, `MESSAGE_OPTIONS`, `NETWORK`, `POPUP_MESSAGE`, `SETTINGS`, `SET_RICS`, `SPLASH`.

- `SET_CALLSIGN` is not captured: its draw/handler functions exist, but no current public handler transition reaches it; the source marks callsign editing as web-UI-only.
- The PNG is the logical `U8G2_R0` framebuffer. Hardware flip mode, contrast, SPI/GPIO and panel timing are stubbed, so these are not electrical or physical panel simulations.
- Host time advances only for explicit captures. Manual detail scrolling and selected idle/Network ticker phases are included; other auto-scroll phases are not exhaustive.

## Screen inventory

| Capture | State | Menu path | PNG |
|---|---|---|---|
| `splash` | `SPLASH` | Startup > Splash | [splash.png](splash.png) |
| `blank` | `BLANK` | Display > Blank | [blank.png](blank.png) |
| `idle_empty` | `IDLE` | Idle > No messages | [idle_empty.png](idle_empty.png) |
| `idle_example` | `IDLE` | Idle > Example unread message | [idle_example.png](idle_example.png) |
| `idle_last_message_scrolled` | `IDLE` | Idle > Scrolled Last Message ticker | [idle_last_message_scrolled.png](idle_last_message_scrolled.png) |
| `idle_last_message_wrapped` | `IDLE` | Idle > Wrapped Last Message ticker | [idle_last_message_wrapped.png](idle_last_message_wrapped.png) |
| `idle_last_message_metadata` | `IDLE` | Idle > Last Message metadata end | [idle_last_message_metadata.png](idle_last_message_metadata.png) |
| `idle_status_scrolled` | `IDLE` | Idle > Scrolled identity ticker | [idle_status_scrolled.png](idle_status_scrolled.png) |
| `root_00_messages` | `MENU` | Idle > Menu > Messages | [root_00_messages.png](root_00_messages.png) |
| `root_01_settings` | `MENU` | Idle > Menu > Settings | [root_01_settings.png](root_01_settings.png) |
| `root_02_network` | `MENU` | Idle > Menu > Network | [root_02_network.png](root_02_network.png) |
| `root_03_about` | `MENU` | Idle > Menu > About | [root_03_about.png](root_03_about.png) |
| `root_04_back` | `MENU` | Idle > Menu > Back | [root_04_back.png](root_04_back.png) |
| `network_initial` | `NETWORK` | Idle > Menu > Network > Initial | [network_initial.png](network_initial.png) |
| `network_scrolled` | `NETWORK` | Idle > Menu > Network > Scrolled | [network_scrolled.png](network_scrolled.png) |
| `about_from_root` | `ABOUT` | Idle > Menu > About | [about_from_root.png](about_from_root.png) |
| `about_from_settings` | `ABOUT` | Idle > Menu > Settings > About | [about_from_settings.png](about_from_settings.png) |
| `messages_empty` | `MESSAGES` | Idle > Menu > Messages > Empty | [messages_empty.png](messages_empty.png) |
| `messages_00` | `MESSAGES` | Idle > Menu > Messages > Example message 1 | [messages_00.png](messages_00.png) |
| `messages_01` | `MESSAGES` | Idle > Menu > Messages > Example message 2 | [messages_01.png](messages_01.png) |
| `messages_02` | `MESSAGES` | Idle > Menu > Messages > Example message 3 | [messages_02.png](messages_02.png) |
| `messages_03` | `MESSAGES` | Idle > Menu > Messages > Example message 4 | [messages_03.png](messages_03.png) |
| `messages_04` | `MESSAGES` | Idle > Menu > Messages > Example message 5 | [messages_04.png](messages_04.png) |
| `messages_05` | `MESSAGES` | Idle > Menu > Messages > Back | [messages_05.png](messages_05.png) |
| `message_detail_initial` | `MESSAGE_DETAIL` | Idle > Menu > Messages > Example message 1 > Detail | [message_detail_initial.png](message_detail_initial.png) |
| `message_detail_scrolled` | `MESSAGE_DETAIL` | Idle > Menu > Messages > Example message 1 > Detail > Scrolled | [message_detail_scrolled.png](message_detail_scrolled.png) |
| `message_detail_back` | `MESSAGE_DETAIL` | Idle > Menu > Messages > Example message 1 > Detail > Back | [message_detail_back.png](message_detail_back.png) |
| `message_options_00_mark_as_read` | `MESSAGE_OPTIONS` | Idle > Menu > Messages > Example message 1 > Options > Mark as read | [message_options_00_mark_as_read.png](message_options_00_mark_as_read.png) |
| `message_options_01_mark_as_unread` | `MESSAGE_OPTIONS` | Idle > Menu > Messages > Example message 1 > Options > Mark as unread | [message_options_01_mark_as_unread.png](message_options_01_mark_as_unread.png) |
| `message_options_02_delete` | `MESSAGE_OPTIONS` | Idle > Menu > Messages > Example message 1 > Options > Delete | [message_options_02_delete.png](message_options_02_delete.png) |
| `message_options_03_back` | `MESSAGE_OPTIONS` | Idle > Menu > Messages > Example message 1 > Options > Back | [message_options_03_back.png](message_options_03_back.png) |
| `confirm_delete_no` | `CONFIRM_DELETE` | Idle > Menu > Messages > Example message 1 > Options > Delete > No | [confirm_delete_no.png](confirm_delete_no.png) |
| `confirm_delete_yes` | `CONFIRM_DELETE` | Idle > Menu > Messages > Example message 1 > Options > Delete > Yes | [confirm_delete_yes.png](confirm_delete_yes.png) |
| `popup_message` | `POPUP_MESSAGE` | Idle > New message popup | [popup_message.png](popup_message.png) |
| `mark_read_yes` | `MARK_READ` | Idle > New message popup > Mark as read > Yes | [mark_read_yes.png](mark_read_yes.png) |
| `mark_read_no` | `MARK_READ` | Idle > New message popup > Mark as read > No | [mark_read_no.png](mark_read_no.png) |
| `settings_00_rics` | `SETTINGS` | Idle > Menu > Settings > RICs | [settings_00_rics.png](settings_00_rics.png) |
| `settings_01_wifi` | `SETTINGS` | Idle > Menu > Settings > WiFi | [settings_01_wifi.png](settings_01_wifi.png) |
| `settings_02_message_order` | `SETTINGS` | Idle > Menu > Settings > Message order | [settings_02_message_order.png](settings_02_message_order.png) |
| `settings_03_debug_log` | `SETTINGS` | Idle > Menu > Settings > Debug log | [settings_03_debug_log.png](settings_03_debug_log.png) |
| `settings_04_backlight` | `SETTINGS` | Idle > Menu > Settings > Backlight | [settings_04_backlight.png](settings_04_backlight.png) |
| `settings_05_lcd_sleep` | `SETTINGS` | Idle > Menu > Settings > LCD sleep | [settings_05_lcd_sleep.png](settings_05_lcd_sleep.png) |
| `settings_06_scroll_speed` | `SETTINGS` | Idle > Menu > Settings > Scroll speed | [settings_06_scroll_speed.png](settings_06_scroll_speed.png) |
| `settings_07_erase_messages` | `SETTINGS` | Idle > Menu > Settings > Erase messages | [settings_07_erase_messages.png](settings_07_erase_messages.png) |
| `settings_08_factory_reset` | `SETTINGS` | Idle > Menu > Settings > Factory reset | [settings_08_factory_reset.png](settings_08_factory_reset.png) |
| `settings_09_about` | `SETTINGS` | Idle > Menu > Settings > About | [settings_09_about.png](settings_09_about.png) |
| `settings_10_back` | `SETTINGS` | Idle > Menu > Settings > Back | [settings_10_back.png](settings_10_back.png) |
| `settings_01_wifi_changed` | `SETTINGS` | Idle > Menu > Settings > WiFi > Changed | [settings_01_wifi_changed.png](settings_01_wifi_changed.png) |
| `settings_02_message_order_changed` | `SETTINGS` | Idle > Menu > Settings > Message order > Changed | [settings_02_message_order_changed.png](settings_02_message_order_changed.png) |
| `settings_03_debug_log_changed` | `SETTINGS` | Idle > Menu > Settings > Debug log > Changed | [settings_03_debug_log_changed.png](settings_03_debug_log_changed.png) |
| `settings_04_backlight_changed` | `SETTINGS` | Idle > Menu > Settings > Backlight > Changed | [settings_04_backlight_changed.png](settings_04_backlight_changed.png) |
| `settings_05_lcd_sleep_changed` | `SETTINGS` | Idle > Menu > Settings > LCD sleep > Changed | [settings_05_lcd_sleep_changed.png](settings_05_lcd_sleep_changed.png) |
| `settings_06_scroll_speed_changed` | `SETTINGS` | Idle > Menu > Settings > Scroll speed > Changed | [settings_06_scroll_speed_changed.png](settings_06_scroll_speed_changed.png) |
| `settings_mode_auto` | `SETTINGS` | Idle > Menu > Settings > WiFi > Auto | [settings_mode_auto.png](settings_mode_auto.png) |
| `settings_mode_wifi_rf` | `SETTINGS` | Idle > Menu > Settings > WiFi > WiFi+RF | [settings_mode_wifi_rf.png](settings_mode_wifi_rf.png) |
| `settings_mode_wifi_only` | `SETTINGS` | Idle > Menu > Settings > WiFi > WiFi only | [settings_mode_wifi_only.png](settings_mode_wifi_only.png) |
| `settings_mode_rf_only` | `SETTINGS` | Idle > Menu > Settings > WiFi > RF only | [settings_mode_rf_only.png](settings_mode_rf_only.png) |
| `settings_scroll_fastest` | `SETTINGS` | Idle > Menu > Settings > Scroll speed > Fastest | [settings_scroll_fastest.png](settings_scroll_fastest.png) |
| `settings_scroll_slow` | `SETTINGS` | Idle > Menu > Settings > Scroll speed > Slow | [settings_scroll_slow.png](settings_scroll_slow.png) |
| `settings_scroll_normal` | `SETTINGS` | Idle > Menu > Settings > Scroll speed > Normal | [settings_scroll_normal.png](settings_scroll_normal.png) |
| `settings_scroll_fast` | `SETTINGS` | Idle > Menu > Settings > Scroll speed > Fast | [settings_scroll_fast.png](settings_scroll_fast.png) |
| `confirm_erase_no` | `CONFIRM_ERASE` | Idle > Menu > Settings > Erase messages > No | [confirm_erase_no.png](confirm_erase_no.png) |
| `confirm_erase_yes` | `CONFIRM_ERASE` | Idle > Menu > Settings > Erase messages > Yes | [confirm_erase_yes.png](confirm_erase_yes.png) |
| `confirm_factory_no` | `CONFIRM_FACTORY` | Idle > Menu > Settings > Factory reset > No | [confirm_factory_no.png](confirm_factory_no.png) |
| `confirm_factory_yes` | `CONFIRM_FACTORY` | Idle > Menu > Settings > Factory reset > Yes | [confirm_factory_yes.png](confirm_factory_yes.png) |
| `rics_empty` | `SET_RICS` | Idle > Menu > Settings > RICs > Empty | [rics_empty.png](rics_empty.png) |
| `rics_00` | `SET_RICS` | Idle > Menu > Settings > RICs > Example RIC 1 | [rics_00.png](rics_00.png) |
| `rics_01` | `SET_RICS` | Idle > Menu > Settings > RICs > Example RIC 2 | [rics_01.png](rics_01.png) |
| `rics_02` | `SET_RICS` | Idle > Menu > Settings > RICs > Example RIC 3 | [rics_02.png](rics_02.png) |
| `rics_03` | `SET_RICS` | Idle > Menu > Settings > RICs > Example RIC 4 | [rics_03.png](rics_03.png) |
| `rics_04` | `SET_RICS` | Idle > Menu > Settings > RICs > Example RIC 5 | [rics_04.png](rics_04.png) |
| `rics_05` | `SET_RICS` | Idle > Menu > Settings > RICs > Back | [rics_05.png](rics_05.png) |
