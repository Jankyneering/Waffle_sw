/*
 * UIHandler.cpp
 */

#include "u8g2_esp32_hal.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "UIHandler.h"
#include "graphics.h"

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define LINE_HEIGHT 15
#define FONT_HEIGHT 13
#define MESSAGE_TEXT_COLS 21
#define MESSAGE_VISIBLE_LINES 3
#define MESSAGE_SCROLL_INTERVAL_MS 3000
#define LAST_MESSAGE_SCROLL_INTERVAL_MS 200
#define IDLE_STATUS_COLS 7
#define IDLE_STATUS_CLIP_WIDTH (IDLE_STATUS_COLS * 6)
#define IDLE_STATUS_SCROLL_INTERVAL_MS 300
#define NETWORK_NAME_COLS 21
#define NETWORK_NAME_SCROLL_INTERVAL_MS 200
#define TICKER_WRAP_SPACING UI_TICKER_WRAP_SPACING

static void buildTicker(char *output, size_t outputSize, const char *base,
                        int columns, int *cycleLength);

// Settings menu items
static const char *SETTINGS_ITEMS[] = {
    "RICs",
    "WiFi",
    "Message order",
    "Debug log",
    "Backlight",
    "LCD sleep",
    "Scroll speed",
    "Erase messages",
    "Factory reset",
    "About",
    "Back",
};
#define SETTINGS_COUNT 11

static const char *wifiRfModeLabel(UIWifiRfMode mode) {
    switch (mode) {
        case UI_WIFI_RF_MODE_AUTO:     return "Auto";
        case UI_WIFI_RF_MODE_WIFI_RF:  return "WiFi+RF";
        case UI_WIFI_RF_MODE_WIFI_ONLY: return "WiFi only";
        case UI_WIFI_RF_MODE_RF_ONLY:
        default:                       return "RF only";
    }
}

static const char *scrollSpeedLabel(UIScrollSpeed speed) {
    switch (speed) {
        case UI_SCROLL_SPEED_SLOW:    return "Slow";
        case UI_SCROLL_SPEED_NORMAL:  return "Normal";
        case UI_SCROLL_SPEED_FASTEST: return "Fastest";
        case UI_SCROLL_SPEED_FAST:
        default:                      return "Fast";
    }
}

static int scaledScrollInterval(int baseMs, UIScrollSpeed speed) {
    switch (speed) {
        case UI_SCROLL_SPEED_SLOW:    return baseMs * 2;
        case UI_SCROLL_SPEED_NORMAL:  return baseMs * 3 / 2;
        case UI_SCROLL_SPEED_FASTEST: return baseMs / 2;
        case UI_SCROLL_SPEED_FAST:
        default:                      return baseMs;
    }
}

// Message options menu items
static const char *MSG_OPTIONS[] = {
    "Mark as read",
    "Mark as unread",
    "Delete",
    "Back",
};
#define MSG_OPTIONS_COUNT 4

UIHandler::UIHandler(int pin_sda, int pin_scl) {
    _displayMutex = xSemaphoreCreateRecursiveMutex();
    _PIN_SDA = pin_sda;
    _PIN_SCL = pin_scl;
}

UIHandler::UIHandler(int pin_mosi, int pin_sck, int pin_cs, int pin_dc, int pin_reset, int pin_backlight) {
    _displayMutex = xSemaphoreCreateRecursiveMutex();
    _PIN_MOSI      = pin_mosi;
    _PIN_SCK       = pin_sck;
    _PIN_CS        = pin_cs;
    _PIN_DC        = pin_dc;
    _PIN_RESET     = pin_reset;
    _PIN_BACKLIGHT = pin_backlight;
}

UIHandler::~UIHandler() {
    ESP_LOGI(TAG_UI, "Destroying UIHandler");
    if (_displayMutex != nullptr) vSemaphoreDelete(_displayMutex);
}

int UIHandler::init(char *callsign, const char *tag, const char *code_rev, esp_log_level_t log_level) {
    DisplayLock lock(_displayMutex);
    _callsign  = callsign;
    TAG_UI     = tag;
    _LOG_LEVEL = log_level;
    _code_rev  = code_rev;
    esp_log_level_set(TAG_UI, _LOG_LEVEL);
    ESP_LOGI(TAG_UI, "Initializing UIHandler");
    u8g2_esp32_hal_t u8g2_esp32_hal = U8G2_ESP32_HAL_DEFAULT;

#ifdef SSD1306
    u8g2_esp32_hal.bus.i2c.sda = (gpio_num_t)_PIN_SDA;
    u8g2_esp32_hal.bus.i2c.scl = (gpio_num_t)_PIN_SCL;
    u8g2_esp32_hal_init(u8g2_esp32_hal);
    u8g2_Setup_ssd1306_i2c_128x64_noname_f(
        &u8g2, U8G2_R0,
        u8g2_esp32_i2c_byte_cb,
        u8g2_esp32_gpio_and_delay_cb);
    u8x8_SetI2CAddress(&u8g2.u8x8, 0x3c);
#endif

#ifdef ST7567
    u8g2_esp32_hal.bus.spi.clk  = (gpio_num_t)_PIN_SCK;
    u8g2_esp32_hal.bus.spi.cs   = (gpio_num_t)_PIN_CS;
    u8g2_esp32_hal.bus.spi.mosi = (gpio_num_t)_PIN_MOSI;
    u8g2_esp32_hal.dc           = (gpio_num_t)_PIN_DC;
    u8g2_esp32_hal.reset        = (gpio_num_t)_PIN_RESET;
    u8g2_esp32_hal_init(u8g2_esp32_hal);
    u8g2_Setup_st7567_enh_dg128064i_f(
        &u8g2, U8G2_R0,
        u8g2_esp32_spi_byte_cb,
        u8g2_esp32_gpio_and_delay_cb);

    gpio_set_direction((gpio_num_t)_PIN_BACKLIGHT, GPIO_MODE_OUTPUT);
#endif

    ESP_LOGI(TAG_UI, "u8g2_InitDisplay");
    u8g2_InitDisplay(&u8g2);

#ifdef ST7567
    u8g2_SetFlipMode(&u8g2, 1);
    u8g2_SetContrast(&u8g2, 200);
#endif

    // Initialize callsign editor buffer
    strncpy(_editCallsign, callsign, UI_CALLSIGN_MAX - 1);
    _editCallsign[UI_CALLSIGN_MAX - 1] = 0;

    UIHandler::wake();
    return 0;
}

int UIHandler::sleep() {
    DisplayLock lock(_displayMutex);
    ESP_LOGI(TAG_UI, "Putting display to sleep");
    sleepFlag = true;
    u8g2_SetPowerSave(&u8g2, 1);
#ifdef ST7567
    backlight(0);
#endif
    return 0;
}

int UIHandler::wake() {
    DisplayLock lock(_displayMutex);
    ESP_LOGI(TAG_UI, "Waking display");
    sleepFlag = false;
    u8g2_SetPowerSave(&u8g2, 0);
#ifdef ST7567
    backlight(1);
#endif
    return 0;
}

int UIHandler::backlight(bool state) {
#ifdef ST7567
    _BACKLIGHT_STATE = state;
    gpio_set_level((gpio_num_t)_PIN_BACKLIGHT, state);
#elif defined(SSD1306)
    ESP_LOGW(TAG_UI, "No backlight on SSD1306 display");
#endif
    return 0;
}

int UIHandler::getBacklightState() {
    return _BACKLIGHT_STATE;
}

bool UIHandler::isSplashActive() {
    DisplayLock lock(_displayMutex);
    return _splashActive;
}

int UIHandler::redraw() {
    DisplayLock lock(_displayMutex);
    if (_splashActive) return 0;
    drawState();
    return 0;
}

int UIHandler::blankScreen() {
    DisplayLock lock(_displayMutex);
    u8g2_ClearBuffer(&u8g2);
    u8g2_SendBuffer(&u8g2);
    return 0;
}

