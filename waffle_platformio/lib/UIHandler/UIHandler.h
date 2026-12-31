/*
 * UIHandler.h
 */

#ifndef UIHANDLER_H
#define UIHANDLER_H

#include "esp_log.h"
#include "u8g2.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

#define UI_MESSAGE_MAX 256
#define UI_MSG_LIST_SIZE 256
#define UI_CALLSIGN_MAX 32
#define UI_IDLE_STATUS_MAX 200
#define UI_NETWORK_NAME_MAX 80
#define UI_TICKER_WRAP_SPACING 3
#define UI_LAST_MESSAGE_SUFFIX_MAX 96
#define UI_LAST_MESSAGE_COMBINED_MAX (UI_MESSAGE_MAX + UI_LAST_MESSAGE_SUFFIX_MAX + 1)
#define UI_LAST_MESSAGE_TICKER_MAX \
    ((UI_LAST_MESSAGE_COMBINED_MAX - 1) * 2 + UI_TICKER_WRAP_SPACING + 1)

typedef enum {
    UI_STATE_IDLE,            // Default: identity ticker, time, RSSI, unread indicator
    UI_STATE_MENU,            // Root menu: Messages / Settings / Network / About
    UI_STATE_MESSAGES,        // Scrollable message list
    UI_STATE_MESSAGE_DETAIL,  // Single message full text
    UI_STATE_MESSAGE_OPTIONS, // Mark read / Delete / Back
    UI_STATE_MARK_READ,       // "Mark as read?" yes/no
    UI_STATE_CONFIRM_DELETE,  // "Delete message?" yes/no
    UI_STATE_SETTINGS,        // Settings menu list
    UI_STATE_SET_CALLSIGN,    // Callsign character editor
    UI_STATE_SET_RICS,        // RIC list (toggle enabled)
    UI_STATE_CONFIRM_ERASE,   // "Erase all messages?" yes/no
    UI_STATE_CONFIRM_FACTORY, // "Factory reset?" yes/no
    UI_STATE_NETWORK,         // RF/WiFi status and repeater name
    UI_STATE_ABOUT,           // About / info screen
    UI_STATE_POPUP_MESSAGE,   // New message notification popup
} UIState;

typedef enum {
    UI_BTN_NONE,
    UI_BTN_UP,
    UI_BTN_OK,
    UI_BTN_DOWN,
} UIButton;

// Configured transport mode. Values intentionally match RadioHandoffMode.
typedef enum {
    UI_WIFI_RF_MODE_AUTO = 0,
    UI_WIFI_RF_MODE_WIFI_RF,
    UI_WIFI_RF_MODE_WIFI_ONLY,
    UI_WIFI_RF_MODE_RF_ONLY,
    UI_WIFI_RF_MODE_COUNT,
} UIWifiRfMode;

typedef enum {
    UI_SCROLL_SPEED_SLOW = 0,
    UI_SCROLL_SPEED_NORMAL,
    UI_SCROLL_SPEED_FAST,
    UI_SCROLL_SPEED_FASTEST,
    UI_SCROLL_SPEED_COUNT,
} UIScrollSpeed;

#define UI_SCROLL_SPEED_DEFAULT UI_SCROLL_SPEED_FAST

// Pending actions from UI (returned by getPendingAction)
#define UI_ACTION_NONE         0
#define UI_ACTION_MARK_READ    1
#define UI_ACTION_MARK_UNREAD  2
#define UI_ACTION_DELETE_MSG   3
#define UI_ACTION_ERASE_ALL    4
#define UI_ACTION_FACTORY_RESET 5
#define UI_ACTION_CALLSIGN_CHANGED 6
#define UI_ACTION_RIC_TOGGLED  7
#define UI_ACTION_WIFI_RF_MODE_CHANGED 8
#define UI_ACTION_MSG_ORDER_TOGGLED 9
#define UI_ACTION_DEBUG_VERBOSE_CHANGED 10
#define UI_ACTION_BACKLIGHT_TIME_CHANGED 11
#define UI_ACTION_DISPLAY_SLEEP_TIME_CHANGED 12
#define UI_ACTION_SCROLL_SPEED_CHANGED 13

// Message summary for list display
typedef struct {
    bool valid;
    bool isRead;
    int address;
    int rssi;
    long timestamp;
    char comment[32];
    char preview[64];  // first line of message text
} UIMessageSummary;

// RIC summary for settings display
typedef struct {
    bool valid;
    int address;
    bool enabled;
    char comment[32];
} UIRicSummary;

class UIHandler {
public:
    UIHandler(int pin_sda, int pin_scl);
    UIHandler(int pin_mosi, int pin_sck, int pin_cs, int pin_dc, int pin_reset, int pin_backlight);
    ~UIHandler();
    int init(char *callsign, const char *tag, const char *code_rev, esp_log_level_t log_level);
    int sleep();
    int wake();
    int redraw();