int UIHandler::splashScreen(bool holdUntilButton) {
    DisplayLock lock(_displayMutex);
    if (holdUntilButton) {
        _splashActive = true;
        _redrawFlag = 0;
    }
    ESP_LOGI(TAG_UI, "Displaying splash screen");
    u8g2_ClearBuffer(&u8g2);

#ifdef RELEASE
    u8g2_DrawBitmap(&u8g2, 0, 0, 8, 54, waffle_logo);
#elif defined(DEBUG)
    u8g2_DrawBitmap(&u8g2, 0, 0, 8, 54, wednesday_logo);
#endif

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 72, 12, "Waffle");
    u8g2_DrawStr(&u8g2, 72, 24, "POCSAG");
    u8g2_DrawStr(&u8g2, 72, 40, _callsign);

    char resetReason[32];
    esp_reset_reason_t reset_reason = esp_reset_reason();
    switch (reset_reason) {
    case ESP_RST_UNKNOWN:    strcpy(resetReason, "Unknown"); break;
    case ESP_RST_POWERON:    strcpy(resetReason, "Power on"); break;
    case ESP_RST_EXT:        strcpy(resetReason, "External"); break;
    case ESP_RST_SW:         strcpy(resetReason, "Software"); break;
    case ESP_RST_PANIC:      strcpy(resetReason, "Panic"); break;
    case ESP_RST_INT_WDT:    strcpy(resetReason, "Int Watchdog"); break;
    case ESP_RST_TASK_WDT:   strcpy(resetReason, "Task Watchdog"); break;
    case ESP_RST_WDT:        strcpy(resetReason, "Watchdog"); break;
    case ESP_RST_DEEPSLEEP:  strcpy(resetReason, "Deep sleep"); break;
    case ESP_RST_BROWNOUT:   strcpy(resetReason, "Brownout"); break;
    case ESP_RST_SDIO:       strcpy(resetReason, "SDIO"); break;
    case ESP_RST_JTAG:       strcpy(resetReason, "JTAG"); break;
    case ESP_RST_USB:        strcpy(resetReason, "USB"); break;
    case ESP_RST_EFUSE:      strcpy(resetReason, "EFUSE"); break;
    case ESP_RST_PWR_GLITCH: strcpy(resetReason, "Power glitch"); break;
    case ESP_RST_CPU_LOCKUP: strcpy(resetReason, "CPU lockup"); break;
    default:                 strcpy(resetReason, "Unknown"); break;
    }

    u8g2_DrawStr(&u8g2, 72, 52, resetReason);

    // Code revision cenetered at bottom of screen
    int codeRevWidth = u8g2_GetStrWidth(&u8g2, _code_rev);
    int codeRevX = (SCREEN_WIDTH - codeRevWidth) / 2;
    u8g2_DrawStr(&u8g2, codeRevX, 64, _code_rev);
    u8g2_SendBuffer(&u8g2);
    return 0;
}

void UIHandler::setRSSI(int rssi) {
    _rssi = rssi;
    _redrawFlag++;
}

void UIHandler::setMessageRSSI(int rssi) {
    _messageRSSI = rssi;
    _redrawFlag++;
}

void UIHandler::clearMessageRSSI() {
    _messageRSSI = -999;
    _redrawFlag++;
}

void UIHandler::setXTIME(bool xtime) {
    _gotXTIME = xtime;
    _redrawFlag++;
}

void UIHandler::displayMessage(const char *message, long timestamp) {
    strncpy(_currentMessage, message, UI_MESSAGE_MAX - 1);
    _currentMessage[UI_MESSAGE_MAX - 1] = '\0';
    _currentMessageTimestamp = timestamp;
    _msgDetailScroll = 0;
    _msgDetailBackSelected = false;
    _msgDetailAutoScrollPaused = false;
    _msgDetailLastScrollMs = esp_timer_get_time() / 1000;
    _redrawFlag++;
}

void UIHandler::setLastMessagePreview(const char *preview, int address,
                                      const char *ricName, int rssi, long timestamp) {
    _hasLastMessage = preview != nullptr;
    if (_hasLastMessage) {
        // Preserve the original preview limit so the metadata suffix always has
        // its own reserved space in the combined buffer.
        strncpy(_lastMessagePreview, preview, UI_MESSAGE_MAX - 1);
        _lastMessagePreview[UI_MESSAGE_MAX - 1] = 0;

        if (address >= 0) {
            char addressText[16];
            const char *displayName = ricName;
            if (displayName == nullptr || displayName[0] == 0) {
                snprintf(addressText, sizeof(addressText), "%d", address);
                displayName = addressText;
            }

            char timestampText[32];
            bool timestampFormatted = false;
            if (timestamp > 0) {
                time_t rawTimestamp = static_cast<time_t>(timestamp);
                struct tm timeInfo = {};
                timestampFormatted = localtime_r(&rawTimestamp, &timeInfo) != nullptr &&
                    strftime(timestampText, sizeof(timestampText), "%Y-%m-%d %H:%M",
                             &timeInfo) > 0;
            }
            if (!timestampFormatted) {
                snprintf(timestampText, sizeof(timestampText), "Time unknown");
            }

            char rssiText[32];
            if (rssi == -1) {
                snprintf(rssiText, sizeof(rssiText), "RSSI unknown");
            } else {
                snprintf(rssiText, sizeof(rssiText), "%d dBm", rssi);
            }

            const size_t previewLength = strlen(_lastMessagePreview);
            snprintf(_lastMessagePreview + previewLength,
                     sizeof(_lastMessagePreview) - previewLength,
                     " - %s - %s %s", displayName, timestampText, rssiText);
        }

        // Sanitize after adding metadata so newlines in any component cannot
        // break the single-line ticker.
        for (size_t i = 0; _lastMessagePreview[i] != 0; i++) {
            if (_lastMessagePreview[i] == '\r' || _lastMessagePreview[i] == '\n') {
                _lastMessagePreview[i] = ' ';
            }
        }
    } else {
        _lastMessagePreview[0] = 0;
    }
    buildTicker(_lastMessageTicker, sizeof(_lastMessageTicker), _lastMessagePreview,
                MESSAGE_TEXT_COLS, &_lastMessageCycleLength);
    _lastMessageScrollOffset = 0;
    _lastMessageLastScrollMs = esp_timer_get_time() / 1000;
    _redrawFlag++;
}

void UIHandler::showMessagePopup(const char *message, int messageIndex) {
    strncpy(_popupMessage, message, UI_MESSAGE_MAX - 1);
    _popupMessage[UI_MESSAGE_MAX - 1] = '\0';
    _popupMsgIndex = messageIndex;
    _prevState = _state;
    _state = UI_STATE_POPUP_MESSAGE;
    _msgDetailScroll = 0;
    _popupScrollOffset = 0;
    _popupTotalLines = 0;
    _popupLastScrollMs = esp_timer_get_time() / 1000;
    _redrawFlag++;
}

void UIHandler::setMessageCount(int count) {
    bool backSelected = _msgSelected == _msgCount;
    _msgCount = count;
    if (backSelected) {
        _msgSelected = count;
    } else if (_msgSelected >= count) {
        _msgSelected = count > 0 ? count - 1 : 0;
    }
}

void UIHandler::setMessageStoreGeneration(uint32_t generation) {
    DisplayLock lock(_displayMutex);
    if (_messageStoreGeneration == generation) return;
    _messageStoreGeneration = generation;
    _pendingAction = UI_ACTION_NONE;
    _pendingMsgIndex = -1;
    _pendingActionGeneration = generation;
    switch (_state) {
    case UI_STATE_POPUP_MESSAGE:
    case UI_STATE_MARK_READ:
        _state = UI_STATE_IDLE;
        break;
    case UI_STATE_MESSAGE_DETAIL:
    case UI_STATE_MESSAGE_OPTIONS:
    case UI_STATE_CONFIRM_DELETE:
        _state = UI_STATE_MESSAGES;
        break;
    default:
        break;
    }
    _redrawFlag++;
}

void UIHandler::setMessageSummary(int index, bool isRead, int address, int rssi,
                                   const char *comment, const char *preview, long timestamp) {
    if (index < 0 || index >= UI_MSG_LIST_SIZE) return;
    _messages[index].valid = true;
    _messages[index].isRead = isRead;
    _messages[index].address = address;
    _messages[index].rssi = rssi;
    _messages[index].timestamp = timestamp;
    strncpy(_messages[index].comment, comment, 31);
    _messages[index].comment[31] = 0;
    strncpy(_messages[index].preview, preview, 63);
    _messages[index].preview[63] = 0;
}

void UIHandler::setUnreadCount(int count) {
    _unreadCount = count;
    _redrawFlag++;
}

void UIHandler::setMsgNewestFirst(bool newestFirst) {
    if (_msgNewestFirst != newestFirst) {
        _msgSelected = 0;
        _msgScrollOffset = 0;
    }
    _msgNewestFirst = newestFirst;
    _redrawFlag++;
}

bool UIHandler::getMsgNewestFirst() {
    return _msgNewestFirst;
}

void UIHandler::setDebugVerbose(int mode) {
    _debugVerbose = mode >= 0 && mode <= 2 ? mode : 1;
    _redrawFlag++;
}

int UIHandler::getDebugVerbose() {
    return _debugVerbose;
}

void UIHandler::setBacklightSleepTime(int seconds) {
    _backlightSleepTime = seconds;
    _redrawFlag++;
}

int UIHandler::getBacklightSleepTime() {
    return _backlightSleepTime;
}

void UIHandler::setDisplaySleepTime(int seconds) {
    _displaySleepTime = seconds;
    _redrawFlag++;
}

int UIHandler::getDisplaySleepTime() {
    return _displaySleepTime;
}

void UIHandler::setScrollSpeed(UIScrollSpeed speed) {
    DisplayLock lock(_displayMutex);
    switch (speed) {
        case UI_SCROLL_SPEED_SLOW:
        case UI_SCROLL_SPEED_NORMAL:
        case UI_SCROLL_SPEED_FAST:
        case UI_SCROLL_SPEED_FASTEST:
            break;
        default:
            speed = UI_SCROLL_SPEED_DEFAULT;
            break;
    }
    if (_scrollSpeed != speed) {
        _scrollSpeed = speed;
        _redrawFlag++;
    }
}

UIScrollSpeed UIHandler::getScrollSpeed() {
    DisplayLock lock(_displayMutex);
    return _scrollSpeed;
}

void UIHandler::setRicCount(int count) {
    if (count < 0) count = 0;
    if (count > 32) count = 32;
    bool backSelected = _ricSelected == _ricCount;
    _ricCount = count;
    if (backSelected) {
        _ricSelected = count;
    } else if (_ricSelected >= _ricCount) {
        _ricSelected = _ricCount > 0 ? _ricCount - 1 : 0;
    }
    if (_ricScrollOffset > _ricCount) _ricScrollOffset = _ricCount > 0 ? _ricCount - 1 : 0;
}

void UIHandler::setRicSummary(int index, int address, bool enabled, const char *comment) {
    if (index < 0 || index >= 32) return;
    _rics[index].valid = true;
    _rics[index].address = address;
    _rics[index].enabled = enabled;
    strncpy(_rics[index].comment, comment, 31);
    _rics[index].comment[31] = 0;
}

bool UIHandler::getRicEnabled(int index) {
    if (index < 0 || index >= 32 || index >= _ricCount) return false;
    return _rics[index].enabled;
}

void UIHandler::setWifiState(int state) {
    _wifiState = state;
}

void UIHandler::setWifiEnabled(bool enabled) {
    _wifiEnabled = enabled;
}

bool UIHandler::getWifiEnabled() {
    return _wifiEnabled;
}

void UIHandler::setWifiRfMode(UIWifiRfMode mode) {
    DisplayLock lock(_displayMutex);
    switch (mode) {
        case UI_WIFI_RF_MODE_AUTO:
        case UI_WIFI_RF_MODE_WIFI_RF:
        case UI_WIFI_RF_MODE_WIFI_ONLY:
        case UI_WIFI_RF_MODE_RF_ONLY:
            break;
        default:
            mode = UI_WIFI_RF_MODE_RF_ONLY;
            break;
    }
    if (_wifiRfMode != mode) {
        _wifiRfMode = mode;
        _redrawFlag++;
    }
}

UIWifiRfMode UIHandler::getWifiRfMode() {
    DisplayLock lock(_displayMutex);
    return _wifiRfMode;
}

void UIHandler::setWifiRSSI(int rssi) {
    if (_wifiRSSI == rssi) return;
    _wifiRSSI = rssi;
    _redrawFlag++;
}

static void copyStatusText(char *output, size_t outputSize, const char *input) {
    if (outputSize == 0) return;
    if (input == nullptr) {
        output[0] = 0;
        return;
    }
    size_t length = 0;
    while (input[length] != 0 && length < outputSize - 1) {
        unsigned char c = static_cast<unsigned char>(input[length]);
        output[length] = (c < 0x20) ? ' ' : (c > 0x7e ? '?' : static_cast<char>(c));
        length++;
    }
    while (length > 0 && output[length - 1] == ' ') length--;
    output[length] = 0;
}

static void buildTicker(char *output, size_t outputSize, const char *base,
                        int columns, int *cycleLength) {
    size_t length = strlen(base);
    if (length > static_cast<size_t>(columns)) {
        // Three spaces separate the end and the next copy during the wrap.
        snprintf(output, outputSize, "%s   %s", base, base);
        *cycleLength = static_cast<int>(length) + TICKER_WRAP_SPACING;
    } else {
        snprintf(output, outputSize, "%s", base);
        *cycleLength = 0;
    }
}

void UIHandler::setNetworkStatus(const char *callsign, const char *pagerName,
                                 const char *repeaterName, int syncRic) {
    char callsignText[UI_CALLSIGN_MAX];
    char pagerText[UI_CALLSIGN_MAX];
    char repeaterText[UI_CALLSIGN_MAX];
    copyStatusText(callsignText, sizeof(callsignText), callsign);
    copyStatusText(pagerText, sizeof(pagerText), pagerName);
    copyStatusText(repeaterText, sizeof(repeaterText), repeaterName);

    // At most 31 bytes per component, two hyphens, and a NUL.
    char idleBase[96] = {};
    strcpy(idleBase, callsignText);
    if (pagerText[0] != 0) {
        if (idleBase[0] != 0) strcat(idleBase, "-");
        strcat(idleBase, pagerText);
    }
    if (repeaterText[0] != 0) {
        if (idleBase[0] != 0) strcat(idleBase, "-");
        strcat(idleBase, repeaterText);
    }

    char networkBase[38];
    if (repeaterText[0] == 0) {
        strcpy(networkBase, "Name: Unknown");
    } else {
        snprintf(networkBase, sizeof(networkBase), "Name: %s", repeaterText);
    }

    char idle[UI_IDLE_STATUS_MAX];
    char network[UI_NETWORK_NAME_MAX];
    int idleCycleLength;
    int networkCycleLength;
    buildTicker(idle, sizeof(idle), idleBase, IDLE_STATUS_COLS, &idleCycleLength);
    buildTicker(network, sizeof(network), networkBase, NETWORK_NAME_COLS, &networkCycleLength);

    DisplayLock lock(_displayMutex);
    if (strcmp(_idleStatus, idle) == 0 && strcmp(_networkName, network) == 0 &&
        _repeaterSyncRic == syncRic) {
        return;
    }
    strncpy(_idleStatus, idle, sizeof(_idleStatus) - 1);
    _idleStatus[sizeof(_idleStatus) - 1] = 0;
    strncpy(_networkName, network, sizeof(_networkName) - 1);
    _networkName[sizeof(_networkName) - 1] = 0;
    _idleStatusCycleLength = idleCycleLength;
    _networkNameCycleLength = networkCycleLength;
    _repeaterSyncRic = syncRic;
    _idleStatusScrollOffset = 0;
    _networkNameScrollOffset = 0;
    int64_t nowMs = esp_timer_get_time() / 1000;
    _idleStatusLastScrollMs = nowMs;
    _networkNameLastScrollMs = nowMs;
    _redrawFlag++;
}

const char *UIHandler::getEditedCallsign() {
    return _editCallsign;
}

void UIHandler::setPendingAction(int action, int msgIndex) {
    DisplayLock lock(_displayMutex);
    _pendingAction = action;
    _pendingMsgIndex = msgIndex;
    _pendingActionGeneration = _messageStoreGeneration;
}

int UIHandler::getPendingAction(int *msgIndex, uint32_t *actionGeneration) {
    DisplayLock lock(_displayMutex);
    int action = _pendingAction;
    if (msgIndex != nullptr) *msgIndex = _pendingMsgIndex;
    if (actionGeneration != nullptr) *actionGeneration = _pendingActionGeneration;
    _pendingAction = UI_ACTION_NONE;
    _pendingMsgIndex = -1;
    _pendingActionGeneration = _messageStoreGeneration;
    return action;
}

void UIHandler::cancelMessagePopup() {
    DisplayLock lock(_displayMutex);
    if (_state != UI_STATE_POPUP_MESSAGE && _state != UI_STATE_MARK_READ) return;
    _state = UI_STATE_IDLE;
    _pendingAction = UI_ACTION_NONE;
    _pendingMsgIndex = -1;
    _pendingActionGeneration = _messageStoreGeneration;
    _redrawFlag++;
}

UIState UIHandler::getState() {
    return _state;
}

bool UIHandler::isMessageDetailAutoScrollEnabled() {
    return _state == UI_STATE_MESSAGE_DETAIL && !_msgDetailAutoScrollPaused;
}

bool UIHandler::isLastMessageTickerActive() {
    return _state == UI_STATE_IDLE && _hasLastMessage && _lastMessageCycleLength > 0;
}

void UIHandler::goIdle() {
    if (_state != UI_STATE_IDLE && _state != UI_STATE_POPUP_MESSAGE) {
        clearMessageRSSI();
        _state = UI_STATE_IDLE;
        _redrawFlag++;
    }
}