    int backlight(bool state);
    int getBacklightState();
    bool isSplashActive();
    int blankScreen();
    int splashScreen(bool holdUntilButton = false);
    int getRedrawFlag();
    void setRSSI(int rssi);
    void setXTIME(bool xtime);
    void displayMessage(const char *message, long timestamp = 0);

    // Unified button handling — returns true if screen changed
    bool handleButton(UIButton btn);

    // New message notification popup
    void showMessagePopup(const char *message, int messageIndex);

    // Message list data (called from main.cpp)
    void setMessageCount(int count);
    void setMessageStoreGeneration(uint32_t generation);
    void setMessageSummary(int index, bool isRead, int address, int rssi,
                           const char *comment, const char *preview, long timestamp = 0);
    void setLastMessagePreview(const char *preview, int address = -1,
                               const char *ricName = nullptr, int rssi = -1,
                               long timestamp = 0);
    void setUnreadCount(int count);
    void setMsgNewestFirst(bool newestFirst);
    bool getMsgNewestFirst();
    void setDebugVerbose(int mode);
    int getDebugVerbose();
    void setBacklightSleepTime(int seconds);
    int getBacklightSleepTime();
    void setDisplaySleepTime(int seconds);
    int getDisplaySleepTime();
    void setScrollSpeed(UIScrollSpeed speed);
    UIScrollSpeed getScrollSpeed();

    // RSSI override for message detail view (shows stored msg RSSI instead of live)
    void setMessageRSSI(int rssi);
    void clearMessageRSSI();

    // RIC data for settings (called from main.cpp)
    void setRicCount(int count);
    void setRicSummary(int index, int address, bool enabled, const char *comment);
    bool getRicEnabled(int index);

    // WiFi state for status icon (called from main.cpp)
    void setWifiState(int state);  // 0=off, 1=scanning, 2=connecting, 3=fetching, 4=error, 5=ntfy
    void setWifiEnabled(bool enabled);
    bool getWifiEnabled();
    void setWifiRfMode(UIWifiRfMode mode);
    UIWifiRfMode getWifiRfMode();
    void setWifiRSSI(int rssi);

    // Identity and repeater status for the idle ticker and Network screen.
    void setNetworkStatus(const char *callsign, const char *pagerName,
                          const char *repeaterName, int syncRic);

    // Callsign editing result
    const char *getEditedCallsign();

    // Pending action from UI (mark read, delete, etc.) — polled by main.cpp
    // Returns action type, sets *msgIndex if applicable, clears pending
    int getPendingAction(int *msgIndex, uint32_t *actionGeneration = nullptr);
    // Cancel a popup whose stored-message generation is no longer current.
    void cancelMessagePopup();

    // Get current state (for main.cpp to know when popup is active)
    UIState getState();
    bool isMessageDetailAutoScrollEnabled();
    bool isLastMessageTickerActive();

    // Return to idle screen (called on idle timeout)
    void goIdle();

    // Framebuffer access for screen mirroring (WebSerial)
    uint8_t *getFramebuffer();
    size_t getFramebufferSize();

    bool sleepFlag = false;

private:
    class DisplayLock {
    public:
        explicit DisplayLock(SemaphoreHandle_t mutex) : _mutex(mutex) {
            if (_mutex != nullptr) xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
        }
        ~DisplayLock() {
            if (_mutex != nullptr) xSemaphoreGiveRecursive(_mutex);
        }
    private:
        SemaphoreHandle_t _mutex;
    };

    SemaphoreHandle_t _displayMutex = nullptr;
    int _PIN_SDA       = -1;
    int _PIN_SCL       = -1;
    int _PIN_MOSI      = -1;
    int _PIN_SCK       = -1;
    int _PIN_CS        = -1;
    int _PIN_DC        = -1;
    int _PIN_RESET     = -1;
    int _PIN_BACKLIGHT = -1;
    char *_callsign    = nullptr;
    u8g2_t u8g2;
    const char *TAG_UI       = "UI";
    esp_log_level_t _LOG_LEVEL = ESP_LOG_INFO;
    const char *_code_rev    = "";
    int _redrawFlag = 0;
    bool _gotXTIME           = false;
    bool _BACKLIGHT_STATE    = true;
    int _rssi                = -180;
    int _messageRSSI         = -999; // sentinel: no override
    int _wifiRSSI            = -180;

    // State machine
    bool _splashActive = false;
    UIState _state = UI_STATE_IDLE;
    UIState _prevState = UI_STATE_IDLE;

    // Root menu
    int _menuSelected = 0;
    int _menuScrollOffset = 0;
    UIState _aboutReturnState = UI_STATE_MENU;