void UIHandler::drawRSSIbars(u8g2_t *u8g2, u8g2_uint_t x, u8g2_uint_t y, int rssi) {
    int bars = 0;
    if (rssi > -102) bars = 4;
    else if (rssi > -126) bars = 3;
    else if (rssi > -150) bars = 2;
    else if (rssi > -174) bars = 1;

    for (int i = 0; i < 4; i++) {
        int barHeight = 2 + i * 2;
        int barY      = y + 8 - barHeight;
        if (bars > 0){
            if (i < bars) {
                u8g2_DrawBox(u8g2, x + i * 4, barY, 3, barHeight);
            } else {
                u8g2_DrawFrame(u8g2, x + i * 4, barY, 3, barHeight);
            }
        } else {
            u8g2_DrawFrame(u8g2, x + i * 4, y + 8, 3, 1);
        }
    }

}

void UIHandler::createMenuBar(u8g2_t *u8g2, const char *title) {
    u8g2_DrawLine(u8g2, 0, 14, 127, 14);
    // WiFi status icon (x=84, 8px wide)
    if (_wifiEnabled) {
        if (_wifiState == 4) {
            // Error state
            u8g2_DrawBitmap(u8g2, 84, 3, 1, 8, wifi_error);
        } else if (_wifiRSSI != -180) {
            const unsigned char *icon = wifi_icon;
            if (_wifiRSSI <= -80) icon = wifi_icon_weak;
            else if (_wifiRSSI <= -70) icon = wifi_icon_medium;
            u8g2_DrawBitmap(u8g2, 84, 3, 1, 8, icon);
        } else if ((_wifiState >= 1 && _wifiState <= 3) || _wifiState == 5) {
            // Active: scanning/connecting/fetching/ntfy — draw filled
            u8g2_DrawBitmap(u8g2, 84, 3, 1, 8, wifi_icon);
        } else {
            // Enabled but idle — draw outline only
            u8g2_DrawFrame(u8g2, 85, 4, 6, 6);
        }
    }
    // Envelope icon: driven solely by unread count (source of truth).
    // _newMessage was redundant — set on arrival but never cleared.
    if (_unreadCount > 0) {
        u8g2_DrawBitmap(u8g2, 94, 2, 2, 7, envelope);
    }
    // Use message RSSI override when viewing a stored message, else live RSSI
    int displayRSSI = (_messageRSSI != -999) ? _messageRSSI : _rssi;
    if (displayRSSI != -1) drawRSSIbars(u8g2, 110, 1, displayRSSI);

    if (_gotXTIME && _state == UI_STATE_IDLE) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct tm *tm = localtime(&tv.tv_sec);
        char timeString[6];
        snprintf(timeString, sizeof(timeString), "%02d:%02d", tm->tm_hour, tm->tm_min);
        u8g2_SetFont(u8g2, u8g2_font_6x13_mf);
        u8g2_DrawStr(u8g2, 50, 10, timeString);
    }
    u8g2_SetFont(u8g2, u8g2_font_6x13_mf);
    if (_state == UI_STATE_IDLE) {
        u8g2_SetClipWindow(u8g2, 0, 0, IDLE_STATUS_CLIP_WIDTH - 1, 14);
        u8g2_DrawStr(u8g2, -_idleStatusScrollOffset * 6, 10, _idleStatus);
        u8g2_SetMaxClipWindow(u8g2);
    } else {
        u8g2_DrawStr(u8g2, 0, 10, title);
    }
}

void UIHandler::drawScrollbar(u8g2_t *u8g2, int selectedIndex,
                              int totalItems, int visibleItems) {
    constexpr int trackX = 125;
    constexpr int trackY = 17;
    constexpr int trackWidth = 2;
    constexpr int trackHeight = 46;
    constexpr int minimumThumbHeight = 4;

    if (totalItems <= 0 || visibleItems <= 0) return;
    if (selectedIndex < 0) selectedIndex = 0;
    if (selectedIndex >= totalItems) selectedIndex = totalItems - 1;
    if (visibleItems > totalItems) visibleItems = totalItems;
    if (totalItems <= visibleItems) return;

    int thumbHeight = static_cast<int>(
        (static_cast<int64_t>(trackHeight) * visibleItems) / totalItems);
    if (thumbHeight < minimumThumbHeight) thumbHeight = minimumThumbHeight;
    if (thumbHeight > trackHeight) thumbHeight = trackHeight;

    const int travel = trackHeight - thumbHeight;
    const int thumbY = trackY + static_cast<int>(
        (static_cast<int64_t>(travel) * selectedIndex) / (totalItems - 1));

    // A one-pixel track remains visible beside the two-pixel thumb.
    u8g2_DrawVLine(u8g2, trackX + trackWidth - 1, trackY, trackHeight);
    u8g2_DrawBox(u8g2, trackX, thumbY, trackWidth, thumbHeight);
}

// ============================================================
// State dispatch
// ============================================================

void UIHandler::drawState() {
    u8g2_ClearBuffer(&u8g2);
    switch (_state) {
    case UI_STATE_IDLE:            drawIdle(); break;
    case UI_STATE_MENU:            drawMenu(); break;
    case UI_STATE_MESSAGES:        drawMessages(); break;
    case UI_STATE_MESSAGE_DETAIL:  drawMessageDetail(); break;
    case UI_STATE_MESSAGE_OPTIONS: drawMessageOptions(); break;
    case UI_STATE_MARK_READ:       drawMarkRead(); break;
    case UI_STATE_CONFIRM_DELETE:  drawConfirmDelete(); break;
    case UI_STATE_SETTINGS:        drawSettings(); break;
    case UI_STATE_SET_CALLSIGN:    drawSetCallsign(); break;
    case UI_STATE_SET_RICS:        drawSetRics(); break;
    case UI_STATE_CONFIRM_ERASE:   drawConfirmErase(); break;
    case UI_STATE_CONFIRM_FACTORY: drawConfirmFactory(); break;
    case UI_STATE_NETWORK:         drawNetwork(); break;
    case UI_STATE_ABOUT:           drawAbout(); break;
    case UI_STATE_POPUP_MESSAGE:   drawPopupMessage(); break;
    }
    u8g2_SendBuffer(&u8g2);
}

bool UIHandler::handleButton(UIButton btn) {
    DisplayLock lock(_displayMutex);
    if (_splashActive) {
        if (btn == UI_BTN_NONE) return false;
        _splashActive = false;
        _redrawFlag++;
        return true;
    }
    bool handled = true;
    switch (_state) {
    case UI_STATE_IDLE:            btnIdle(btn); break;
    case UI_STATE_MENU:            btnMenu(btn); break;
    case UI_STATE_MESSAGES:        btnMessages(btn); break;
    case UI_STATE_MESSAGE_DETAIL:  btnMessageDetail(btn); break;
    case UI_STATE_MESSAGE_OPTIONS: btnMessageOptions(btn); break;
    case UI_STATE_MARK_READ:       btnMarkRead(btn); break;
    case UI_STATE_CONFIRM_DELETE:  btnConfirmDelete(btn); break;
    case UI_STATE_SETTINGS:        btnSettings(btn); break;
    case UI_STATE_SET_CALLSIGN:    btnSetCallsign(btn); break;
    case UI_STATE_SET_RICS:        btnSetRics(btn); break;
    case UI_STATE_CONFIRM_ERASE:   btnConfirmErase(btn); break;
    case UI_STATE_CONFIRM_FACTORY: btnConfirmFactory(btn); break;
    case UI_STATE_NETWORK:         btnNetwork(btn); break;
    case UI_STATE_ABOUT:           btnAbout(btn); break;
    case UI_STATE_POPUP_MESSAGE:   btnPopupMessage(btn); break;
    default: handled = false; break;
    }
    if (handled) _redrawFlag++;
    return handled;
}

// ============================================================
// IDLE state (default screen)
// ============================================================

void UIHandler::drawIdle() {
    createMenuBar(&u8g2, _callsign);

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);

    // Unread count / status line
    char status[32];
    if (_unreadCount > 0) {
        snprintf(status, sizeof(status), "%d unread", _unreadCount);
    } else {
        snprintf(status, sizeof(status), "No new messages");
    }
    u8g2_DrawStr(&u8g2, 0, 26, status);

    // Last message preview
    if (_hasLastMessage) {
        u8g2_DrawStr(&u8g2, 0, 40, "Last:");
        u8g2_SetClipWindow(&u8g2, 0, 40, MESSAGE_TEXT_COLS * 6 - 1, 63);
        u8g2_DrawStr(&u8g2, -_lastMessageScrollOffset * 6, 52, _lastMessageTicker);
        u8g2_SetMaxClipWindow(&u8g2);
    }
}

void UIHandler::btnIdle(UIButton btn) {
    // UP/DOWN do nothing on idle — only OK opens the menu
    if (btn == UI_BTN_OK) {
        _state = UI_STATE_MENU;
        _menuSelected = 0;
        _menuScrollOffset = 0;
    }
}

// ============================================================
// MENU state (root menu)
// ============================================================

static const char *MENU_ITEMS[] = {
    "Messages",
    "Settings",
    "Network",
    "About",
    "Back",
};
#define MENU_COUNT 5

void UIHandler::drawMenu() {
    createMenuBar(&u8g2, "Menu");

    const int visibleLines = 3;
    if (_menuSelected < _menuScrollOffset) _menuScrollOffset = _menuSelected;
    if (_menuSelected >= _menuScrollOffset + visibleLines) {
        _menuScrollOffset = _menuSelected - visibleLines + 1;
    }

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    for (int i = 0; i < visibleLines && (_menuScrollOffset + i) < MENU_COUNT; i++) {
        int idx = _menuScrollOffset + i;
        int y = 28 + i * LINE_HEIGHT;
        if (idx == _menuSelected) {
            u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
            u8g2_DrawStr(&u8g2, 4, y, MENU_ITEMS[idx]);
            u8g2_SetDrawColor(&u8g2, 1);
        } else {
            u8g2_DrawStr(&u8g2, 4, y, MENU_ITEMS[idx]);
        }
    }

    drawScrollbar(&u8g2, _menuSelected, MENU_COUNT, visibleLines);
}

void UIHandler::btnMenu(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
        _menuSelected = _menuSelected > 0 ? _menuSelected - 1 : MENU_COUNT - 1;
        break;
    case UI_BTN_DOWN:
        _menuSelected = _menuSelected < MENU_COUNT - 1 ? _menuSelected + 1 : 0;
        break;
    case UI_BTN_OK:
        switch (_menuSelected) {
        case 0: // Messages
            _state = UI_STATE_MESSAGES;
            _msgSelected = 0;
            _msgScrollOffset = 0;
            break;
        case 1: // Settings
            _state = UI_STATE_SETTINGS;
            _settingsSelected = 0;
            _settingsScrollOffset = 0;
            break;
        case 2: // Network
            _state = UI_STATE_NETWORK;
            break;
        case 3: // About
            _aboutReturnState = UI_STATE_MENU;
            _state = UI_STATE_ABOUT;
            break;
        case 4: // Back
            _state = UI_STATE_IDLE;
            break;
        }
        break;
    default:
        break;
    }
}

// ============================================================
// MESSAGES state (list)
// ============================================================

void UIHandler::drawMessages() {
    ESP_LOGW(TAG_UI, "drawMessages: _msgCount=%d _msgSelected=%d _msgScrollOffset=%d",
             _msgCount, _msgSelected, _msgScrollOffset);
    createMenuBar(&u8g2, "Messages");

    if (_msgCount == 0) {
        u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
        u8g2_DrawStr(&u8g2, 0, 28, "No messages");
        if (_msgSelected == 0) {
            u8g2_DrawBox(&u8g2, 0, 31, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
            u8g2_DrawStr(&u8g2, 4, 43, "Back");
            u8g2_SetDrawColor(&u8g2, 1);
        } else {
            u8g2_DrawStr(&u8g2, 4, 43, "Back");
        }
        return;
    }

    // Adjust scroll to keep selection visible
    const int visibleLines = 3;
    if (_msgSelected < _msgScrollOffset) _msgScrollOffset = _msgSelected;
    if (_msgSelected >= _msgScrollOffset + visibleLines) {
        _msgScrollOffset = _msgSelected - visibleLines + 1;
    }

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    for (int i = 0; i < visibleLines && (_msgScrollOffset + i) <= _msgCount; i++) {
        int idx = _msgScrollOffset + i;
        int y = 28 + i * LINE_HEIGHT;

        if (idx == _msgCount) {
            if (idx == _msgSelected) {
                u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
                u8g2_SetDrawColor(&u8g2, 0);
                u8g2_DrawStr(&u8g2, 10, y, "Back");
                u8g2_SetDrawColor(&u8g2, 1);
            } else {
                u8g2_DrawStr(&u8g2, 10, y, "Back");
            }
            continue;
        }

        if (idx == _msgSelected) {
            u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
        }

        // Read/unread indicator
        if (!_messages[idx].isRead) {
            u8g2_DrawBox(&u8g2, 2, y - 6, 4, 4);
        }

        // Comment or address (shorter to make room for RSSI)
        char label[24];
        if (_messages[idx].comment[0] != 0) {
            snprintf(label, sizeof(label), "%.12s", _messages[idx].comment);
        } else if (_messages[idx].address == -1) {
            snprintf(label, sizeof(label), "_");
        } else {
            snprintf(label, sizeof(label), "%d", _messages[idx].address);
        }
        u8g2_DrawStr(&u8g2, 10, y, label);

        // RSSI value on the right side
        if (_messages[idx].rssi != -1) {
            char rssiStr[8];
            snprintf(rssiStr, sizeof(rssiStr), "%d", _messages[idx].rssi);
            int rssiWidth = strlen(rssiStr) * 6;
            u8g2_DrawStr(&u8g2, 106 - rssiWidth, y, rssiStr);
        }

        if (idx == _msgSelected) {
            u8g2_SetDrawColor(&u8g2, 1);
        }
    }

    // Include Back in both the item count and selected-row thumb position.
    drawScrollbar(&u8g2, _msgSelected, _msgCount + 1, visibleLines);
}

void UIHandler::btnMessages(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
        _msgSelected = _msgSelected > 0 ? _msgSelected - 1 : _msgCount;
        break;
    case UI_BTN_DOWN:
        _msgSelected = _msgSelected < _msgCount ? _msgSelected + 1 : 0;
        break;
    case UI_BTN_OK:
        if (_msgSelected == _msgCount) {
            _state = UI_STATE_MENU;
        } else if (_msgCount > 0 && _messages[_msgSelected].valid) {
            // Load full message text for detail view
            // main.cpp will populate _currentMessage via displayMessage()
            _state = UI_STATE_MESSAGE_DETAIL;
            _msgDetailScroll = 0;
            _msgDetailBackSelected = false;
            // Show this message's RSSI in the top bar
            setMessageRSSI(_messages[_msgSelected].rssi);
            // Signal main.cpp to load the full message
            setPendingAction(100, _msgSelected); // Special: load message text
        }
        break;
    default:
        break;
    }
}

// ============================================================
// MESSAGE_DETAIL state
// ============================================================

static int messageTextLine(const char *message, int wantedLine, char *output, size_t outputSize) {
    int line = 0;
    const char *cursor = message;

    while (true) {
        const char *end = cursor;
        const char *lastSpace = nullptr;
        int lineLen = 0;
        while (*end != 0 && *end != '\n' && *end != '\r' && lineLen < MESSAGE_TEXT_COLS) {
            if (*end == ' ' || *end == '\t') lastSpace = end;
            end++;
            lineLen++;
        }

        const char *lineEnd = end;
        const char *next = end;
        bool wrapped = *end != 0 && *end != '\n' && *end != '\r';
        if (wrapped && lastSpace != nullptr) {
            lineEnd = lastSpace;
            next = lastSpace + 1;
        }

        if (line == wantedLine && output != nullptr && outputSize > 0) {
            size_t copyLen = (size_t)(lineEnd - cursor);
            if (copyLen >= outputSize) copyLen = outputSize - 1;
            memcpy(output, cursor, copyLen);
            output[copyLen] = 0;
        }
        line++;

        if (*end == 0) break;
        if (*end == '\n' || *end == '\r') {
            char separator = *end;
            next = end + 1;
            if (separator == '\r' && *next == '\n') next++;
        }
        while (*next == ' ' || *next == '\t') next++;
        cursor = next;
    }
    return line;
}

int UIHandler::messageDetailLine(int wantedLine, char *output, size_t outputSize) {
    return messageTextLine(_currentMessage, wantedLine, output, outputSize);
}