    // Message list
    int _msgCount = 0;
    int _msgSelected = 0;
    int _msgScrollOffset = 0;
    int _unreadCount = 0;
    UIMessageSummary _messages[UI_MSG_LIST_SIZE];
    char _currentMessage[UI_MESSAGE_MAX];
    long _currentMessageTimestamp = 0;
    int _msgDetailScroll = 0;
    int _msgDetailTotalLines = 0;
    bool _msgDetailBackSelected = false;
    bool _msgDetailAutoScrollPaused = false;
    int64_t _msgDetailLastScrollMs = 0;
    bool _msgNewestFirst = true;
    bool _hasLastMessage = false;
    char _lastMessagePreview[UI_LAST_MESSAGE_COMBINED_MAX] = {};
    char _lastMessageTicker[UI_LAST_MESSAGE_TICKER_MAX] = {};
    int _lastMessageCycleLength = 0;
    int _lastMessageScrollOffset = 0;
    int64_t _lastMessageLastScrollMs = 0;

    // Popup message (notification)
    char _popupMessage[UI_MESSAGE_MAX];
    int _popupMsgIndex = -1;
    int _popupScrollOffset = 0;
    int _popupTotalLines = 0;
    int64_t _popupLastScrollMs = 0;

    // Settings
    int _settingsSelected = 0;
    int _settingsScrollOffset = 0;
    int _debugVerbose = 1;
    int _backlightSleepTime = DEFAULT_BACKLIGHT_SLEEP_TIME;
    int _displaySleepTime = DEFAULT_DISPLAY_SLEEP_TIME;
    UIScrollSpeed _scrollSpeed = UI_SCROLL_SPEED_DEFAULT;
    int _ricCount = 0;
    int _ricSelected = 0;
    int _ricScrollOffset = 0;
    UIRicSummary _rics[32];

    // WiFi state
    int _wifiState = 0;       // 0=off, 1=scanning, 2=connecting, 3=fetching, 4=error, 5=ntfy
    bool _wifiEnabled = false;  // Live runtime request for the status icon
    UIWifiRfMode _wifiRfMode = UI_WIFI_RF_MODE_RF_ONLY;

    // Identity and repeater-name tickers. Long text is duplicated with three
    // spaces between copies so the clipped viewport wraps without a blank frame.
    char _idleStatus[UI_IDLE_STATUS_MAX] = "N0CALL";
    int _idleStatusCycleLength = 0;
    int _idleStatusScrollOffset = 0;
    int64_t _idleStatusLastScrollMs = 0;
    char _networkName[UI_NETWORK_NAME_MAX] = "Name: Unknown";
    int _networkNameCycleLength = 0;
    int _networkNameScrollOffset = 0;
    int64_t _networkNameLastScrollMs = 0;
    int _repeaterSyncRic = 8;

    // Callsign editor
    char _editCallsign[UI_CALLSIGN_MAX];
    int _editCharPos = 0;

    // Confirmation dialog result
    bool _confirmYes = true;

    // Pending action after confirmation (UI_ACTION_* constants)
    int _pendingAction = UI_ACTION_NONE;
    int _pendingMsgIndex = -1;
    uint32_t _messageStoreGeneration = 0;
    uint32_t _pendingActionGeneration = 0;
    void setPendingAction(int action, int msgIndex);

    // Drawing helpers
    void drawRSSIbars(u8g2_t *_u8g2, u8g2_uint_t x, u8g2_uint_t y, int rssi);
    void createMenuBar(u8g2_t *_u8g2, const char *title);
    void drawScrollbar(u8g2_t *_u8g2, int selectedIndex, int totalItems, int visibleItems);
    void drawState();

    // State draw functions
    void drawIdle();
    void drawMenu();
    void drawMessages();
    int messageDetailLine(int wantedLine, char *output, size_t outputSize);
    void drawMessageDetail();
    void drawMessageOptions();
    void drawMarkRead();
    void drawConfirmDelete();
    void drawSettings();
    void drawSetCallsign();
    void drawSetRics();
    void drawConfirmErase();
    void drawConfirmFactory();
    void drawNetwork();
    void drawAbout();
    void drawPopupMessage();

    // State button handlers
    void btnIdle(UIButton btn);
    void btnMenu(UIButton btn);
    void btnMessages(UIButton btn);
    void btnMessageDetail(UIButton btn);
    void btnMessageOptions(UIButton btn);
    void btnMarkRead(UIButton btn);
    void btnConfirmDelete(UIButton btn);
    void btnSettings(UIButton btn);
    void btnSetCallsign(UIButton btn);
    void btnSetRics(UIButton btn);
    void btnConfirmErase(UIButton btn);
    void btnConfirmFactory(UIButton btn);
    void btnNetwork(UIButton btn);
    void btnAbout(UIButton btn);
    void btnPopupMessage(UIButton btn);
};

#endif