void UIHandler::drawMessageDetail() {
    int idx = _msgSelected;
    char title[32];
    if (_messages[idx].comment[0] != 0) {
        snprintf(title, sizeof(title), "%.20s", _messages[idx].comment);
    } else {
        snprintf(title, sizeof(title), "RIC %d", _messages[idx].address);
    }
    createMenuBar(&u8g2, title);

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    char lineBuf[32];
    int textLines = messageDetailLine(-1, lineBuf, sizeof(lineBuf));
    _msgDetailTotalLines = textLines + 2;

    const int visibleLines = MESSAGE_VISIBLE_LINES;
    int maxScroll = _msgDetailTotalLines > visibleLines
                        ? _msgDetailTotalLines - visibleLines
                        : 0;
    if (_msgDetailBackSelected) _msgDetailScroll = maxScroll;
    if (_msgDetailScroll > maxScroll) _msgDetailScroll = maxScroll;
    if (_msgDetailScroll < 0) _msgDetailScroll = 0;

    for (int row = 0; row < visibleLines; row++) {
        int lineIndex = _msgDetailScroll + row;
        if (lineIndex >= _msgDetailTotalLines) break;
        int y = 28 + row * LINE_HEIGHT;

        if (lineIndex < textLines) {
            messageDetailLine(lineIndex, lineBuf, sizeof(lineBuf));
            u8g2_DrawStr(&u8g2, 0, y, lineBuf);
        } else if (lineIndex == textLines) {
            if (_currentMessageTimestamp > 0) {
                time_t timestamp = (time_t)_currentMessageTimestamp;
                struct tm timeInfo = {};
                localtime_r(&timestamp, &timeInfo);
                strftime(lineBuf, sizeof(lineBuf), "%Y-%m-%d %H:%M", &timeInfo);
            } else {
                snprintf(lineBuf, sizeof(lineBuf), "Time unknown");
            }
            u8g2_DrawStr(&u8g2, 0, y, lineBuf);
        } else {
            if (_msgDetailBackSelected) {
                u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
                u8g2_SetDrawColor(&u8g2, 0);
                u8g2_DrawStr(&u8g2, 10, y, "Back");
                u8g2_SetDrawColor(&u8g2, 1);
            } else {
                u8g2_DrawStr(&u8g2, 10, y, "Back");
            }
        }
    }

    if (_msgDetailScroll > 0) {
        u8g2_DrawBitmap(&u8g2, 118, 20, 1, 8, arrow_up);
    }
    if (_msgDetailScroll < maxScroll) {
        u8g2_DrawBitmap(&u8g2, 118, 50, 1, 8, arrow_down);
    }
}

void UIHandler::btnMessageDetail(UIButton btn) {
    if (btn == UI_BTN_UP || btn == UI_BTN_DOWN) {
        _msgDetailAutoScrollPaused = true;
        _msgDetailLastScrollMs = esp_timer_get_time() / 1000;
    }
    switch (btn) {
    case UI_BTN_UP:
        if (_msgDetailBackSelected) {
            _msgDetailBackSelected = false;
        } else if (_msgDetailScroll > 0) {
            _msgDetailScroll--;
        } else {
            clearMessageRSSI();
            _state = UI_STATE_MESSAGES;
        }
        break;
    case UI_BTN_DOWN: {
        int maxScroll = _msgDetailTotalLines > MESSAGE_VISIBLE_LINES
                            ? _msgDetailTotalLines - MESSAGE_VISIBLE_LINES
                            : 0;
        if (_msgDetailBackSelected) break;
        if (_msgDetailScroll < maxScroll) {
            _msgDetailScroll++;
        } else {
            _msgDetailBackSelected = true;
        }
        break;
    }
    case UI_BTN_OK:
        if (_msgDetailBackSelected) {
            _msgDetailBackSelected = false;
            clearMessageRSSI();
            _state = UI_STATE_MESSAGES;
        } else {
            _state = UI_STATE_MESSAGE_OPTIONS;
            _settingsSelected = 0;
            _settingsScrollOffset = 0;
        }
        break;
    default:
        break;
    }
}

// ============================================================
// MESSAGE_OPTIONS state
// ============================================================

void UIHandler::drawMessageOptions() {
    createMenuBar(&u8g2, "Options");

    // Scrollable — 3 visible items (4 options total, LINE_HEIGHT=15)
    const int visibleLines = 3;
    if (_settingsSelected < _settingsScrollOffset) _settingsScrollOffset = _settingsSelected;
    if (_settingsSelected >= _settingsScrollOffset + visibleLines) {
        _settingsScrollOffset = _settingsSelected - visibleLines + 1;
    }

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    for (int i = 0; i < visibleLines && (_settingsScrollOffset + i) < MSG_OPTIONS_COUNT; i++) {
        int idx = _settingsScrollOffset + i;
        int y = 28 + i * LINE_HEIGHT;
        if (idx == _settingsSelected) {
            u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
            u8g2_DrawStr(&u8g2, 4, y, MSG_OPTIONS[idx]);
            u8g2_SetDrawColor(&u8g2, 1);
        } else {
            u8g2_DrawStr(&u8g2, 4, y, MSG_OPTIONS[idx]);
        }
    }

    drawScrollbar(&u8g2, _settingsSelected, MSG_OPTIONS_COUNT, visibleLines);
}

void UIHandler::btnMessageOptions(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
        _settingsSelected = _settingsSelected > 0 ? _settingsSelected - 1 : MSG_OPTIONS_COUNT - 1;
        break;
    case UI_BTN_DOWN:
        _settingsSelected = _settingsSelected < MSG_OPTIONS_COUNT - 1 ? _settingsSelected + 1 : 0;
        break;
    case UI_BTN_OK:
        switch (_settingsSelected) {
        case 0: // Mark as read
            clearMessageRSSI();
            setPendingAction(UI_ACTION_MARK_READ, _msgSelected);
            _state = UI_STATE_MESSAGES;
            break;
        case 1: // Mark as unread
            clearMessageRSSI();
            setPendingAction(UI_ACTION_MARK_UNREAD, _msgSelected);
            _state = UI_STATE_MESSAGES;
            break;
        case 2: // Delete
            _state = UI_STATE_CONFIRM_DELETE;
            _confirmYes = false;
            break;
        case 3: // Back
            _state = UI_STATE_MESSAGE_DETAIL;
            break;
        }
        break;
    default:
        break;
    }
}

// ============================================================
// MARK_READ state (popup confirmation)
// ============================================================

void UIHandler::drawMarkRead() {
    createMenuBar(&u8g2, "New Message");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 30, "Mark as read?");

    // Yes/No buttons
    int y = 48;
    if (_confirmYes) {
        u8g2_DrawBox(&u8g2, 20, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_SetDrawColor(&u8g2, 1);
        u8g2_DrawStr(&u8g2, 80, y, "No");
    } else {
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_DrawBox(&u8g2, 70, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 80, y, "No");
        u8g2_SetDrawColor(&u8g2, 1);
    }
}

void UIHandler::btnMarkRead(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
    case UI_BTN_DOWN:
        _confirmYes = !_confirmYes;
        break;
    case UI_BTN_OK:
        if (_confirmYes) {
            setPendingAction(UI_ACTION_MARK_READ, _msgSelected);
        }
        _state = UI_STATE_IDLE;
        break;
    default:
        break;
    }
}

// ============================================================
// CONFIRM_DELETE state
// ============================================================

void UIHandler::drawConfirmDelete() {
    createMenuBar(&u8g2, "Delete");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 30, "Delete message?");

    int y = 48;
    if (_confirmYes) {
        u8g2_DrawBox(&u8g2, 20, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_SetDrawColor(&u8g2, 1);
        u8g2_DrawStr(&u8g2, 80, y, "No");
    } else {
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_DrawBox(&u8g2, 70, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 80, y, "No");
        u8g2_SetDrawColor(&u8g2, 1);
    }
}

void UIHandler::btnConfirmDelete(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
    case UI_BTN_DOWN:
        _confirmYes = !_confirmYes;
        break;
    case UI_BTN_OK:
        clearMessageRSSI();
        if (_confirmYes) {
            setPendingAction(UI_ACTION_DELETE_MSG, _msgSelected);
        }
        _state = UI_STATE_MESSAGES;
        break;
    default:
        break;
    }
}

// ============================================================
// SETTINGS state
// ============================================================

void UIHandler::drawSettings() {
    createMenuBar(&u8g2, "Settings");

    // Scrollable list — 3 visible items max (LINE_HEIGHT=15, screen is 64px)
    const int visibleLines = 3;
    if (_settingsSelected < _settingsScrollOffset) _settingsScrollOffset = _settingsSelected;
    if (_settingsSelected >= _settingsScrollOffset + visibleLines) {
        _settingsScrollOffset = _settingsSelected - visibleLines + 1;
    }

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    for (int i = 0; i < visibleLines && (_settingsScrollOffset + i) < SETTINGS_COUNT; i++) {
        int idx = _settingsScrollOffset + i;
        int y = 28 + i * LINE_HEIGHT;

        // Build display string (the mode row shows the configured transport mode)
        char itemBuf[32];
        if (idx == 1) {
            snprintf(itemBuf, sizeof(itemBuf), "Mode: %s", wifiRfModeLabel(_wifiRfMode));
        } else if (idx == 2) {
            snprintf(itemBuf, sizeof(itemBuf), "Order: %s", _msgNewestFirst ? "Newest" : "Oldest");
        } else if (idx == 3) {
            const char *mode = _debugVerbose == 0 ? "Off" : (_debugVerbose == 1 ? "RIC" : "Message");
            snprintf(itemBuf, sizeof(itemBuf), "Debug: %s", mode);
        } else if (idx == 4) {
            snprintf(itemBuf, sizeof(itemBuf), "Backlight: %ds", _backlightSleepTime);
        } else if (idx == 5) {
            if (_displaySleepTime == 0) {
                snprintf(itemBuf, sizeof(itemBuf), "LCD sleep: Never");
            } else {
                snprintf(itemBuf, sizeof(itemBuf), "LCD sleep: %ds", _displaySleepTime);
            }
        } else if (idx == 6) {
            snprintf(itemBuf, sizeof(itemBuf), "Scroll: %s", scrollSpeedLabel(_scrollSpeed));
        } else {
            snprintf(itemBuf, sizeof(itemBuf), "%s", SETTINGS_ITEMS[idx]);
        }

        if (idx == _settingsSelected) {
            u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
            u8g2_DrawStr(&u8g2, 4, y, itemBuf);
            u8g2_SetDrawColor(&u8g2, 1);
        } else {
            u8g2_DrawStr(&u8g2, 4, y, itemBuf);
        }
    }

    drawScrollbar(&u8g2, _settingsSelected, SETTINGS_COUNT, visibleLines);
}

void UIHandler::btnSettings(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
        _settingsSelected = _settingsSelected > 0 ? _settingsSelected - 1 : SETTINGS_COUNT - 1;
        break;
    case UI_BTN_DOWN:
        _settingsSelected = _settingsSelected < SETTINGS_COUNT - 1 ? _settingsSelected + 1 : 0;
        break;
    case UI_BTN_OK:
        switch (_settingsSelected) {
        case 0: // RICs
            _state = UI_STATE_SET_RICS;
            _ricSelected = 0;
            _ricScrollOffset = 0;
            break;
        case 1: // Cycle Auto -> WiFi+RF -> WiFi only -> RF only
            _wifiRfMode = static_cast<UIWifiRfMode>(
                (_wifiRfMode + 1) % UI_WIFI_RF_MODE_COUNT);
            setPendingAction(UI_ACTION_WIFI_RF_MODE_CHANGED, -1);
            break;
        case 2:
            setMsgNewestFirst(!_msgNewestFirst);
            setPendingAction(UI_ACTION_MSG_ORDER_TOGGLED, -1);
            break;
        case 3:
            setDebugVerbose((_debugVerbose + 1) % 3);
            setPendingAction(UI_ACTION_DEBUG_VERBOSE_CHANGED, -1);
            break;
        case 4:
            setBacklightSleepTime(_backlightSleepTime >= 120 ? 10 : _backlightSleepTime + 10);
            setPendingAction(UI_ACTION_BACKLIGHT_TIME_CHANGED, -1);
            break;
        case 5:
            setDisplaySleepTime(_displaySleepTime == 0 ? 10 : (_displaySleepTime >= 300 ? 0 : _displaySleepTime + 10));
            setPendingAction(UI_ACTION_DISPLAY_SLEEP_TIME_CHANGED, -1);
            break;
        case 6: // Cycle Slow -> Normal -> Fast -> Fastest
            setScrollSpeed(static_cast<UIScrollSpeed>(
                (_scrollSpeed + 1) % UI_SCROLL_SPEED_COUNT));
            setPendingAction(UI_ACTION_SCROLL_SPEED_CHANGED, -1);
            break;
        case 7: // Erase messages
            _state = UI_STATE_CONFIRM_ERASE;
            _confirmYes = false;
            break;
        case 8: // Factory reset
            _state = UI_STATE_CONFIRM_FACTORY;
            _confirmYes = false;
            break;
        case 9: // About
            _aboutReturnState = UI_STATE_SETTINGS;
            _state = UI_STATE_ABOUT;
            break;
        case 10: // Back
            _state = UI_STATE_MENU;
            break;
        }
        break;
    default:
        break;
    }
}

// ============================================================
// SET_CALLSIGN state (removed — edit via web UI only)
// ============================================================

void UIHandler::drawSetCallsign() {
    createMenuBar(&u8g2, "Callsign");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 30, "Edit via web UI");
}

void UIHandler::btnSetCallsign(UIButton btn) {
    if (btn != UI_BTN_NONE) {
        _state = UI_STATE_SETTINGS;
    }
}

// ============================================================
// SET_RICS state
// ============================================================

void UIHandler::drawSetRics() {
    createMenuBar(&u8g2, "RICs");

    if (_ricCount == 0) {
        u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
        u8g2_DrawStr(&u8g2, 0, 28, "No RICs configured");
        if (_ricSelected == 0) {
            u8g2_DrawBox(&u8g2, 0, 31, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
            u8g2_DrawStr(&u8g2, 12, 43, "Back");
            u8g2_SetDrawColor(&u8g2, 1);
        } else {
            u8g2_DrawStr(&u8g2, 12, 43, "Back");
        }
        return;
    }

    // Scrollable list — 3 visible items
    const int visibleLines = 3;
    if (_ricSelected < _ricScrollOffset) _ricScrollOffset = _ricSelected;
    if (_ricSelected >= _ricScrollOffset + visibleLines) {
        _ricScrollOffset = _ricSelected - visibleLines + 1;
    }

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    for (int i = 0; i < visibleLines && (_ricScrollOffset + i) <= _ricCount; i++) {
        int idx = _ricScrollOffset + i;
        int y = 28 + i * LINE_HEIGHT;

        if (idx == _ricCount) {
            if (idx == _ricSelected) {
                u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
                u8g2_SetDrawColor(&u8g2, 0);
                u8g2_DrawStr(&u8g2, 12, y, "Back");
                u8g2_SetDrawColor(&u8g2, 1);
            } else {
                u8g2_DrawStr(&u8g2, 12, y, "Back");
            }
            continue;
        }
        if (idx < 0 || idx >= 32) continue; // bounds check

        if (idx == _ricSelected) {
            u8g2_DrawBox(&u8g2, 0, y - 12, 110, LINE_HEIGHT);
            u8g2_SetDrawColor(&u8g2, 0);
        }

        // Enabled indicator (filled/empty box)
        if (_rics[idx].enabled) {
            u8g2_DrawBox(&u8g2, 2, y - 7, 6, 6);
        } else {
            u8g2_DrawFrame(&u8g2, 2, y - 7, 6, 6);
        }

        // Comment, or RIC ID, or "_" for empty slots
        char label[22];
        if (_rics[idx].comment[0] != 0) {
            snprintf(label, sizeof(label), "%.18s", _rics[idx].comment);
        } else if (_rics[idx].address == -1) {
            snprintf(label, sizeof(label), "_");
        } else {
            snprintf(label, sizeof(label), "%d", _rics[idx].address);
        }
        u8g2_DrawStr(&u8g2, 12, y, label);

        if (idx == _ricSelected) {
            u8g2_SetDrawColor(&u8g2, 1);
        }
    }

    drawScrollbar(&u8g2, _ricSelected, _ricCount + 1, visibleLines);
}

void UIHandler::btnSetRics(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
        _ricSelected = _ricSelected > 0 ? _ricSelected - 1 : _ricCount;
        break;
    case UI_BTN_DOWN:
        _ricSelected = _ricSelected < _ricCount ? _ricSelected + 1 : 0;
        break;
    case UI_BTN_OK:
        if (_ricSelected == _ricCount) {
            _state = UI_STATE_SETTINGS;
            break;
        }
        // Report which RIC was pressed — main.cpp does the actual toggle
        // on rics[] directly, then loadRicSummaries() refreshes our copy.
        // This avoids a fragile round-trip through UIHandler's local state.
        if (_ricSelected >= 0 && _ricSelected < _ricCount && _ricSelected < 32) {
            setPendingAction(UI_ACTION_RIC_TOGGLED, _ricSelected);
        }
        break;
    default:
        break;
    }
}

// ============================================================
// CONFIRM_ERASE state
// ============================================================

void UIHandler::drawConfirmErase() {
    createMenuBar(&u8g2, "Erase");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 26, "Erase ALL");
    u8g2_DrawStr(&u8g2, 0, 38, "messages?");

    int y = 54;
    if (_confirmYes) {
        u8g2_DrawBox(&u8g2, 20, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_SetDrawColor(&u8g2, 1);
        u8g2_DrawStr(&u8g2, 80, y, "No");
    } else {
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_DrawBox(&u8g2, 70, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 80, y, "No");
        u8g2_SetDrawColor(&u8g2, 1);
    }
}

void UIHandler::btnConfirmErase(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
    case UI_BTN_DOWN:
        _confirmYes = !_confirmYes;
        break;
    case UI_BTN_OK:
        if (_confirmYes) {
            setPendingAction(UI_ACTION_ERASE_ALL, -1);
        }
        _state = UI_STATE_SETTINGS;
        break;
    default:
        break;
    }
}

// ============================================================
// CONFIRM_FACTORY state
// ============================================================

void UIHandler::drawConfirmFactory() {
    createMenuBar(&u8g2, "Factory Reset");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 26, "Erase EVERYTHING?");
    u8g2_DrawStr(&u8g2, 0, 38, "Config + msgs");

    int y = 54;
    if (_confirmYes) {
        u8g2_DrawBox(&u8g2, 20, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_SetDrawColor(&u8g2, 1);
        u8g2_DrawStr(&u8g2, 80, y, "No");
    } else {
        u8g2_DrawStr(&u8g2, 30, y, "Yes");
        u8g2_DrawBox(&u8g2, 70, y - 12, 40, LINE_HEIGHT);
        u8g2_SetDrawColor(&u8g2, 0);
        u8g2_DrawStr(&u8g2, 80, y, "No");
        u8g2_SetDrawColor(&u8g2, 1);
    }
}

void UIHandler::btnConfirmFactory(UIButton btn) {
    switch (btn) {
    case UI_BTN_UP:
    case UI_BTN_DOWN:
        _confirmYes = !_confirmYes;
        break;
    case UI_BTN_OK:
        if (_confirmYes) {
            setPendingAction(UI_ACTION_FACTORY_RESET, -1);
        }
        _state = UI_STATE_SETTINGS;
        break;
    default:
        break;
    }
}

// ============================================================
// NETWORK state
// ============================================================

void UIHandler::drawNetwork() {
    createMenuBar(&u8g2, "Network");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);

    char line[64];
    if (!_wifiEnabled) {
        strcpy(line, "WiFi: Off");
    } else if (_wifiRSSI != -180) {
        snprintf(line, sizeof(line), "WiFi: %d dBm", _wifiRSSI);
    } else {
        const char *state = "Idle";
        switch (_wifiState) {
        case 1: state = "Scanning"; break;
        case 2: state = "Connecting"; break;
        case 3: state = "Fetching"; break;
        case 4: state = "Error"; break;
        case 5: state = "Ntfy"; break;
        default: break;
        }
        snprintf(line, sizeof(line), "WiFi: %s", state);
    }
    u8g2_DrawStr(&u8g2, 0, 26, line);

    if (_rssi == -180 || _rssi == -1) {
        snprintf(line, sizeof(line), "RF:--- RIC:%d", _repeaterSyncRic);
    } else {
        snprintf(line, sizeof(line), "RF:%d RIC:%d", _rssi, _repeaterSyncRic);
    }
    u8g2_DrawStr(&u8g2, 0, 40, line);

    u8g2_SetClipWindow(&u8g2, 0, 42, 127, 63);
    u8g2_DrawStr(&u8g2, -_networkNameScrollOffset * 6, 54, _networkName);
    u8g2_SetMaxClipWindow(&u8g2);
}

void UIHandler::btnNetwork(UIButton btn) {
    if (btn == UI_BTN_UP || btn == UI_BTN_OK || btn == UI_BTN_DOWN) {
        _state = UI_STATE_MENU;
    }
}

// ============================================================
// ABOUT state
// ============================================================

void UIHandler::drawAbout() {
    createMenuBar(&u8g2, "About");
    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 26, "Waffle POCSAG");
    u8g2_DrawStr(&u8g2, 0, 38, _code_rev);
    char buf[32];
    snprintf(buf, sizeof(buf), "RICs: %d  Msgs: %d", _ricCount, _msgCount);
    u8g2_DrawStr(&u8g2, 0, 50, buf);
}

void UIHandler::btnAbout(UIButton btn) {
    if (btn == UI_BTN_UP || btn == UI_BTN_OK || btn == UI_BTN_DOWN) {
        _state = _aboutReturnState;
    }
}

// ============================================================
// POPUP_MESSAGE state (notification)
// ============================================================

void UIHandler::drawPopupMessage() {
    createMenuBar(&u8g2, "NEW MESSAGE");

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    char lineBuf[MESSAGE_TEXT_COLS + 1];
    _popupTotalLines = messageTextLine(_popupMessage, -1, nullptr, 0);
    int maxScroll = _popupTotalLines > MESSAGE_VISIBLE_LINES
                        ? _popupTotalLines - MESSAGE_VISIBLE_LINES
                        : 0;
    if (_popupScrollOffset > maxScroll) _popupScrollOffset = maxScroll;
    if (_popupScrollOffset < 0) _popupScrollOffset = 0;

    for (int row = 0; row < MESSAGE_VISIBLE_LINES; row++) {
        int lineIndex = _popupScrollOffset + row;
        if (lineIndex >= _popupTotalLines) break;
        messageTextLine(_popupMessage, lineIndex, lineBuf, sizeof(lineBuf));
        u8g2_DrawStr(&u8g2, 0, 28 + row * LINE_HEIGHT, lineBuf);
    }

    if (_popupScrollOffset > 0) {
        u8g2_DrawBitmap(&u8g2, 118, 20, 1, 8, arrow_up);
    }
    if (_popupScrollOffset < maxScroll) {
        u8g2_DrawBitmap(&u8g2, 118, 50, 1, 8, arrow_down);
    }
}

void UIHandler::btnPopupMessage(UIButton btn) {
    // Any button press dismisses the popup
    if (btn != UI_BTN_NONE) {
        if (_popupMsgIndex >= 0 && _popupMsgIndex < _msgCount) {
            _msgSelected = _popupMsgIndex;
            _state = UI_STATE_MARK_READ;
            _confirmYes = true;
        } else {
            _state = UI_STATE_IDLE;
        }
    }
}

// ============================================================
// Public API
// ============================================================

int UIHandler::getRedrawFlag() {
    int64_t nowMs = esp_timer_get_time() / 1000;
    const int messageScrollIntervalMs =
        scaledScrollInterval(MESSAGE_SCROLL_INTERVAL_MS, _scrollSpeed);
    const int lastMessageScrollIntervalMs =
        scaledScrollInterval(LAST_MESSAGE_SCROLL_INTERVAL_MS, _scrollSpeed);
    const int idleStatusScrollIntervalMs =
        scaledScrollInterval(IDLE_STATUS_SCROLL_INTERVAL_MS, _scrollSpeed);
    const int networkNameScrollIntervalMs =
        scaledScrollInterval(NETWORK_NAME_SCROLL_INTERVAL_MS, _scrollSpeed);

    if (_state == UI_STATE_POPUP_MESSAGE) {
        int maxScroll = _popupTotalLines > MESSAGE_VISIBLE_LINES
                            ? _popupTotalLines - MESSAGE_VISIBLE_LINES
                            : 0;
        if (maxScroll > 0 && nowMs - _popupLastScrollMs >= messageScrollIntervalMs) {
            _popupScrollOffset = _popupScrollOffset >= maxScroll ? 0 : _popupScrollOffset + 1;
            _popupLastScrollMs = nowMs;
            _redrawFlag++;
        }
    } else if (_state == UI_STATE_MESSAGE_DETAIL && !_msgDetailAutoScrollPaused) {
        int maxScroll = _msgDetailTotalLines > MESSAGE_VISIBLE_LINES
                            ? _msgDetailTotalLines - MESSAGE_VISIBLE_LINES
                            : 0;
        if (!_msgDetailBackSelected && maxScroll > 0 &&
            nowMs - _msgDetailLastScrollMs >= messageScrollIntervalMs) {
            _msgDetailScroll = _msgDetailScroll >= maxScroll ? 0 : _msgDetailScroll + 1;
            _msgDetailLastScrollMs = nowMs;
            _redrawFlag++;
        }
    }

    if (_state == UI_STATE_IDLE) {
        if (_idleStatusCycleLength > 0 &&
            nowMs - _idleStatusLastScrollMs >= idleStatusScrollIntervalMs) {
            _idleStatusScrollOffset = (_idleStatusScrollOffset + 1) % _idleStatusCycleLength;
            _idleStatusLastScrollMs = nowMs;
            _redrawFlag++;
        }
        if (_lastMessageCycleLength > 0 &&
            nowMs - _lastMessageLastScrollMs >= lastMessageScrollIntervalMs) {
            _lastMessageScrollOffset =
                (_lastMessageScrollOffset + 1) % _lastMessageCycleLength;
            _lastMessageLastScrollMs = nowMs;
            _redrawFlag++;
        }
    } else if (_state == UI_STATE_NETWORK && _networkNameCycleLength > 0 &&
               nowMs - _networkNameLastScrollMs >= networkNameScrollIntervalMs) {
        _networkNameScrollOffset = (_networkNameScrollOffset + 1) % _networkNameCycleLength;
        _networkNameLastScrollMs = nowMs;
        _redrawFlag++;
    }
    int ret = _redrawFlag;
    _redrawFlag = 0;
    return ret;
}

uint8_t *UIHandler::getFramebuffer() {
    return u8g2_GetBufferPtr(&u8g2);
}

size_t UIHandler::getFramebufferSize() {
    return (size_t)u8g2_GetBufferTileHeight(&u8g2) * u8g2_GetBufferTileWidth(&u8g2) * 8;
}
