#include <cJSON.h>
#include <dirent.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#ifdef S3MINI
#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>
#endif
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <nvs_flash.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "UIHandler.h"
#include "radioHandler.h"
#include "messageStore.h"
#include "repeaterName.h"
#include "radioHandoff.h"

#include "config.h"

extern "C" {
void app_main(void);
}

#define DEBOUNCE_MS 50
#define WDT_TIMEOUT_S 30

static bool ledState = false;

// Inter-task communication flags (volatile: written by radio task, read by UI task)
static volatile bool newRSSI    = false;
static volatile bool gotXTIME   = false;
static volatile bool displayActivityPending = false;
static bool clockValid          = false;
static volatile bool ntpTimeAvailable = false;
static volatile int RSSI        = -180;

#define NOTIFY_VIBRATE 0x01
#define NOTIFY_BUZZER  0x02
#define NOTIFY_FLASH   0x04

#define MESSAGE_NOTIFICATION_SLOTS 8
#define NOTIFICATION_MELODY_MAX_NOTES 64
#define NOTIFICATION_MELODY_MAX_DURATION_MS 5000
#define NOTIFICATION_NOTE_MIN_MS 20
#define NOTIFICATION_NOTE_MAX_MS 2000
#define NOTIFICATION_RINGTONE_MAX 15
#define NOTIFICATION_SWEEP_RINGTONE 5
#define CUSTOM_RINGTONE_FIRST 6
#define CUSTOM_RINGTONE_COUNT 10
#define CUSTOM_RINGTONE_NAME_MAX 32
#define CUSTOM_RINGTONE_FILE_MAX 16384
#define CUSTOM_RINGTONE_FILE "/spiffs/ringtones.json"
#define CUSTOM_RINGTONE_TEMP_FILE "/spiffs/ringtones.json.tmp"
#define CUSTOM_RINGTONE_BACKUP_FILE "/spiffs/ringtones.json.bak"

typedef struct {
    int8_t note;
    uint16_t durationMs;
} NotificationNote;

typedef struct {
    NotificationNote entries[NOTIFICATION_MELODY_MAX_NOTES];
    uint8_t count;
} NotificationMelody;

typedef struct {
    NotificationMelody melody;
    char name[CUSTOM_RINGTONE_NAME_MAX];
} CustomRingtone;

typedef struct {
    char text[512];
    int messageIndex;
    uint8_t mask;
    uint8_t priority;
    uint8_t ringtone;
    uint8_t vibration;
    NotificationMelody melody;
    uint32_t sequence;
    uint32_t storeGeneration;
} MessageNotification;

static SemaphoreHandle_t notificationMutex = NULL;
static MessageNotification notificationSlots[MESSAGE_NOTIFICATION_SLOTS];
static bool notificationSlotUsed[MESSAGE_NOTIFICATION_SLOTS];
static uint32_t notificationSequence = 0;
static uint32_t messageStoreGeneration = 0;
static MessageNotification activeNotification;
static int activePopupPriority = -1;
static SemaphoreHandle_t messageStoreMutex = NULL;
static StaticSemaphore_t messageStoreMutexStorage;

class MessageStoreLock {
public:
    MessageStoreLock() {
        if (messageStoreMutex != NULL) xSemaphoreTakeRecursive(messageStoreMutex, portMAX_DELAY);
    }
    ~MessageStoreLock() {
        if (messageStoreMutex != NULL) xSemaphoreGiveRecursive(messageStoreMutex);
    }
};

// Static buffers (no heap allocation, no leaks)
static char message[256];
static int address = 0;

// Button pending flags (written by ISR, cleared by UI task)
static volatile bool btnUpPending   = false;
static volatile bool btnOkPending   = false;
static volatile bool btnDownPending = false;
static volatile bool displayReady   = false;

// Serial output mutex: allows UI task and radio task to push events
// without interleaving bytes with the serial command task
static SemaphoreHandle_t serialMutex = NULL;

#define MAX_RICS 32
#define POCSAG_MAX_RIC 2097151
#define RIC_COMMENT_MAX 32

// RIC entry: address + notification settings
typedef struct {
    int address;          // -1 = unused slot
    bool enabled;         // store messages from this RIC
    bool notify;          // master notification switch
    bool notifyVibrate;   // vibrate on new message
    bool notifyBuzzer;    // beep on new message
    bool notifyFlash;     // flash screen on new message
    uint8_t priority;
    uint8_t ringtone;
    uint8_t vibration;
    char comment[RIC_COMMENT_MAX];
} RicEntry;

char CALLSIGN[32] = "N0CALL";
char PAGER_NAME[32] = "Waffle";
int XTIME_ADDRESS = 208;
int REPEATER_NAME_SYNC_RIC = 8;
static RepeaterNameState repeaterNameState = {};
static bool networkStatusPending = true;
double TIMEZONE_OFFSET_H = 0;
typedef enum {
    TIME_SOURCE_RIC = 0,
    TIME_SOURCE_WIFI = 1
} TimeSource;
static TimeSource TIME_SOURCE = TIME_SOURCE_RIC;
static bool TIME_RIC_FALLBACK = false;
bool MSG_NEWEST_FIRST = true;
int DEBUG_VERBOSE = RADIO_VERBOSE_RIC;
int BACKLIGHT_SLEEP_TIME = DEFAULT_BACKLIGHT_SLEEP_TIME;
int DISPLAY_SLEEP_TIME = DEFAULT_DISPLAY_SLEEP_TIME;
int SCROLL_SPEED = UI_SCROLL_SPEED_DEFAULT;
double FREQUENCY_MHZ = FREQUENCY;
double OFFSET_MHZ = OFFSET;
RicEntry rics[MAX_RICS];
CustomRingtone customRingtones[CUSTOM_RINGTONE_COUNT];

// === WiFi / DAPNET / ntfy Configuration ===
#define MAX_WIFI_NETWORKS 32
#define WIFI_SSID_MAX 32
#define WIFI_PASS_MAX 64
#define DAPNET_USER_MAX 32
#define DAPNET_PASS_MAX 64
#define NTFY_URL_MAX 256
#define NTFY_USER_MAX 64
#define NTFY_PASS_MAX 128
#define NTFY_TOPIC_MAX 128
#define NTFY_ID_MAX 128
#define NTFY_RESP_MAX 8192

typedef struct {
    char ssid[WIFI_SSID_MAX];
    char password[WIFI_PASS_MAX];
} WiFiNetwork;

volatile bool WIFI_ENABLED = false;  // Runtime WiFi request; Auto changes this without saving flash
static RadioHandoffState handoffState = {
    RADIO_HANDOFF_RF_ONLY, RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC, 0
};
static portMUX_TYPE handoffMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool rfRequested = true;
int WIFI_CHECK_INTERVAL_MIN = 5;  // minutes between DAPNET fetch attempts
char DAPNET_USER[DAPNET_USER_MAX] = "";
char DAPNET_PASS[DAPNET_PASS_MAX] = "";
bool NTFY_ENABLED = false;
char NTFY_URL[NTFY_URL_MAX] = "https://ntfy.sh";
char NTFY_USER[NTFY_USER_MAX] = "";
char NTFY_PASS[NTFY_PASS_MAX] = "";
char NTFY_TOPIC[NTFY_TOPIC_MAX] = "";
int NTFY_POLL_INTERVAL_SEC = 30;
WiFiNetwork wifiNetworks[MAX_WIFI_NETWORKS];

// WiFi runtime state (for status icon and task coordination)
typedef enum {
    WIFI_STATE_OFF = 0,      // WiFi disabled or idle between checks
    WIFI_STATE_SCANNING,     // Scanning for known networks
    WIFI_STATE_CONNECTING,   // Connecting to a known network
    WIFI_STATE_FETCHING,     // Fetching DAPNET or ntfy messages
    WIFI_STATE_ERROR,        // Last attempt failed
    WIFI_STATE_NTFY,
} WiFiState;

static volatile WiFiState wifiState = WIFI_STATE_OFF;
static volatile bool wifiConnected = false;
static time_t lastDapnetFetch = 0;  // Unix timestamp of last successful fetch
static EventGroupHandle_t wifiEventGroup = NULL;
static char ntfyLastId[NTFY_ID_MAX] = "";
static time_t ntfyBaseline = 0;
static uint32_t ntfyStateHash = 0;
static time_t ntfyLastPoll = 0;
static int ntfyLastError = 0;
static unsigned long ntfyMessageCount = 0;
static const int WIFI_CONNECTED_BIT = BIT0;
static const int WIFI_FAIL_BIT = BIT1;
static const int WIFI_CONFIG_BIT = BIT2;

static RadioHandoffMode pendingHandoffMode = RADIO_HANDOFF_RF_ONLY;
static uint32_t pendingHandoffTimeoutSec = RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC;
static bool pendingHandoffValid = false;

#define DAPNET_API_URL "http://hampager.de/api/calls"
#define DAPNET_LAST_FILE "/spiffs/dapnet_last.txt"
#define NTFY_LAST_FILE "/spiffs/ntfy_last.txt"
#define WIFI_NTP_SERVER "pool.ntp.org"

static const char *TAG_MAIN   = "[MAIN      ]";
static const char *TAG_UI     = "[UI_Handler]";
static const char *TAG_LED    = "[LED       ]";
static const char *TAG_RADIO  = "[RADIO     ]";
static const char *TAG_WIFI   = "[WIFI      ]";
static const char *TAG_SPIFFS = "[SPIFFS    ]";

extern UIHandler uiHandler;
static_assert(static_cast<int>(UI_WIFI_RF_MODE_AUTO) == static_cast<int>(RADIO_HANDOFF_AUTO), "UI/radio Auto mode mismatch");
static_assert(static_cast<int>(UI_WIFI_RF_MODE_WIFI_RF) == static_cast<int>(RADIO_HANDOFF_WIFI_RF), "UI/radio WiFi+RF mode mismatch");
static_assert(static_cast<int>(UI_WIFI_RF_MODE_WIFI_ONLY) == static_cast<int>(RADIO_HANDOFF_WIFI_ONLY), "UI/radio WiFi-only mode mismatch");
static_assert(static_cast<int>(UI_WIFI_RF_MODE_RF_ONLY) == static_cast<int>(RADIO_HANDOFF_RF_ONLY), "UI/radio RF-only mode mismatch");

static uint32_t handoffNowMs() {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static RadioHandoffState getHandoffState() {
    RadioHandoffState snapshot;
    portENTER_CRITICAL(&handoffMux);
    snapshot = handoffState;
    portEXIT_CRITICAL(&handoffMux);
    return snapshot;
}

static bool parseHandoffTimeout(cJSON *item, uint32_t *timeoutSec) {
    if (item == NULL || !cJSON_IsNumber(item) || timeoutSec == NULL) return false;
    double value = item->valuedouble;
    if (!isfinite(value) || floor(value) != value ||
        value < RADIO_HANDOFF_MIN_TIMEOUT_SEC || value > RADIO_HANDOFF_MAX_TIMEOUT_SEC) {
        return false;
    }
    *timeoutSec = (uint32_t)value;
    return true;
}

static void applyHandoffMode(RadioHandoffMode mode, uint32_t timeoutSec) {
    RadioHandoffMode appliedMode;
    bool wifiRequested;
    bool rfEnabled;
    uint32_t appliedTimeout;
    uint32_t nowMs = handoffNowMs();
    portENTER_CRITICAL(&handoffMux);
    radioHandoffInit(&handoffState, mode, timeoutSec, nowMs);
    appliedMode = handoffState.mode;
    appliedTimeout = handoffState.timeoutSec;
    rfRequested = radioHandoffRfRequested(appliedMode);
    rfEnabled = rfRequested;
    WIFI_ENABLED = radioHandoffWifiRequested(&handoffState, nowMs);
    wifiRequested = WIFI_ENABLED;
    portEXIT_CRITICAL(&handoffMux);

    uiHandler.setWifiRfMode(static_cast<UIWifiRfMode>(appliedMode));
    if (wifiEventGroup != NULL) {
        xEventGroupSetBits(wifiEventGroup, WIFI_CONFIG_BIT);
    }
    ESP_LOGI(TAG_WIFI, "Handoff mode=%s timeout=%lu rf=%d wifi=%d",
             radioHandoffModeName(appliedMode), (unsigned long)appliedTimeout,
             rfEnabled, wifiRequested);
}

static void updateHandoffRuntime(bool rfMessageReceived) {
    bool changed = false;
    bool wifiRequested;
    RadioHandoffMode mode;
    uint32_t nowMs = handoffNowMs();
    portENTER_CRITICAL(&handoffMux);
    if (rfMessageReceived) {
        radioHandoffNoteRfActivity(&handoffState, nowMs);
    }
    mode = handoffState.mode;
    wifiRequested = radioHandoffWifiRequested(&handoffState, nowMs);
    if (WIFI_ENABLED != wifiRequested) {
        WIFI_ENABLED = wifiRequested;
        changed = true;
    }
    portEXIT_CRITICAL(&handoffMux);

    if (changed) {
        if (wifiEventGroup != NULL) {
            xEventGroupSetBits(wifiEventGroup, WIFI_CONFIG_BIT);
        }
        ESP_LOGI(TAG_WIFI, "Auto handoff mode=%s wifi=%d",
                 radioHandoffModeName(mode), wifiRequested);
    }
}

static const UBaseType_t UITaskPriority    = 2;
static const UBaseType_t RadioTaskPriority = 3;
static const UBaseType_t LedTaskPriority   = 1;
static const UBaseType_t SerialTaskPriority = 1;
static const UBaseType_t WifiTaskPriority  = 1;

typedef enum {
    LOGGER_MAIN = 0,
    LOGGER_UI,
    LOGGER_LED,
    LOGGER_RADIO,
    LOGGER_WIFI,
    LOGGER_SPIFFS,
    LOGGER_COUNT,
} LoggerId;

typedef struct {
    const char *jsonName;
    const char *tag;
    esp_log_level_t level;
    bool enabled;
} LoggerState;

static LoggerState loggerStates[LOGGER_COUNT] = {
    {"MAIN", TAG_MAIN, ESP_LOG_INFO, true},
    {"UI", TAG_UI, ESP_LOG_WARN, true},
    {"LED", TAG_LED, ESP_LOG_WARN, true},
    {"RADIO", TAG_RADIO, ESP_LOG_INFO, true},
    {"WIFI", TAG_WIFI, ESP_LOG_INFO, true},
    {"SPIFFS", TAG_SPIFFS, ESP_LOG_INFO, true},
};
static bool systemLoggerEnabled = true;

static bool submitMessageNotification(const MessageNotification *notification) {
    MessageStoreLock storeLock;
    if (notificationMutex == NULL ||
        xSemaphoreTake(notificationMutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    int freeIndex = -1;
    for (int i = 0; i < MESSAGE_NOTIFICATION_SLOTS; i++) {
        if (!notificationSlotUsed[i]) {
            freeIndex = i;
            break;
        }
    }
    if (freeIndex < 0) {
        int lowest = 0;
        for (int i = 1; i < MESSAGE_NOTIFICATION_SLOTS; i++) {
            if (notificationSlots[i].priority < notificationSlots[lowest].priority ||
                (notificationSlots[i].priority == notificationSlots[lowest].priority &&
                 notificationSlots[i].sequence < notificationSlots[lowest].sequence)) {
                lowest = i;
            }
        }
        if (notification->priority >= notificationSlots[lowest].priority) freeIndex = lowest;
    }
    if (freeIndex >= 0) {
        MessageNotification stored = *notification;
        stored.sequence = ++notificationSequence;
        stored.storeGeneration = messageStoreGeneration;
        notificationSlots[freeIndex] = stored;
        notificationSlotUsed[freeIndex] = true;
    }
    xSemaphoreGive(notificationMutex);
    return freeIndex >= 0;
}

static bool takeMessageNotification(MessageNotification *notification, int activePriority,
                                    const MessageNotification *preempted) {
    MessageStoreLock storeLock;
    if (notificationMutex == NULL ||
        xSemaphoreTake(notificationMutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    int selected = -1;
    for (int i = 0; i < MESSAGE_NOTIFICATION_SLOTS; i++) {
        if (!notificationSlotUsed[i]) continue;
        if (notificationSlots[i].storeGeneration != messageStoreGeneration) {
            notificationSlotUsed[i] = false;
            continue;
        }
        if (activePriority >= 0 && notificationSlots[i].priority <= activePriority) continue;
        if (selected < 0) {
            selected = i;
        } else if (activePriority >= 0) {
            if (notificationSlots[i].priority > notificationSlots[selected].priority ||
                (notificationSlots[i].priority == notificationSlots[selected].priority &&
                 notificationSlots[i].sequence > notificationSlots[selected].sequence)) {
                selected = i;
            }
        } else if (notificationSlots[i].sequence < notificationSlots[selected].sequence) {
            selected = i;
        }
    }
    if (selected >= 0) {
        *notification = notificationSlots[selected];
        if (preempted != NULL) {
            notificationSlots[selected] = *preempted;
        } else {
            notificationSlotUsed[selected] = false;
        }
    }
    xSemaphoreGive(notificationMutex);
    return selected >= 0;
}

typedef struct {
    uint16_t onMs;
    uint16_t offMs;
} NotificationPulse;

static const NotificationPulse ringtonePatterns[5][3] = {
    {{BUZZER_BEEP_MS, 0}, {0, 0}, {0, 0}},
    {{100, 80}, {100, 0}, {0, 0}},
    {{80, 60}, {80, 60}, {80, 0}},
    {{500, 0}, {0, 0}, {0, 0}},
    {{80, 60}, {80, 60}, {300, 0}},
};
static const uint8_t ringtonePatternLengths[] = {1, 2, 3, 1, 3};
static const NotificationPulse vibrationPatterns[5][3] = {
    {{VIBRATOR_PULSE_MS, 0}, {0, 0}, {0, 0}},
    {{150, 80}, {150, 0}, {0, 0}},
    {{100, 60}, {100, 60}, {100, 0}},
    {{600, 0}, {0, 0}, {0, 0}},
    {{100, 60}, {100, 60}, {350, 0}},
};
static const uint8_t vibrationPatternLengths[] = {1, 2, 3, 1, 3};

static void runNotificationPattern(gpio_num_t pin, const NotificationPulse patterns[][3],
                                   const uint8_t *lengths, uint8_t pattern) {
    if (pattern > 4) pattern = 0;
    for (int i = 0; i < lengths[pattern]; i++) {
        if (patterns[pattern][i].onMs > 0) {
            gpio_set_level(pin, 1);
            vTaskDelay(pdMS_TO_TICKS(patterns[pattern][i].onMs));
        }
        gpio_set_level(pin, 0);
        if (patterns[pattern][i].offMs > 0) {
            vTaskDelay(pdMS_TO_TICKS(patterns[pattern][i].offMs));
        }
    }
    gpio_set_level(pin, 0);
}

#define BUZZER_PWM_SPEED_MODE LEDC_LOW_SPEED_MODE
#define BUZZER_PWM_TIMER LEDC_TIMER_0
#define BUZZER_PWM_CHANNEL LEDC_CHANNEL_0
#define BUZZER_PWM_DUTY_RESOLUTION LEDC_TIMER_10_BIT
#define BUZZER_PWM_DUTY 512
#define BUZZER_PWM_MIN_FREQUENCY_HZ 20
#define BUZZER_PWM_MAX_FREQUENCY_HZ 10000

static bool buzzerPwmTimerReady = false;
static bool buzzerPwmChannelReady = false;

static void releaseBuzzerPwm() {
    if (buzzerPwmChannelReady) {
        ledc_stop(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_CHANNEL, 0);
        ledc_channel_config_t release = {};
        release.deconfigure = true;
        ledc_channel_config(&release);
        buzzerPwmChannelReady = false;
    }
    gpio_set_direction(BUZZER, GPIO_MODE_OUTPUT);
    gpio_set_level(BUZZER, 0);
}

static bool prepareBuzzerPwm() {
    if (!buzzerPwmTimerReady) {
        ledc_timer_config_t timer = {};
        timer.speed_mode = BUZZER_PWM_SPEED_MODE;
        timer.duty_resolution = BUZZER_PWM_DUTY_RESOLUTION;
        timer.timer_num = BUZZER_PWM_TIMER;
        timer.freq_hz = 2000;
        timer.clk_cfg = LEDC_AUTO_CLK;
        if (ledc_timer_config(&timer) != ESP_OK) return false;
        buzzerPwmTimerReady = true;
    }
    ledc_channel_config_t channel = {};
    channel.gpio_num = BUZZER;
    channel.speed_mode = BUZZER_PWM_SPEED_MODE;
    channel.channel = BUZZER_PWM_CHANNEL;
    channel.timer_sel = BUZZER_PWM_TIMER;
    channel.duty = 0;
    channel.hpoint = 0;
    channel.sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD;
    if (ledc_channel_config(&channel) != ESP_OK) return false;
    buzzerPwmChannelReady = true;
    return true;
}

static uint32_t notificationNoteFrequency(int8_t note) {
    double frequency = 440.0 * pow(2.0, ((int)note - 69) / 12.0);
    if (frequency < BUZZER_PWM_MIN_FREQUENCY_HZ) return BUZZER_PWM_MIN_FREQUENCY_HZ;
    if (frequency > BUZZER_PWM_MAX_FREQUENCY_HZ) return BUZZER_PWM_MAX_FREQUENCY_HZ;
    return (uint32_t)(frequency + 0.5);
}

static bool setBuzzerPwmDuty(uint32_t duty) {
    return ledc_set_duty(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_CHANNEL, duty) == ESP_OK &&
           ledc_update_duty(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_CHANNEL) == ESP_OK;
}

static bool playNotificationMelody(const NotificationMelody *melody) {
    if (melody == NULL || melody->count == 0 || melody->count > NOTIFICATION_MELODY_MAX_NOTES) return false;
    uint32_t totalDuration = 0;
    for (int i = 0; i < melody->count; i++) {
        const NotificationNote *note = &melody->entries[i];
        if (note->note < -1 || note->durationMs < NOTIFICATION_NOTE_MIN_MS ||
            note->durationMs > NOTIFICATION_NOTE_MAX_MS) return false;
        totalDuration += note->durationMs;
        if (totalDuration > NOTIFICATION_MELODY_MAX_DURATION_MS) return false;
    }

    releaseBuzzerPwm();
    if (!prepareBuzzerPwm()) {
        releaseBuzzerPwm();
        return false;
    }
    for (int i = 0; i < melody->count; i++) {
        const NotificationNote *note = &melody->entries[i];
        if (note->note >= 0) {
            if (ledc_set_freq(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_TIMER,
                              notificationNoteFrequency(note->note)) != ESP_OK ||
                !setBuzzerPwmDuty(BUZZER_PWM_DUTY)) {
                releaseBuzzerPwm();
                return false;
            }
        } else if (!setBuzzerPwmDuty(0)) {
            releaseBuzzerPwm();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(note->durationMs));
        if (note->note >= 0 && !setBuzzerPwmDuty(0)) {
            releaseBuzzerPwm();
            return false;
        }
    }
    releaseBuzzerPwm();
    return true;
}

static bool playNotificationSweep() {
    const uint32_t startFrequency = 500;
    const uint32_t endFrequency = 2500;
    const int steps = 20;
    releaseBuzzerPwm();
    if (!prepareBuzzerPwm()) {
        releaseBuzzerPwm();
        return false;
    }
    for (int sweep = 0; sweep < 3; sweep++) {
        for (int step = 0; step < steps; step++) {
            uint32_t frequency = startFrequency + (endFrequency - startFrequency) * step / (steps - 1);
            if (ledc_set_freq(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_TIMER, frequency) != ESP_OK ||
                !setBuzzerPwmDuty(BUZZER_PWM_DUTY)) {
                releaseBuzzerPwm();
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!setBuzzerPwmDuty(0)) {
            releaseBuzzerPwm();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    releaseBuzzerPwm();
    return true;
}

static bool playNotificationTonePattern(uint8_t pattern) {
    if (pattern > 4) return false;
    releaseBuzzerPwm();
    if (!prepareBuzzerPwm()) {
        releaseBuzzerPwm();
        return false;
    }
    if (ledc_set_freq(BUZZER_PWM_SPEED_MODE, BUZZER_PWM_TIMER, 2000) != ESP_OK) {
        releaseBuzzerPwm();
        return false;
    }
    for (int i = 0; i < ringtonePatternLengths[pattern]; i++) {
        const NotificationPulse *pulse = &ringtonePatterns[pattern][i];
        if (pulse->onMs > 0) {
            if (!setBuzzerPwmDuty(BUZZER_PWM_DUTY)) {
                releaseBuzzerPwm();
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(pulse->onMs));
        }
        if (!setBuzzerPwmDuty(0)) {
            releaseBuzzerPwm();
            return false;
        }
        if (pulse->offMs > 0) vTaskDelay(pdMS_TO_TICKS(pulse->offMs));
    }
    releaseBuzzerPwm();
    return true;
}

static void playNotificationRingtone(const MessageNotification *notification) {
    if (notification->ringtone <= 4) {
        playNotificationTonePattern(notification->ringtone);
        return;
    }
    if (notification->ringtone == NOTIFICATION_SWEEP_RINGTONE) {
        playNotificationSweep();
        return;
    }
    if (notification->ringtone <= NOTIFICATION_RINGTONE_MAX && notification->melody.count > 0) {
        playNotificationMelody(&notification->melody);
    }
}

// Forward declarations (functions defined later in file)
static void serialWrite(const char *data, size_t len);
static bool saveConfig();
static void readCustomRingtones();
static bool saveCustomRingtones(const CustomRingtone *ringtones);
static int loadMessageSummaries(int *listedCount = nullptr);
static void loadRicSummaries();
static bool recoverMessageRewrite();
static bool recoverMessageRewriteForRestore();
static bool recoverMessageStore();
static bool ensureSpiffsRegistered();
static bool ensureMessageStoreReady();
static bool resetMessageStoreFiles();
static void expireMessageRestoreIfIdle();
static bool clearStoredMessages();

static void logRicRangeWarning(int index, int address) {
    if (address != -1 && (address < 0 || address > POCSAG_MAX_RIC)) {
        ESP_LOGW(TAG_SPIFFS,
                 "RIC[%d]=%d is outside the 21-bit POCSAG RF range 0..%d; value kept unchanged",
                 index, address, POCSAG_MAX_RIC);
    }
}

// Message edits stream through a temporary file instead of holding the whole
// store in RAM. UI and serial indices refer to valid stored messages, not
// invalid physical CSV rows.
#define MSG_LINE_LEN STORED_MESSAGE_ROW_MAX
#define MSG_FILE "/spiffs/messages.csv"
#define MSG_RESTORE_FILE "/spiffs/messages.restore"
#define MSG_BACKUP_FILE "/spiffs/messages.backup"
#define MSG_TEMP_FILE "/spiffs/messages.temp"
static const StoredMessageFilePaths messageFilePaths = {
    MSG_FILE, MSG_TEMP_FILE, MSG_BACKUP_FILE, MSG_RESTORE_FILE
};
static volatile bool messageStoreReady = false;
static bool msgRestoreActive = false;
static int msgRestoreCount = 0;
static int64_t msgRestoreLastActivityUs = 0;
static const int64_t MSG_RESTORE_IDLE_TIMEOUT_US = 60 * 1000000LL;
static char msgRestoreLine[MSG_LINE_LEN];
static char msgSerialLine[MSG_LINE_LEN];
static int msgFileIndices[UI_MSG_LIST_SIZE];
static bool messageSummariesValid = false;
static_assert(UI_MSG_LIST_SIZE == STORED_MESSAGE_COUNT_MAX,
              "The pager must expose every supported stored message");

#ifdef SSD1306
UIHandler uiHandler(PIN_SDA, PIN_SCL);
#endif
#ifdef ST7567
UIHandler uiHandler(MOSI, SCK, LCD_CS, LCD_DC, LCD_RST, LCD_BACKLIGHT);
#endif

static bool cancelMessageRestoreForMutation() {
    expireMessageRestoreIfIdle();
    if (!msgRestoreActive) return true;
    // A staged restore may be the only complete copy. Never remove it to make
    // room for a competing radio, UI, or serial mutation.
    ESP_LOGW(TAG_SPIFFS, "Message store mutation blocked while restore is active");
    return false;
}

static void noteMessageStoreChanged() {
    MessageStoreLock lock;
    messageStoreGeneration++;
    uiHandler.setMessageStoreGeneration(messageStoreGeneration);
}

static void expireMessageRestoreIfIdle() {
    if (!msgRestoreActive) return;
    const int64_t now = esp_timer_get_time();
    if (now - msgRestoreLastActivityUs <= MSG_RESTORE_IDLE_TIMEOUT_US) return;
    ESP_LOGW(TAG_SPIFFS,
             "Message restore idle timeout; discarding messages only");
    if (!resetMessageStoreFiles()) messageStoreReady = false;
    // Even a failed reset may have changed current. Never leave old indices or
    // generations valid after an expiration attempt.
    loadMessageSummaries();
    noteMessageStoreChanged();
}

// Recovery is deliberately fail-closed inside the library. At the pager
// policy layer, an ambiguous message history is explicitly discarded so a
// damaged rotation state cannot permanently lock out new messages. Config and
// ringtones are separate files and are not touched by this reset.
static bool recoverMessageStoreForAction() {
    MessageStoreLock lock;
    expireMessageRestoreIfIdle();
    // Ordinary actions never reset an active restore. MSG_RESTORE_END uses a
    // separate validation path, and explicit abort/timeout performs the reset.
    if (msgRestoreActive) {
        ESP_LOGW(TAG_SPIFFS, "Message action blocked while restore is active");
        return false;
    }
    if (!ensureMessageStoreReady()) return false;

    if (!recoverMessageRewrite()) {
        ESP_LOGW(TAG_SPIFFS,
                 "Ambiguous message history; resetting messages only (config preserved)");
        if (!resetMessageStoreFiles()) {
            messageStoreReady = false;
            messageSummariesValid = false;
            loadMessageSummaries();
            noteMessageStoreChanged();
            return false;
        }
        messageSummariesValid = false;
        loadMessageSummaries();
        // Invalidate every UI/serial action that used the old index map. The
        // current operation aborts; the next operation sees a clean store.
        noteMessageStoreChanged();
        return false;
    }
    if (!messageSummariesValid) {
        const int loadResult = loadMessageSummaries();
        noteMessageStoreChanged();
        if (loadResult < 0) messageStoreReady = false;
        return loadResult >= 0;
    }
    return true;
}

#if defined(SX1262)
radioHandler sxradio(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS, LORA_DIO1, LORA_BUSY, LORA_RST);
#elif defined(SX1278_DIRECT)
radioHandler sxradio(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS, LORA_DIO1_CLK, LORA_DIO2_DATA, LORA_RST);
#else // SX1278 packet mode
radioHandler sxradio(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS, LORA_DIO0, LORA_RST);
#endif

esp_vfs_spiffs_conf_t spiffsConfig = {
    .base_path              = "/spiffs",
    .partition_label        = NULL,
    .max_files              = 10,
    .format_if_mount_failed = true,
};
static bool spiffsRegistered = false;

static void markNetworkStatusPending() {
    MessageStoreLock lock;
    networkStatusPending = true;
}

static void applyRepeaterSyncRic(int ric) {
    MessageStoreLock lock;
    if (REPEATER_NAME_SYNC_RIC != ric) {
        repeaterNameReset(&repeaterNameState);
    }
    REPEATER_NAME_SYNC_RIC = ric;
    networkStatusPending = true;
}

static bool parseRepeaterSyncRicConfig(cJSON *root, int *ric) {
    *ric = REPEATER_NAME_SYNC_RIC;
    cJSON *item = cJSON_GetObjectItem(root, "REPEATER_NAME_SYNC_RIC");
    if (item == NULL) return true;
    if (!cJSON_IsNumber(item)) return false;
    double value = item->valuedouble;
    if (!isfinite(value) || value < 0 || value > POCSAG_MAX_RIC ||
        floor(value) != value) {
        return false;
    }
    *ric = (int)value;
    return true;
}

static void expireRepeaterName(RepeaterNameSource source) {
    MessageStoreLock lock;
    if (repeaterNameExpire(&repeaterNameState, source)) {
        networkStatusPending = true;
    }
}

// Only the UI task calls the UI setter. Radio, WiFi, and serial paths publish
// protected state and mark it pending instead of drawing from their own tasks.
static void publishNetworkStatus() {
    char callsign[sizeof(CALLSIGN)];
    char pagerName[sizeof(PAGER_NAME)];
    char repeaterName[REPEATER_NAME_MAX];
    int syncRic;
    {
        MessageStoreLock lock;
        if (!networkStatusPending) return;
        networkStatusPending = false;
        snprintf(callsign, sizeof(callsign), "%s", CALLSIGN);
        snprintf(pagerName, sizeof(pagerName), "%s", PAGER_NAME);
        snprintf(repeaterName, sizeof(repeaterName), "%s", repeaterNameState.name);
        syncRic = REPEATER_NAME_SYNC_RIC;
    }
    uiHandler.setNetworkStatus(callsign, pagerName, repeaterName, syncRic);
}

static double sanitizeTimezoneOffset(double offset) {
    if (!isfinite(offset)) return 0;
    if (offset < -12) return -12;
    if (offset > 14) return 14;
    return round(offset * 60.0) / 60.0;
}

static int timezoneOffsetMinutes() {
    return (int)lround(TIMEZONE_OFFSET_H * 60.0);
}

static TimeSource sanitizeTimeSource(int source) {
    return source == TIME_SOURCE_WIFI ? TIME_SOURCE_WIFI : TIME_SOURCE_RIC;
}

static void parseTimeSourceConfig(cJSON *root) {
    cJSON *source = cJSON_GetObjectItem(root, "TIME_SOURCE");
    if (source != NULL) {
        TimeSource next = cJSON_IsNumber(source) ? sanitizeTimeSource(source->valueint) : TIME_SOURCE_RIC;
        if (TIME_SOURCE != next) {
            TIME_SOURCE = next;
            clockValid = false;
            ntpTimeAvailable = false;
            gotXTIME = false;
            if (displayReady) uiHandler.setXTIME(false);
        }
    }
    cJSON *fallback = cJSON_GetObjectItem(root, "TIME_RIC_FALLBACK");
    if (fallback != NULL && cJSON_IsBool(fallback)) {
        TIME_RIC_FALLBACK = cJSON_IsTrue(fallback);
    }
}

static bool frequencySupported(double mhz) {
    if (!isfinite(mhz)) return false;
#ifdef SX1262
    return mhz >= 150.0 && mhz <= 960.0;
#else
    return mhz >= 137.0 && mhz <= 525.0;
#endif
}

static double sanitizeFrequency(double mhz) {
    return frequencySupported(mhz) ? mhz : FREQUENCY;
}

static double sanitizeFrequencyOffset(double offset) {
    return (isfinite(offset) && offset >= -1.0 && offset <= 1.0) ? offset : OFFSET;
}

static double getRadioFrequency() {
    double mhz = FREQUENCY_MHZ + OFFSET_MHZ;
    return frequencySupported(mhz) ? mhz : (FREQUENCY + OFFSET);
}

static void applyLogLevels() {
    esp_log_level_set("*", systemLoggerEnabled ? ESP_LOG_INFO : ESP_LOG_NONE);
    for (int i = 0; i < LOGGER_COUNT; i++) {
        esp_log_level_set(loggerStates[i].tag,
                          loggerStates[i].enabled ? loggerStates[i].level : ESP_LOG_NONE);
    }
}

static void resetLoggerConfig() {
    systemLoggerEnabled = true;
    for (int i = 0; i < LOGGER_COUNT; i++) {
        loggerStates[i].enabled = true;
    }
    applyLogLevels();
}

static void parseLoggerConfig(cJSON *root) {
    cJSON *loggers = cJSON_GetObjectItem(root, "LOGGERS");
    if (loggers != NULL && cJSON_IsObject(loggers)) {
        cJSON *system = cJSON_GetObjectItem(loggers, "SYSTEM");
        if (system != NULL && cJSON_IsBool(system)) {
            systemLoggerEnabled = cJSON_IsTrue(system);
        }
        for (int i = 0; i < LOGGER_COUNT; i++) {
            cJSON *enabled = cJSON_GetObjectItem(loggers, loggerStates[i].jsonName);
            if (enabled != NULL && cJSON_IsBool(enabled)) {
                loggerStates[i].enabled = cJSON_IsTrue(enabled);
            }
        }
    }
    applyLogLevels();
}

static void addLoggerConfig(cJSON *root) {
    cJSON *loggers = cJSON_CreateObject();
    cJSON_AddBoolToObject(loggers, "SYSTEM", systemLoggerEnabled);
    for (int i = 0; i < LOGGER_COUNT; i++) {
        cJSON_AddBoolToObject(loggers, loggerStates[i].jsonName, loggerStates[i].enabled);
    }
    cJSON_AddItemToObject(root, "LOGGERS", loggers);
}

static void parseRadioConfig(cJSON *root) {
    cJSON *frequency = cJSON_GetObjectItem(root, "FREQUENCY");
    if (frequency != NULL && cJSON_IsNumber(frequency)) {
        FREQUENCY_MHZ = sanitizeFrequency(frequency->valuedouble);
    }
    cJSON *offset = cJSON_GetObjectItem(root, "OFFSET");
    if (offset != NULL && cJSON_IsNumber(offset)) {
        OFFSET_MHZ = sanitizeFrequencyOffset(offset->valuedouble);
    }
}

static int sanitizeVerboseMode(int mode) {
    return mode >= RADIO_VERBOSE_OFF && mode <= RADIO_VERBOSE_MESSAGE
               ? mode
               : RADIO_VERBOSE_RIC;
}

static uint8_t sanitizeRicPriority(int priority) {
    if (priority < 0) return 0;
    if (priority > 5) return 5;
    return (uint8_t)priority;
}

static uint8_t sanitizeNotificationPattern(int pattern) {
    if (pattern < 0) return 0;
    if (pattern > 4) return 4;
    return (uint8_t)pattern;
}

static uint8_t sanitizeRingtonePattern(int pattern) {
    if (pattern < 0) return 0;
    if (pattern > NOTIFICATION_RINGTONE_MAX) return NOTIFICATION_RINGTONE_MAX;
    return (uint8_t)pattern;
}

static void parseNotificationMelodyConfig(cJSON *root, NotificationMelody *melody) {
    melody->count = 0;
    cJSON *notes = cJSON_GetObjectItem(root, "notes");
    if (notes == NULL || !cJSON_IsArray(notes)) return;
    int totalDuration = 0;
    int noteCount = cJSON_GetArraySize(notes);
    for (int i = 0; i < noteCount && melody->count < NOTIFICATION_MELODY_MAX_NOTES; i++) {
        cJSON *item = cJSON_GetArrayItem(notes, i);
        if (item == NULL) continue;
        cJSON *note = cJSON_GetObjectItem(item, "n");
        cJSON *duration = cJSON_GetObjectItem(item, "d");
        if (note == NULL || duration == NULL || !cJSON_IsNumber(note) || !cJSON_IsNumber(duration)) continue;
        int noteValue = note->valueint;
        int durationValue = duration->valueint;
        if (noteValue < -1 || noteValue > 127 || durationValue < NOTIFICATION_NOTE_MIN_MS ||
            durationValue > NOTIFICATION_NOTE_MAX_MS) continue;
        if (totalDuration + durationValue > NOTIFICATION_MELODY_MAX_DURATION_MS) break;
        NotificationNote *entry = &melody->entries[melody->count++];
        entry->note = (int8_t)noteValue;
        entry->durationMs = (uint16_t)durationValue;
        totalDuration += durationValue;
    }
}

static size_t customRingtoneNamePrefixLength(const char *name) {
    size_t length = strlen(name);
    size_t offset = 0;
    while (offset < length && offset < CUSTOM_RINGTONE_NAME_MAX - 1) {
        unsigned char lead = (unsigned char)name[offset];
        size_t characterLength = 1;
        if ((lead & 0xE0) == 0xC0) characterLength = 2;
        else if ((lead & 0xF0) == 0xE0) characterLength = 3;
        else if ((lead & 0xF8) == 0xF0) characterLength = 4;
        if (offset + characterLength > length ||
            offset + characterLength > CUSTOM_RINGTONE_NAME_MAX - 1) break;
        offset += characterLength;
    }
    return offset;
}

static void parseCustomRingtoneConfig(cJSON *root, CustomRingtone *ringtone) {
    memset(ringtone, 0, sizeof(*ringtone));
    cJSON *name = cJSON_GetObjectItem(root, "name");
    if (name == NULL) name = cJSON_GetObjectItem(root, "rn");
    if (name != NULL && cJSON_IsString(name)) {
        size_t nameLength = customRingtoneNamePrefixLength(name->valuestring);
        memcpy(ringtone->name, name->valuestring, nameLength);
        ringtone->name[nameLength] = 0;
    }
    parseNotificationMelodyConfig(root, &ringtone->melody);
}

static void parseRicNotificationConfig(cJSON *root, RicEntry *ric) {
    cJSON *priority = cJSON_GetObjectItem(root, "pr");
    cJSON *ringtone = cJSON_GetObjectItem(root, "rt");
    cJSON *vibration = cJSON_GetObjectItem(root, "vb");
    ric->priority = priority != NULL && cJSON_IsNumber(priority)
                        ? sanitizeRicPriority(priority->valueint)
                        : 0;
    ric->ringtone = ringtone != NULL && cJSON_IsNumber(ringtone)
                        ? sanitizeRingtonePattern(ringtone->valueint)
                        : 0;
    ric->vibration = vibration != NULL && cJSON_IsNumber(vibration)
                         ? sanitizeNotificationPattern(vibration->valueint)
                         : 0;
}

static void parseMessageConfig(cJSON *root) {
    cJSON *newestFirst = cJSON_GetObjectItem(root, "MSG_NEWEST_FIRST");
    if (newestFirst != NULL && cJSON_IsBool(newestFirst)) {
        MSG_NEWEST_FIRST = cJSON_IsTrue(newestFirst);
    }
    cJSON *verbose = cJSON_GetObjectItem(root, "DEBUG_VERBOSE");
    if (verbose != NULL && cJSON_IsNumber(verbose)) {
        DEBUG_VERBOSE = sanitizeVerboseMode(verbose->valueint);
    }
    sxradio.setVerboseMode(DEBUG_VERBOSE);
}

static int sanitizeBacklightSleepTime(int seconds) {
    if (seconds < 10) return 10;
    if (seconds > 120) return 120;
    return seconds;
}

static int sanitizeDisplaySleepTime(int seconds) {
    if (seconds == 0) return 0;
    if (seconds < 10) return 10;
    if (seconds > 300) return 300;
    return seconds;
}

static int sanitizeScrollSpeed(int speed) {
    if (speed < UI_SCROLL_SPEED_SLOW || speed > UI_SCROLL_SPEED_FASTEST) {
        return UI_SCROLL_SPEED_DEFAULT;
    }
    return speed;
}

static void parseDisplayConfig(cJSON *root) {
    cJSON *backlightTime = cJSON_GetObjectItem(root, "BACKLIGHT_SLEEP_TIME");
    if (backlightTime != NULL && cJSON_IsNumber(backlightTime)) {
        BACKLIGHT_SLEEP_TIME = sanitizeBacklightSleepTime(backlightTime->valueint);
    }
    cJSON *displaySleepTime = cJSON_GetObjectItem(root, "DISPLAY_SLEEP_TIME");
    if (displaySleepTime != NULL && cJSON_IsNumber(displaySleepTime)) {
        DISPLAY_SLEEP_TIME = sanitizeDisplaySleepTime(displaySleepTime->valueint);
    }
    cJSON *scrollSpeed = cJSON_GetObjectItem(root, "SCROLL_SPEED");
    if (scrollSpeed != NULL && cJSON_IsNumber(scrollSpeed)) {
        SCROLL_SPEED = sanitizeScrollSpeed(scrollSpeed->valueint);
    }
}

static void applyTimezone() {
    char tz[32];
    int offsetMinutes = timezoneOffsetMinutes();
    if (offsetMinutes == 0) {
        snprintf(tz, sizeof(tz), "UTC0");
    } else {
        int posixMinutes = -offsetMinutes;
        char sign = posixMinutes < 0 ? '-' : '+';
        int absoluteMinutes = abs(posixMinutes);
        snprintf(tz, sizeof(tz), "UTC%c%d:%02d", sign,
                 absoluteMinutes / 60, absoluteMinutes % 60);
    }
    if (setenv("TZ", tz, 1) != 0) {
        ESP_LOGE(TAG_MAIN, "Failed to set timezone");
        return;
    }
    tzset();
}

void readConfig() {
    readCustomRingtones();
    // Initialize defaults: all slots unused, notifications off
    for (int i = 0; i < MAX_RICS; i++) {
        rics[i].address = -1;
        rics[i].enabled = false;
        rics[i].notify = false;
        rics[i].notifyVibrate = false;
        rics[i].notifyBuzzer = false;
        rics[i].notifyFlash = false;
        rics[i].priority = 0;
        rics[i].ringtone = 0;
        rics[i].vibration = 0;
        rics[i].comment[0] = 0;
    }

    FREQUENCY_MHZ = FREQUENCY;
    OFFSET_MHZ = OFFSET;
    snprintf(PAGER_NAME, sizeof(PAGER_NAME), "Waffle");
    {
        MessageStoreLock lock;
        REPEATER_NAME_SYNC_RIC = 8;
        repeaterNameReset(&repeaterNameState);
        networkStatusPending = true;
    }

    // WiFi defaults
    applyHandoffMode(RADIO_HANDOFF_RF_ONLY, RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC);
    WIFI_CHECK_INTERVAL_MIN = 5;
    TIMEZONE_OFFSET_H = 0;
    TIME_SOURCE = TIME_SOURCE_RIC;
    TIME_RIC_FALLBACK = false;
    ntpTimeAvailable = false;
    MSG_NEWEST_FIRST = true;
    DEBUG_VERBOSE = RADIO_VERBOSE_RIC;
    BACKLIGHT_SLEEP_TIME = DEFAULT_BACKLIGHT_SLEEP_TIME;
    DISPLAY_SLEEP_TIME = DEFAULT_DISPLAY_SLEEP_TIME;
    SCROLL_SPEED = UI_SCROLL_SPEED_DEFAULT;
    resetLoggerConfig();
    DAPNET_USER[0] = 0;
    DAPNET_PASS[0] = 0;
    NTFY_ENABLED = false;
    snprintf(NTFY_URL, sizeof(NTFY_URL), "https://ntfy.sh");
    NTFY_USER[0] = 0;
    NTFY_PASS[0] = 0;
    NTFY_TOPIC[0] = 0;
    NTFY_POLL_INTERVAL_SEC = 30;
    for (int i = 0; i < MAX_WIFI_NETWORKS; i++) {
        wifiNetworks[i].ssid[0] = 0;
        wifiNetworks[i].password[0] = 0;
    }

    FILE *f = fopen("/spiffs/config.json", "r");
    if (f == NULL) {
        ESP_LOGE(TAG_SPIFFS, "Failed to open config.json for reading");
        return;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *fileContent = (char *)malloc(fsize + 1);
    if (fileContent == NULL) {
        ESP_LOGE(TAG_SPIFFS, "Failed to allocate memory for config");
        fclose(f);
        return;
    }

    size_t bytesRead = fread(fileContent, 1, fsize, f);
    fclose(f);
    fileContent[bytesRead] = 0;

    cJSON *root = cJSON_Parse(fileContent);
    free(fileContent);

    if (root == NULL) {
        ESP_LOGE(TAG_SPIFFS, "JSON parse error before: [%s]", cJSON_GetErrorPtr());
        return;
    }

    cJSON *callsign = cJSON_GetObjectItem(root, "CALLSIGN");
    if (callsign != NULL && cJSON_IsString(callsign)) {
        ESP_LOGI(TAG_SPIFFS, "CALLSIGN: %s", callsign->valuestring);
        strncpy(CALLSIGN, callsign->valuestring, 31);
        CALLSIGN[31] = 0;
    }

    cJSON *pagerName = cJSON_GetObjectItem(root, "PAGER_NAME");
    if (pagerName != NULL && cJSON_IsString(pagerName)) {
        strncpy(PAGER_NAME, pagerName->valuestring, sizeof(PAGER_NAME) - 1);
        PAGER_NAME[sizeof(PAGER_NAME) - 1] = 0;
    }

    cJSON *xtime_address = cJSON_GetObjectItem(root, "XTIME_ADDRESS");
    if (xtime_address != NULL && cJSON_IsNumber(xtime_address)) {
        ESP_LOGI(TAG_SPIFFS, "XTIME_ADDRESS: %d", xtime_address->valueint);
        XTIME_ADDRESS = xtime_address->valueint;
    }

    int repeaterSyncRic;
    if (!parseRepeaterSyncRicConfig(root, &repeaterSyncRic)) {
        ESP_LOGW(TAG_SPIFFS, "Invalid REPEATER_NAME_SYNC_RIC; using default %d", REPEATER_NAME_SYNC_RIC);
    } else {
        applyRepeaterSyncRic(repeaterSyncRic);
        ESP_LOGI(TAG_SPIFFS, "REPEATER_NAME_SYNC_RIC: %d", REPEATER_NAME_SYNC_RIC);
    }

    cJSON *timezoneOffset = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
    if (timezoneOffset != NULL && cJSON_IsNumber(timezoneOffset)) {
        TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezoneOffset->valuedouble);
    }
    parseTimeSourceConfig(root);

    parseRadioConfig(root);
    parseMessageConfig(root);
    parseDisplayConfig(root);
    parseLoggerConfig(root);
    ESP_LOGI(TAG_SPIFFS, "FREQUENCY: %.5f MHz OFFSET: %.5f MHz (effective %.5f MHz)",
             FREQUENCY_MHZ, OFFSET_MHZ, getRadioFrequency());

    cJSON *addresses = cJSON_GetObjectItem(root, "ADDRESSES");
    if (addresses != NULL && cJSON_IsArray(addresses)) {
        cJSON *addr = NULL;
        int i       = 0;
        cJSON_ArrayForEach(addr, addresses) {
            if (i >= MAX_RICS) break;

            if (cJSON_IsObject(addr)) {
                cJSON *a    = cJSON_GetObjectItem(addr, "a");
                cJSON *en   = cJSON_GetObjectItem(addr, "en");
                cJSON *no   = cJSON_GetObjectItem(addr, "no");
                cJSON *vi   = cJSON_GetObjectItem(addr, "vi");
                cJSON *bu   = cJSON_GetObjectItem(addr, "bu");
                cJSON *fl   = cJSON_GetObjectItem(addr, "fl");
                cJSON *c    = cJSON_GetObjectItem(addr, "c");
                if (a != NULL && cJSON_IsNumber(a)) {
                    rics[i].address = a->valueint;
                    rics[i].enabled = (en != NULL) ? (en->valueint != 0) : (a->valueint != -1);
                    rics[i].notify = (no != NULL) ? (no->valueint != 0) : false;
                    rics[i].notifyVibrate = (vi != NULL) ? (vi->valueint != 0) : false;
                    rics[i].notifyBuzzer = (bu != NULL) ? (bu->valueint != 0) : false;
                    rics[i].notifyFlash = (fl != NULL) ? (fl->valueint != 0) : false;
                    parseRicNotificationConfig(addr, &rics[i]);
                    if (c != NULL && cJSON_IsString(c)) {
                        strncpy(rics[i].comment, c->valuestring, RIC_COMMENT_MAX - 1);
                        rics[i].comment[RIC_COMMENT_MAX - 1] = 0;
                    }
                    ESP_LOGI(TAG_SPIFFS, "RIC[%d]: %d en=%d no=%d vi=%d bu=%d fl=%d '%s'",
                             i, rics[i].address, rics[i].enabled, rics[i].notify,
                             rics[i].notifyVibrate, rics[i].notifyBuzzer, rics[i].notifyFlash,
                             rics[i].comment);
                    logRicRangeWarning(i, rics[i].address);
                    i++;
                }
            }
        }
    }

    // === WiFi / DAPNET / ntfy settings ===
    RadioHandoffState handoffDefaults = getHandoffState();
    RadioHandoffMode configuredMode = handoffDefaults.mode;
    uint32_t configuredTimeoutSec = handoffDefaults.timeoutSec;
    bool legacyWifiSet = false;
    bool legacyWifiEnabled = false;
    cJSON *wifiEnabled = cJSON_GetObjectItem(root, "WIFI_ENABLED");
    if (wifiEnabled != NULL && cJSON_IsBool(wifiEnabled)) {
        legacyWifiSet = true;
        legacyWifiEnabled = cJSON_IsTrue(wifiEnabled);
    }

    RadioHandoffMode parsedMode;
    cJSON *modeItem = cJSON_GetObjectItem(root, "WIFI_RF_MODE");
    bool modeValid = modeItem != NULL && cJSON_IsString(modeItem) &&
                     radioHandoffParseMode(modeItem->valuestring, &parsedMode);
    if (modeValid) {
        configuredMode = parsedMode;
    } else {
        if (modeItem != NULL) {
            ESP_LOGW(TAG_SPIFFS, "Invalid WIFI_RF_MODE; using legacy/default mode");
        }
        if (legacyWifiSet) {
            configuredMode = legacyWifiEnabled ? RADIO_HANDOFF_WIFI_RF : RADIO_HANDOFF_RF_ONLY;
        }
    }

    cJSON *handoffTimeout = cJSON_GetObjectItem(root, "WIFI_RF_HANDOFF_TIMEOUT_SEC");
    if (handoffTimeout != NULL) {
        if (parseHandoffTimeout(handoffTimeout, &configuredTimeoutSec)) {
            ESP_LOGI(TAG_SPIFFS, "WIFI_RF_HANDOFF_TIMEOUT_SEC: %lu",
                     (unsigned long)configuredTimeoutSec);
        } else {
            configuredTimeoutSec = RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC;
            ESP_LOGW(TAG_SPIFFS, "Invalid WIFI_RF_HANDOFF_TIMEOUT_SEC; using default");
        }
    }

    cJSON *wifiInterval = cJSON_GetObjectItem(root, "WIFI_CHECK_INTERVAL_MIN");
    if (wifiInterval != NULL && cJSON_IsNumber(wifiInterval)) {
        WIFI_CHECK_INTERVAL_MIN = wifiInterval->valueint;
        if (WIFI_CHECK_INTERVAL_MIN < 1) WIFI_CHECK_INTERVAL_MIN = 1;
    }

    cJSON *dapnetUser = cJSON_GetObjectItem(root, "DAPNET_USER");
    if (dapnetUser != NULL && cJSON_IsString(dapnetUser)) {
        strncpy(DAPNET_USER, dapnetUser->valuestring, DAPNET_USER_MAX - 1);
        DAPNET_USER[DAPNET_USER_MAX - 1] = 0;
    }

    cJSON *dapnetPass = cJSON_GetObjectItem(root, "DAPNET_PASS");
    if (dapnetPass != NULL && cJSON_IsString(dapnetPass)) {
        strncpy(DAPNET_PASS, dapnetPass->valuestring, DAPNET_PASS_MAX - 1);
        DAPNET_PASS[DAPNET_PASS_MAX - 1] = 0;
    }

    cJSON *ntfyEnabled = cJSON_GetObjectItem(root, "NTFY_ENABLED");
    if (ntfyEnabled != NULL && cJSON_IsBool(ntfyEnabled)) {
        NTFY_ENABLED = cJSON_IsTrue(ntfyEnabled);
    }

    cJSON *ntfyUrl = cJSON_GetObjectItem(root, "NTFY_URL");
    if (ntfyUrl != NULL && cJSON_IsString(ntfyUrl)) {
        strncpy(NTFY_URL, ntfyUrl->valuestring, NTFY_URL_MAX - 1);
        NTFY_URL[NTFY_URL_MAX - 1] = 0;
    }

    cJSON *ntfyUser = cJSON_GetObjectItem(root, "NTFY_USER");
    if (ntfyUser != NULL && cJSON_IsString(ntfyUser)) {
        strncpy(NTFY_USER, ntfyUser->valuestring, NTFY_USER_MAX - 1);
        NTFY_USER[NTFY_USER_MAX - 1] = 0;
    }

    cJSON *ntfyPass = cJSON_GetObjectItem(root, "NTFY_PASS");
    if (ntfyPass != NULL && cJSON_IsString(ntfyPass)) {
        strncpy(NTFY_PASS, ntfyPass->valuestring, NTFY_PASS_MAX - 1);
        NTFY_PASS[NTFY_PASS_MAX - 1] = 0;
    }

    cJSON *ntfyTopic = cJSON_GetObjectItem(root, "NTFY_TOPIC");
    if (ntfyTopic != NULL && cJSON_IsString(ntfyTopic)) {
        strncpy(NTFY_TOPIC, ntfyTopic->valuestring, NTFY_TOPIC_MAX - 1);
        NTFY_TOPIC[NTFY_TOPIC_MAX - 1] = 0;
    }

    cJSON *ntfyPollInterval = cJSON_GetObjectItem(root, "NTFY_POLL_INTERVAL_SEC");
    if (ntfyPollInterval != NULL && cJSON_IsNumber(ntfyPollInterval)) {
        NTFY_POLL_INTERVAL_SEC = ntfyPollInterval->valueint;
        if (NTFY_POLL_INTERVAL_SEC < 5) NTFY_POLL_INTERVAL_SEC = 5;
        if (NTFY_POLL_INTERVAL_SEC > 3600) NTFY_POLL_INTERVAL_SEC = 3600;
    }

    cJSON *wifiNets = cJSON_GetObjectItem(root, "WIFI_NETWORKS");
    if (wifiNets != NULL && cJSON_IsArray(wifiNets)) {
        cJSON *net = NULL;
        int i = 0;
        cJSON_ArrayForEach(net, wifiNets) {
            if (i >= MAX_WIFI_NETWORKS) break;
            cJSON *ssid = cJSON_GetObjectItem(net, "ssid");
            cJSON *pass = cJSON_GetObjectItem(net, "pass");
            if (ssid != NULL && cJSON_IsString(ssid)) {
                strncpy(wifiNetworks[i].ssid, ssid->valuestring, WIFI_SSID_MAX - 1);
                wifiNetworks[i].ssid[WIFI_SSID_MAX - 1] = 0;
            }
            if (pass != NULL && cJSON_IsString(pass)) {
                strncpy(wifiNetworks[i].password, pass->valuestring, WIFI_PASS_MAX - 1);
                wifiNetworks[i].password[WIFI_PASS_MAX - 1] = 0;
            }
            i++;
        }
    }

    cJSON_Delete(root);
    applyHandoffMode(configuredMode, configuredTimeoutSec);
}

void dumpMessages() {
    ESP_LOGI(TAG_SPIFFS, "Reading messages.csv");
    FILE *f = fopen("/spiffs/messages.csv", "r");
    if (f == NULL) {
        ESP_LOGW(TAG_SPIFFS, "No messages.csv found (first boot?)");
        return;
    }
    char line[MSG_LINE_LEN];
    while (fgets(line, sizeof(line), f)) {
        ESP_LOGI(TAG_SPIFFS, "%s", line);
    }
    fclose(f);
}

static time_t utcTimeFromTm(const struct tm *tm) {
    int year = tm->tm_year + 1900;
    int month = tm->tm_mon + 1;
    int day = tm->tm_mday;
    year -= month <= 2;
    int era = (year >= 0 ? year : year - 399) / 400;
    unsigned yoe = (unsigned)(year - era * 400);
    int mp = month + (month > 2 ? -3 : 9);
    unsigned doy = (153 * mp + 2) / 5 + day - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097L + (long)doe - 719468L;
    return (time_t)days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
}

static void markClockUpdated() {
    clockValid = true;
    gotXTIME = true;
}

static bool setClockFromEpoch(time_t epoch) {
    if (epoch <= 0) return false;
    struct timeval now = {.tv_sec = epoch, .tv_usec = 0};
    if (settimeofday(&now, NULL) != 0) {
        ESP_LOGE(TAG_MAIN, "Failed to set system time");
        return false;
    }
    markClockUpdated();
    return true;
}

static bool ricTimeUpdateAllowed() {
    if (TIME_SOURCE == TIME_SOURCE_RIC) return true;
    return TIME_SOURCE == TIME_SOURCE_WIFI && TIME_RIC_FALLBACK && !ntpTimeAvailable;
}

#define PUSH_XTIME_MAX_AGE_SEC 60
#define PUSH_XTIME_MAX_FUTURE_SKEW_SEC 300
#define PUSH_XTIME_MAX_CONTENT_SKEW_SEC 90
#define PUSH_XTIME_MAX_FORWARD_CORRECTION_SEC 300

void setTime(const char *msg, bool fromPush = false, time_t messageTimestamp = 0) {
    if (!ricTimeUpdateAllowed()) {
        ESP_LOGD(TAG_MAIN, "Ignoring time RIC; selected clock source does not allow it");
        return;
    }
    ESP_LOGI(TAG_MAIN, "Address is XTIME");
    if (strncmp(msg, "XTIME=", 6) != 0 || strlen(msg) < 16) {
        ESP_LOGE(TAG_MAIN, "Invalid XTIME message");
        return;
    }
    for (int i = 6; i < 16; i++) {
        if (msg[i] < '0' || msg[i] > '9') {
            ESP_LOGE(TAG_MAIN, "Invalid XTIME message");
            return;
        }
    }

    // Format: "XTIME=HHMM DDMM YY" -> "XTIME=HHMMDDMMYY"
    struct tm tm = {};
    tm.tm_year   = 2000 + (msg[14] - '0') * 10 + (msg[15] - '0') - 1900;
    tm.tm_mon    = (msg[12] - '0') * 10 + (msg[13] - '0') - 1;
    tm.tm_mday   = (msg[10] - '0') * 10 + (msg[11] - '0');
    tm.tm_hour   = (msg[6] - '0') * 10 + (msg[7] - '0');
    tm.tm_min    = (msg[8] - '0') * 10 + (msg[9] - '0');
    tm.tm_sec    = 0;
    tm.tm_isdst  = -1;
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
        tm.tm_hour > 23 || tm.tm_min > 59) {
        ESP_LOGE(TAG_MAIN, "Invalid XTIME value");
        return;
    }

    bool utc = (XTIME_ADDRESS == 200 || XTIME_ADDRESS == 216);
    time_t t = utc ? utcTimeFromTm(&tm) : mktime(&tm);
    if (t == (time_t)-1) {
        ESP_LOGE(TAG_MAIN, "Invalid XTIME date");
        return;
    }
    if (fromPush) {
        if (!clockValid) {
            ESP_LOGI(TAG_MAIN, "Ignoring push XTIME until a direct clock update is available");
            return;
        }
        time_t now = time(NULL);
        double age = messageTimestamp > 0 ? difftime(now, messageTimestamp) : 0;
        double contentSkew = difftime(t, messageTimestamp > 0 ? messageTimestamp : now);
        bool stale = messageTimestamp > 0 &&
                     (age > PUSH_XTIME_MAX_AGE_SEC || age < -PUSH_XTIME_MAX_FUTURE_SKEW_SEC);
        if (stale || fabs(contentSkew) > PUSH_XTIME_MAX_CONTENT_SKEW_SEC) {
            ESP_LOGI(TAG_MAIN, "Ignoring stale or inconsistent push XTIME update");
            return;
        }

        double transportDelay = messageTimestamp > 0 ? fmax(0.0, age) : 0.0;
        double reference = messageTimestamp > 0
                               ? fmax((double)t, (double)messageTimestamp)
                               : (double)t;
        double adjusted = reference + transportDelay;
        double delta = adjusted - (double)now;
        if (delta < 0) {
            ESP_LOGI(TAG_MAIN, "Keeping current clock; push XTIME would move it backward");
            return;
        }
        if (delta > PUSH_XTIME_MAX_FORWARD_CORRECTION_SEC) {
            ESP_LOGI(TAG_MAIN, "Ignoring excessive forward push XTIME correction");
            return;
        }
        t = (time_t)adjusted;
    }
    ESP_LOGI(TAG_RADIO, "Setting time from %s: %s", utc ? "UTC" : "local", asctime(&tm));
    if (fromPush) {
        ESP_LOGI(TAG_RADIO, "Push transport-adjusted epoch: %ld", (long)t);
    }
    setClockFromEpoch(t);
}

// Load RIC summaries from config into UIHandler
static void loadRicSummaries() {
    int count = 0;
    for (int i = 0; i < MAX_RICS; i++) {
        if (rics[i].address != -1) {
            uiHandler.setRicSummary(count, rics[i].address, rics[i].enabled, rics[i].comment);
            count++;
        }
    }
    uiHandler.setRicCount(count);
}

static const char *findRicComment(int address) {
    for (int i = 0; i < MAX_RICS; i++) {
        if (rics[i].address == address && rics[i].address != -1) {
            return rics[i].comment;
        }
    }
    return "";
}

static int failMessageSummaryLoad(FILE *file, int *listedCount) {
    messageSummariesValid = false;
    if (file != nullptr) fclose(file);
    for (int i = 0; i < UI_MSG_LIST_SIZE; i++) msgFileIndices[i] = -1;
    uiHandler.setMessageCount(0);
    uiHandler.setUnreadCount(0);
    uiHandler.setLastMessagePreview(nullptr);
    if (listedCount != nullptr) *listedCount = 0;
    return -1;
}

// Load message summaries from SPIFFS into UIHandler
static int loadMessageSummaries(int *listedCount) {
    MessageStoreLock lock;
    for (int i = 0; i < UI_MSG_LIST_SIZE; i++) msgFileIndices[i] = -1;

    FILE *f = fopen("/spiffs/messages.csv", "r");
    if (f == NULL) {
        if (errno != ENOENT) return failMessageSummaryLoad(nullptr, listedCount);
        uiHandler.setMessageCount(0);
        uiHandler.setUnreadCount(0);
        uiHandler.setLastMessagePreview(nullptr);
        if (listedCount != nullptr) *listedCount = 0;
        messageSummariesValid = true;
        return 0;
    }

    char line[MSG_LINE_LEN];
    StoredMessage parsed;
    int totalCount = 0;
    while (fgets(line, sizeof(line), f)) {
        if (parseStoredMessage(line, &parsed)) totalCount++;
    }
    if (ferror(f)) return failMessageSummaryLoad(f, listedCount);

    if (totalCount == 0) {
        if (fclose(f) != 0) return failMessageSummaryLoad(nullptr, listedCount);
        uiHandler.setMessageCount(0);
        uiHandler.setUnreadCount(0);
        uiHandler.setLastMessagePreview(nullptr);
        if (listedCount != nullptr) *listedCount = 0;
        messageSummariesValid = true;
        return 0;
    }

    int start = MSG_NEWEST_FIRST && totalCount > UI_MSG_LIST_SIZE
                    ? totalCount - UI_MSG_LIST_SIZE
                    : 0;
    int end = start + UI_MSG_LIST_SIZE;
    if (end > totalCount) end = totalCount;

    if (fseek(f, 0, SEEK_SET) != 0) return failMessageSummaryLoad(f, listedCount);
    int validIndex = 0;
    int count = 0;
    int unread = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!parseStoredMessage(line, &parsed)) continue;
        if (validIndex == totalCount - 1) {
            uiHandler.setLastMessagePreview(parsed.text, parsed.address,
                                            findRicComment(parsed.address),
                                            parsed.rssi, parsed.timestamp);
        }

        if (validIndex >= start && validIndex < end) {
            int uiIndex = MSG_NEWEST_FIRST ? end - 1 - validIndex : validIndex - start;
            const char *comment = findRicComment(parsed.address);
            msgFileIndices[uiIndex] = validIndex;
            uiHandler.setMessageSummary(uiIndex, parsed.readFlag != 0, parsed.address,
                                        parsed.rssi, comment, parsed.text, parsed.timestamp);
            if (!parsed.readFlag) unread++;
            count++;
        }
        validIndex++;
    }
    if (ferror(f)) return failMessageSummaryLoad(f, listedCount);
    if (fclose(f) != 0) return failMessageSummaryLoad(nullptr, listedCount);

    ESP_LOGI(TAG_SPIFFS, "loadMessageSummaries: count=%d unread=%d total=%d newest=%d",
             count, unread, totalCount, MSG_NEWEST_FIRST ? 1 : 0);
    uiHandler.setMessageCount(count);
    uiHandler.setUnreadCount(unread);
    if (listedCount != nullptr) *listedCount = count;
    messageSummariesValid = true;
    return totalCount;
}

static int mapMessageFileIndex(int uiIndex) {
    if (uiIndex < 0 || uiIndex >= UI_MSG_LIST_SIZE) return -1;
    return msgFileIndices[uiIndex];
}

// Load full text of a specific message into the UI detail view
static void loadMessageText(int uiIndex) {
    MessageStoreLock lock;
    int fileIndex = mapMessageFileIndex(uiIndex);
    if (fileIndex < 0) return;

    FILE *f = fopen("/spiffs/messages.csv", "r");
    if (f == NULL) return;

    char line[MSG_LINE_LEN];
    int validIndex = 0;
    while (fgets(line, sizeof(line), f)) {
        StoredMessage parsed;
        if (!parseStoredMessage(line, &parsed)) continue;
        if (validIndex == fileIndex) {
            uiHandler.displayMessage(parsed.text, parsed.timestamp);
            break;
        }
        validIndex++;
    }
    fclose(f);
}

// Handle pending actions from the UI state machine
static void handleUIActions() {
    MessageStoreLock lock;
    int msgIndex = -1;
    uint32_t actionGeneration = 0;
    int action = uiHandler.getPendingAction(&msgIndex, &actionGeneration);
    if (action == UI_ACTION_NONE) return;
    const bool usesMessageIndex = action == 100 ||
        action == UI_ACTION_MARK_READ || action == UI_ACTION_MARK_UNREAD ||
        action == UI_ACTION_DELETE_MSG;
    if (usesMessageIndex && !recoverMessageStoreForAction()) {
        ESP_LOGW(TAG_UI, "Discarding message action because storage recovery failed");
        return;
    }
    if (usesMessageIndex && actionGeneration != messageStoreGeneration) {
        ESP_LOGW(TAG_UI, "Discarding stale message action generation=%lu current=%lu",
                 (unsigned long)actionGeneration, (unsigned long)messageStoreGeneration);
        return;
    }

    switch (action) {
    case 100: // Load message text for detail view
        loadMessageText(msgIndex);
        break;

    case UI_ACTION_MARK_READ:
    case UI_ACTION_MARK_UNREAD: {
        int readState = (action == UI_ACTION_MARK_READ) ? 1 : 0;
        int fileIndex = mapMessageFileIndex(msgIndex);
        StoredMessageRewriteResult result = STORED_MESSAGE_REWRITE_INVALID;
        if (fileIndex >= 0 && cancelMessageRestoreForMutation()) {
            result = rewriteStoredMessageInFile(
                &messageFilePaths, fileIndex, false, readState);
            if (result != STORED_MESSAGE_REWRITE_OK) {
                ESP_LOGW(TAG_SPIFFS, "Could not update message index %d", fileIndex);
            }
        }
        loadMessageSummaries();
        noteMessageStoreChanged();
        break;
    }

    case UI_ACTION_DELETE_MSG: {
        int fileIndex = mapMessageFileIndex(msgIndex);
        StoredMessageRewriteResult result = STORED_MESSAGE_REWRITE_INVALID;
        if (fileIndex >= 0 && cancelMessageRestoreForMutation()) {
            result = rewriteStoredMessageInFile(
                &messageFilePaths, fileIndex, true, 0);
            if (result != STORED_MESSAGE_REWRITE_OK) {
                ESP_LOGW(TAG_SPIFFS, "Could not delete message index %d", fileIndex);
            }
        }
        loadMessageSummaries();
        noteMessageStoreChanged();
        break;
    }

    case UI_ACTION_ERASE_ALL: {
        const bool cleared = cancelMessageRestoreForMutation() && clearStoredMessages();
        if (!cleared) ESP_LOGW(TAG_SPIFFS, "Could not clear stored messages");
        loadMessageSummaries();
        noteMessageStoreChanged();
        break;
    }

    case UI_ACTION_FACTORY_RESET:
        remove(MSG_RESTORE_FILE);
        remove(MSG_BACKUP_FILE);
        remove(MSG_TEMP_FILE);
        remove("/spiffs/config.json");
        remove(CUSTOM_RINGTONE_FILE);
        remove(CUSTOM_RINGTONE_TEMP_FILE);
        remove(CUSTOM_RINGTONE_BACKUP_FILE);
        remove(MSG_FILE);
        esp_restart();
        break;

    case UI_ACTION_CALLSIGN_CHANGED: {
        const char *newCs = uiHandler.getEditedCallsign();
        strncpy(CALLSIGN, newCs, 31);
        CALLSIGN[31] = 0;
        saveConfig();
        break;
    }

    case UI_ACTION_RIC_TOGGLED: {
        ESP_LOGI(TAG_MAIN, "RIC_TOGGLED: msgIndex=%d", msgIndex);
        // Map UI index (only counts RICs with address != -1) to rics[] index,
        // then toggle directly on rics[]. No round-trip through UIHandler.
        int uiIdx = msgIndex;
        int ricIdx = -1;
        int count = 0;
        for (int i = 0; i < MAX_RICS; i++) {
            if (rics[i].address != -1) {
                if (count == uiIdx) { ricIdx = i; break; }
                count++;
            }
        }
        ESP_LOGI(TAG_MAIN, "RIC_TOGGLED: mapped uiIdx=%d -> ricIdx=%d", uiIdx, ricIdx);
        if (ricIdx >= 0 && ricIdx < MAX_RICS) {
            rics[ricIdx].enabled = !rics[ricIdx].enabled;
            ESP_LOGI(TAG_MAIN, "RIC toggle: rics[%d] addr=%d enabled=%d",
                     ricIdx, rics[ricIdx].address, rics[ricIdx].enabled);
            ESP_LOGI(TAG_MAIN, "RIC_TOGGLED: calling saveConfig()...");
            saveConfig();
            ESP_LOGI(TAG_MAIN, "RIC_TOGGLED: saveConfig() done, calling loadRicSummaries()...");
            loadRicSummaries(); // refresh UI copy
            ESP_LOGI(TAG_MAIN, "RIC_TOGGLED: done");
        } else {
            ESP_LOGW(TAG_MAIN, "RIC toggle: invalid index uiIdx=%d ricIdx=%d", uiIdx, ricIdx);
        }
        break;
    }

    case UI_ACTION_WIFI_RF_MODE_CHANGED: {
        RadioHandoffState current = getHandoffState();
        RadioHandoffMode requested = static_cast<RadioHandoffMode>(uiHandler.getWifiRfMode());
        applyHandoffMode(requested, current.timeoutSec);
        uiHandler.setWifiEnabled(WIFI_ENABLED);
        ESP_LOGI(TAG_MAIN, "Pager mode selector applied mode=%s",
                 radioHandoffModeName(requested));
        saveConfig();
        break;
    }

    case UI_ACTION_MSG_ORDER_TOGGLED: {
        MSG_NEWEST_FIRST = uiHandler.getMsgNewestFirst();
        saveConfig();
        loadMessageSummaries();
        noteMessageStoreChanged();
        break;
    }

    case UI_ACTION_DEBUG_VERBOSE_CHANGED: {
        DEBUG_VERBOSE = sanitizeVerboseMode(uiHandler.getDebugVerbose());
        sxradio.setVerboseMode(DEBUG_VERBOSE);
        saveConfig();
        break;
    }

    case UI_ACTION_BACKLIGHT_TIME_CHANGED: {
        BACKLIGHT_SLEEP_TIME = sanitizeBacklightSleepTime(uiHandler.getBacklightSleepTime());
        uiHandler.setBacklightSleepTime(BACKLIGHT_SLEEP_TIME);
        saveConfig();
        break;
    }

    case UI_ACTION_DISPLAY_SLEEP_TIME_CHANGED: {
        DISPLAY_SLEEP_TIME = sanitizeDisplaySleepTime(uiHandler.getDisplaySleepTime());
        uiHandler.setDisplaySleepTime(DISPLAY_SLEEP_TIME);
        saveConfig();
        break;
    }

    case UI_ACTION_SCROLL_SPEED_CHANGED: {
        SCROLL_SPEED = sanitizeScrollSpeed(uiHandler.getScrollSpeed());
        uiHandler.setScrollSpeed(static_cast<UIScrollSpeed>(SCROLL_SPEED));
        saveConfig();
        break;
    }
    }
}

void vUITask(void *pvParameters) {
    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG_MAIN, "UITask: WDT add failed, running without watchdog");
    }

    uiHandler.splashScreen();
    vTaskDelay(pdMS_TO_TICKS(3000));

    // Load messages into UI
    uiHandler.setMsgNewestFirst(MSG_NEWEST_FIRST);
    uiHandler.setDebugVerbose(DEBUG_VERBOSE);
    uiHandler.setBacklightSleepTime(BACKLIGHT_SLEEP_TIME);
    uiHandler.setDisplaySleepTime(DISPLAY_SLEEP_TIME);
    uiHandler.setScrollSpeed(static_cast<UIScrollSpeed>(SCROLL_SPEED));
    loadMessageSummaries();
    loadRicSummaries();
    uiHandler.setWifiEnabled(WIFI_ENABLED);
    uiHandler.setWifiState((int)wifiState);
    publishNetworkStatus();
    uiHandler.redraw();

    uint32_t currentTimeS  = 0;
    uint32_t RSSIlastTimeS = 0;
    uint32_t UILastAction  = esp_timer_get_time() / 1000000;
    uint32_t lastBtnTimeMs = 0;
    uint32_t lastButtonPressS = 0;
    bool RSSIdecay         = true;
    struct timeval tv;

    for (;;) {
        esp_task_wdt_reset();
        currentTimeS = esp_timer_get_time() / 1000000;

        // --- Button handling with software debounce ---
        if (btnUpPending || btnOkPending || btnDownPending) {
            uint32_t nowMs = esp_timer_get_time() / 1000;
            if (nowMs - lastBtnTimeMs > DEBOUNCE_MS) {
                lastBtnTimeMs = nowMs;
                if (btnUpPending) {
                    btnUpPending = false;
                    uiHandler.handleButton(UI_BTN_UP);
                }
                if (btnOkPending) {
                    btnOkPending = false;
                    uiHandler.handleButton(UI_BTN_OK);
                }
                if (btnDownPending) {
                    btnDownPending = false;
                    uiHandler.handleButton(UI_BTN_DOWN);
                }
                displayActivityPending = true;
                lastButtonPressS = currentTimeS;
                handleUIActions();
            } else {
                btnUpPending   = false;
                btnOkPending   = false;
                btnDownPending = false;
            }
        }

        // --- Handle pending UI actions (from serial BTN commands too) ---
        handleUIActions();

        if (displayActivityPending) {
            displayActivityPending = false;
            UILastAction = currentTimeS;
            if (uiHandler.sleepFlag) {
                uiHandler.wake();
            } else if (!uiHandler.getBacklightState()) {
                uiHandler.backlight(1);
            }
        }

        // --- Idle timeout: return to idle screen after inactivity ---
        if (lastButtonPressS > 0 &&
            currentTimeS - lastButtonPressS > IDLE_TIMEOUT_S &&
            uiHandler.getState() != UI_STATE_IDLE &&
            uiHandler.getState() != UI_STATE_POPUP_MESSAGE &&
            !uiHandler.isMessageDetailAutoScrollEnabled()) {
            ESP_LOGI(TAG_MAIN, "Idle timeout, returning to idle screen");
            uiHandler.goIdle();
            lastButtonPressS = 0; // prevent repeated triggers
        }

        // --- Display sleep / backlight ---
        const bool splashActive = uiHandler.isSplashActive();
#ifndef DISPLAY_ALWAYS_ON
        if (DISPLAY_SLEEP_TIME > 0 && !splashActive &&
            currentTimeS - UILastAction > (uint32_t)DISPLAY_SLEEP_TIME && !uiHandler.sleepFlag) {
            ESP_LOGI(TAG_MAIN, "UI going to sleep");
            uiHandler.sleep();
        }
#endif
        if (!splashActive && currentTimeS - UILastAction > (uint32_t)BACKLIGHT_SLEEP_TIME && uiHandler.getBacklightState()) {
            uiHandler.backlight(0);
        }

        // --- Redraw on demand ---
        publishNetworkStatus();
        if (uiHandler.getRedrawFlag() > 0) {
            uiHandler.redraw();
            // Push screen update notification to web tool (if connected)
            if (displayReady) {
                serialWrite("EVT:SCREEN\n", 11);
            }
        }

        // --- RSSI update ---
        if (newRSSI) {
            RSSIlastTimeS = currentTimeS;
            uiHandler.setRSSI(RSSI);
            newRSSI   = false;
            RSSIdecay = false;
        }
        if (currentTimeS - RSSIlastTimeS > RSSI_DECAY && !RSSIdecay) {
            uiHandler.setRSSI(-180);
            expireRepeaterName(REPEATER_NAME_SOURCE_RF);
            RSSIdecay = true;
        }

        // --- WiFi state sync (periodic, triggers redraw on change) ---
        {
            static int lastWifiState = -1;
            static bool lastWifiEnabled = false;
            if ((int)wifiState != lastWifiState || WIFI_ENABLED != lastWifiEnabled) {
                lastWifiState = (int)wifiState;
                lastWifiEnabled = WIFI_ENABLED;
                uiHandler.setWifiState((int)wifiState);
                uiHandler.setWifiEnabled(WIFI_ENABLED);
                uiHandler.redraw();
            }
        }

        {
            static uint32_t lastWifiRSSIPollS = 0;
            static int lastWifiRSSI = -180;
            if (!wifiConnected && lastWifiRSSI != -180) {
                lastWifiRSSI = -180;
                uiHandler.setWifiRSSI(-180);
            }
            if (currentTimeS - lastWifiRSSIPollS >= 5) {
                lastWifiRSSIPollS = currentTimeS;
                int measuredRSSI = -180;
                if (wifiConnected) {
                    wifi_ap_record_t apInfo = {};
                    if (esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK) {
                        measuredRSSI = apInfo.rssi;
                    }
                }
                if (measuredRSSI != lastWifiRSSI) {
                    lastWifiRSSI = measuredRSSI;
                    uiHandler.setWifiRSSI(measuredRSSI);
                }
            }
        }

        // --- New message with notifications ---
        MessageNotification notification;
        bool notificationReady = false;
        {
            MessageStoreLock storeLock;
            UIState uiState = uiHandler.getState();
            bool popupActive = uiState == UI_STATE_POPUP_MESSAGE || uiState == UI_STATE_MARK_READ;
            if (popupActive && activeNotification.storeGeneration != messageStoreGeneration) {
                uiHandler.cancelMessagePopup();
                activeNotification = {};
                activePopupPriority = -1;
                popupActive = false;
            }
            if (!popupActive) activePopupPriority = -1;
            const MessageNotification *preempted = popupActive && activePopupPriority >= 0
                                                       ? &activeNotification
                                                       : NULL;
            if ((!popupActive || activePopupPriority >= 0) &&
                takeMessageNotification(&notification, activePopupPriority, preempted)) {
                activeNotification = notification;
                activePopupPriority = notification.priority;
                notificationReady = true;
            }
        }
        if (notificationReady) {
            // Trigger enabled notification methods without blocking store mutations.
            uint8_t mask = notification.mask;

            if (mask & NOTIFY_BUZZER) {
                playNotificationRingtone(&notification);
            }
            if (mask & NOTIFY_VIBRATE) {
                runNotificationPattern(VIBRATOR, vibrationPatterns, vibrationPatternLengths,
                                       notification.vibration);
            }
            if (mask & NOTIFY_FLASH) {
                for (int f = 0; f < SCREEN_FLASH_COUNT; f++) {
                    uiHandler.backlight(0);
                    vTaskDelay(pdMS_TO_TICKS(SCREEN_FLASH_MS));
                    uiHandler.backlight(1);
                    vTaskDelay(pdMS_TO_TICKS(SCREEN_FLASH_MS));
                }
            }

            // The store may have changed during the notification patterns. Publish
            // the popup only if this exact notification is still current.
            MessageStoreLock storeLock;
            if (notification.storeGeneration == messageStoreGeneration &&
                activeNotification.sequence == notification.sequence &&
                activeNotification.storeGeneration == messageStoreGeneration) {
                uiHandler.displayMessage(notification.text);
                uiHandler.showMessagePopup(notification.text, notification.messageIndex);
            } else {
                activeNotification = {};
                activePopupPriority = -1;
            }
        }

        // --- XTIME received ---
        if (gotXTIME) {
            uiHandler.setXTIME(true);
            gotXTIME = false;
        }

        // --- Clock update every minute ---
        gettimeofday(&tv, NULL);
        if (tv.tv_sec % 60 == 0) {
            uiHandler.redraw();
            if (displayReady) {
                serialWrite("EVT:SCREEN\n", 11);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

// Process an incoming message — shared by radio, WiFi, bridge HTTP and SIM_MSG.
// Returns true if the address matched a configured RIC or a special sync RIC.
static bool processIncomingMessageLocked(int addr, int rssi, const char *incomingMessage, time_t timestamp, bool fromPush) {
    if (fromPush && !WIFI_ENABLED) {
        if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
            ESP_LOGI(TAG_RADIO, "Ignoring push message while WiFi transport is disabled");
        }
        return false;
    }
    address = addr;
    if (rssi != -1) {
        RSSI = rssi;
        newRSSI = true;
    }
    if (timestamp <= 0 && clockValid) timestamp = time(NULL);
    if (timestamp < 0) timestamp = 0;

    if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
        ESP_LOGI(TAG_RADIO, "Msg from %d (RSSI %d): %s", address, rssi, incomingMessage);
    }

    if (address == XTIME_ADDRESS) {
        setTime(incomingMessage, fromPush, timestamp);
    }

    if (address == REPEATER_NAME_SYNC_RIC) {
        RepeaterNameSource source = fromPush ? REPEATER_NAME_SOURCE_WIFI : REPEATER_NAME_SOURCE_RF;
        RepeaterNameUpdate update = repeaterNameUpdate(&repeaterNameState, incomingMessage, source);
        if (update == REPEATER_NAME_UPDATE_INVALID) {
            ESP_LOGW(TAG_RADIO, "Ignoring empty repeater-name sync payload for RIC=%d", address);
        } else if (update == REPEATER_NAME_UPDATE_CHANGED) {
            networkStatusPending = true;
            ESP_LOGI(TAG_RADIO, "Repeater name updated from %s: %s",
                     fromPush ? "WiFi" : "RF", repeaterNameState.name);
        }
        return true; // Status only: do not store, notify, or wake the display.
    }

    for (int i = 0; i < MAX_RICS; i++) {
        if (rics[i].address == address && rics[i].address != -1) {
            ESP_LOGI(TAG_RADIO, "Address matched slot %d (en=%d no=%d, '%s')",
                     i, rics[i].enabled, rics[i].notify, rics[i].comment);

            if (!rics[i].enabled) {
                ESP_LOGI(TAG_RADIO, "RIC disabled, ignoring message");
                return true; // matched but disabled
            }

            if (address != XTIME_ADDRESS) displayActivityPending = true;

            StoredMessage stored = {};
            stored.readFlag = 0;
            stored.address = address;
            stored.rssi = rssi;
            stored.timestamp = (long)timestamp;
            strncpy(stored.text, incomingMessage, sizeof(stored.text) - 1);

            // Store unread, replacing the oldest valid row when all 256 slots
            // are full. A staged restore blocks competing mutations rather
            // than being deleted; an unavailable store cannot accept radio data.
            const bool storeOk = cancelMessageRestoreForMutation() &&
                recoverMessageStoreForAction() &&
                appendStoredMessageToFile(&messageFilePaths, &stored);
            if (!storeOk) {
                ESP_LOGE(TAG_SPIFFS, "Could not store message for RIC=%d", address);
            }

            // Push message event to web tool
            {
                char escapedText[STORED_MESSAGE_TEXT_MAX * 2 + 1];
                char evtBuf[STORED_MESSAGE_ROW_MAX + 160];
                if (escapeStoredMessageText(escapedText, sizeof(escapedText), stored.text) >= 0) {
                    int evtLen = snprintf(evtBuf, sizeof(evtBuf),
                        "EVT:MSG3,%d,%d,%.31s,%ld,%s\n",
                        address, rssi, rics[i].comment, (long)timestamp, escapedText);
                    if (evtLen > 0 && evtLen < (int)sizeof(evtBuf)) {
                        serialWrite(evtBuf, (size_t)evtLen);
                    }
                }
            }

            int listedCount = 0;
            int totalCount = loadMessageSummaries(&listedCount);
            // A failed commit may already have replaced current. Always
            // invalidate old indices/generations after a storage attempt.
            noteMessageStoreChanged();

            // Trigger notifications if enabled for this RIC
            if (rics[i].notify) {
                MessageNotification notification = {};
                snprintf(notification.text, sizeof(notification.text), "%d: %.500s", address, incomingMessage);
                notification.messageIndex = -1;
                if (storeOk && listedCount > 0) {
                    if (MSG_NEWEST_FIRST) {
                        notification.messageIndex = 0;
                    } else if (totalCount <= UI_MSG_LIST_SIZE) {
                        notification.messageIndex = listedCount - 1;
                    }
                }
                notification.mask = 0;
                notification.priority = rics[i].priority;
                notification.ringtone = rics[i].ringtone;
                notification.vibration = rics[i].vibration;
                if (rics[i].ringtone >= CUSTOM_RINGTONE_FIRST && rics[i].ringtone <= NOTIFICATION_RINGTONE_MAX) {
                    notification.melody = customRingtones[rics[i].ringtone - CUSTOM_RINGTONE_FIRST].melody;
                }
                if (rics[i].notifyVibrate) notification.mask |= NOTIFY_VIBRATE;
                if (rics[i].notifyBuzzer)  notification.mask |= NOTIFY_BUZZER;
                if (rics[i].notifyFlash)   notification.mask |= NOTIFY_FLASH;

                if (!submitMessageNotification(&notification)) {
                    ESP_LOGW(TAG_RADIO, "Notification queue unavailable or full; message stored without popup");
                }
            }
            return true;
        }
    }
    return false; // no matching RIC
}

static bool processIncomingMessage(int addr, int rssi, const char *incomingMessage, time_t timestamp = 0, bool fromPush = false) {
    MessageStoreLock lock;
    return processIncomingMessageLocked(addr, rssi, incomingMessage, timestamp, fromPush);
}

// ============================================================
// WiFi / DAPNET / ntfy
// ============================================================

static void wifiEventHandler(void *arg, esp_event_base_t eventBase,
                             int32_t eventId, void *eventData) {
    if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_DISCONNECTED) {
        wifiConnected = false;
        expireRepeaterName(REPEATER_NAME_SOURCE_WIFI);
        ntpTimeAvailable = false;
        xEventGroupSetBits(wifiEventGroup, WIFI_FAIL_BIT);
    } else if (eventBase == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
        ntpTimeAvailable = false;
        wifiConnected = true;
        xEventGroupClearBits(wifiEventGroup, WIFI_FAIL_BIT);
        xEventGroupSetBits(wifiEventGroup, WIFI_CONNECTED_BIT);
    }
}

static void loadDapnetLastFetch() {
    FILE *f = fopen(DAPNET_LAST_FILE, "r");
    if (f != NULL) {
        char buf[32] = {0};
        if (fgets(buf, sizeof(buf), f) != NULL) {
            lastDapnetFetch = (time_t)atol(buf);
        }
        fclose(f);
    }
}

static void saveDapnetLastFetch() {
    FILE *f = fopen(DAPNET_LAST_FILE, "w");
    if (f != NULL) {
        fprintf(f, "%ld\n", (long)lastDapnetFetch);
        fclose(f);
    }
}

// HTTP event handler — collect response data into a static buffer
#define DAPNET_RESP_MAX 8192
static char dapnetRespBuf[DAPNET_RESP_MAX];
static int dapnetRespLen = 0;

static esp_err_t dapnetHttpEventHandler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        int copyLen = evt->data_len;
        if (dapnetRespLen + copyLen > DAPNET_RESP_MAX - 1) {
            copyLen = DAPNET_RESP_MAX - 1 - dapnetRespLen;
        }
        if (copyLen > 0) {
            memcpy(dapnetRespBuf + dapnetRespLen, evt->data, copyLen);
            dapnetRespLen += copyLen;
            dapnetRespBuf[dapnetRespLen] = 0;
        }
    }
    return ESP_OK;
}

// Parse ISO 8601 timestamp ("2026-12-20T10:00:00Z") to Unix time
static time_t parseIso8601(const char *str) {
    struct tm tm = {};
    int year, mon, day, hour, min, sec;
    if (sscanf(str, "%d-%d-%dT%d:%d:%d", &year, &mon, &day, &hour, &min, &sec) == 6) {
        tm.tm_year = year - 1900;
        tm.tm_mon = mon - 1;
        tm.tm_mday = day;
        tm.tm_hour = hour;
        tm.tm_min = min;
        tm.tm_sec = sec;
        return utcTimeFromTm(&tm);
    }
    return 0;
}

static uint32_t hashNtfyConfig() {
    uint32_t hash = 2166136261u;
    const char *fields[] = { NTFY_URL, NTFY_TOPIC, NTFY_USER };
    for (int i = 0; i < 3; i++) {
        for (const unsigned char *p = (const unsigned char *)fields[i]; *p; p++) {
            hash ^= *p;
            hash *= 16777619u;
        }
        hash ^= 0xffu;
        hash *= 16777619u;
    }
    return hash;
}

static void saveNtfyState() {
    FILE *f = fopen(NTFY_LAST_FILE, "w");
    if (f == NULL) return;
    fprintf(f, "%08x\n%s\n%ld\n", (unsigned int)ntfyStateHash, ntfyLastId, (long)ntfyBaseline);
    fclose(f);
}

static void loadNtfyState() {
    ntfyStateHash = hashNtfyConfig();
    ntfyLastId[0] = 0;
    ntfyBaseline = 0;
    bool valid = false;
    FILE *f = fopen(NTFY_LAST_FILE, "r");
    if (f != NULL) {
        char line[NTFY_ID_MAX];
        unsigned int storedHash = 0;
        if (fgets(line, sizeof(line), f) != NULL && sscanf(line, "%x", &storedHash) == 1 &&
            storedHash == ntfyStateHash) {
            valid = true;
            if (fgets(ntfyLastId, sizeof(ntfyLastId), f) != NULL) {
                ntfyLastId[strcspn(ntfyLastId, "\r\n")] = 0;
            }
            if (fgets(line, sizeof(line), f) != NULL) {
                ntfyBaseline = (time_t)atol(line);
            }
        }
        fclose(f);
    }
    if (!valid) {
        ntfyLastId[0] = 0;
        ntfyBaseline = 0;
        saveNtfyState();
    }
}

static void resetNtfyStateForConfig() {
    uint32_t hash = hashNtfyConfig();
    if (hash == ntfyStateHash) return;
    ntfyStateHash = hash;
    ntfyLastId[0] = 0;
    ntfyBaseline = 0;
    saveNtfyState();
}

static bool urlEncodeComponent(const char *input, char *output, size_t outputSize) {
    static const char hex[] = "0123456789ABCDEF";
    size_t out = 0;
    for (const unsigned char *p = (const unsigned char *)input; *p; p++) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        size_t needed = unreserved ? 1 : 3;
        if (out + needed + 1 > outputSize) return false;
        if (unreserved) {
            output[out++] = (char)c;
        } else {
            output[out++] = '%';
            output[out++] = hex[c >> 4];
            output[out++] = hex[c & 0x0f];
        }
    }
    if (out + 1 > outputSize) return false;
    output[out] = 0;
    return true;
}

static bool findRicInText(const char *text, int *ric) {
    if (text == NULL) return false;
    for (const char *p = text; *p; p++) {
        if (p > text && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
        if (strncasecmp(p, "RIC", 3) != 0) continue;
        const char *q = p + 3;
        while (*q == ' ' || *q == '\t' || *q == ':' || *q == '#') q++;
        if (!isdigit((unsigned char)*q)) continue;
        char *end = NULL;
        long value = strtol(q, &end, 10);
        if (end == q || value < 0 || value > POCSAG_MAX_RIC) continue;
        *ric = (int)value;
        return true;
    }
    return false;
}

typedef enum {
    NTFY_PARSE_OK,
    NTFY_PARSE_INVALID,
    NTFY_PARSE_TOO_LARGE,
    NTFY_PARSE_NO_RIC,
} NtfyParseStatus;

typedef struct {
    char id[NTFY_ID_MAX];
    char text[STORED_MESSAGE_TEXT_MAX];
    int ric;
    time_t timestamp;
} NtfyMessage;

static const char *jsonStringValue(cJSON *root, const char *key) {
    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item == NULL || !cJSON_IsString(item) || item->valuestring == NULL) return NULL;
    return item->valuestring;
}

static bool jsonRicValue(cJSON *root, int *ric) {
    cJSON *extra = cJSON_GetObjectItem(root, "extra");
    if (extra == NULL || !cJSON_IsObject(extra)) return false;
    cJSON *item = cJSON_GetObjectItem(extra, "ric");
    if (item == NULL || !cJSON_IsNumber(item)) return false;
    int value = item->valueint;
    if (value < 0 || value > POCSAG_MAX_RIC || item->valuedouble != (double)value) return false;
    *ric = value;
    return true;
}

static bool isNtfyTransportFooter(const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (strncasecmp(line, "RIC", 3) != 0) return false;
    int ric = 0;
    return findRicInText(line, &ric) &&
           strstr(line, "function") != NULL && strstr(line, "UTC") != NULL;
}

static size_t ntfyMessageTextLength(const char *text) {
    const char *line = text;
    bool firstLine = true;
    while (true) {
        const char *newline = strchr(line, '\n');
        if (!firstLine && isNtfyTransportFooter(line)) {
            size_t length = (size_t)(line - text);
            if (length > 0 && text[length - 1] == '\n') length--;
            if (length > 0 && text[length - 1] == '\r') length--;
            return length;
        }
        if (newline == NULL) break;
        line = newline + 1;
        firstLine = false;
    }
    return strlen(text);
}

static bool copyNtfyMessageText(char *destination, size_t destinationSize,
                                const char *source, size_t length) {
    size_t outputLength = 0;
    for (size_t i = 0; i < length; i++) {
        char c = source[i];
        if (c == '\r') {
            if (i + 1 < length && source[i + 1] == '\n') i++;
            c = '\n';
        }
        if (outputLength + 1 >= destinationSize) return false;
        destination[outputLength++] = c;
    }
    destination[outputLength] = 0;
    return true;
}

static NtfyParseStatus parseNtfyMessage(cJSON *root, NtfyMessage *out) {
    memset(out, 0, sizeof(*out));
    out->ric = -1;
    if (root == NULL || !cJSON_IsObject(root)) return NTFY_PARSE_INVALID;
    const char *event = jsonStringValue(root, "event");
    if (event == NULL || strcmp(event, "message") != 0) return NTFY_PARSE_INVALID;
    const char *id = jsonStringValue(root, "id");
    if (id == NULL || id[0] == 0 || strlen(id) >= sizeof(out->id)) return NTFY_PARSE_INVALID;
    strcpy(out->id, id);

    cJSON *timeItem = cJSON_GetObjectItem(root, "time");
    if (timeItem != NULL && cJSON_IsNumber(timeItem)) {
        out->timestamp = (time_t)timeItem->valuedouble;
    }

    const char *body = jsonStringValue(root, "message");
    if (body == NULL) return NTFY_PARSE_INVALID;
    const char *trimmed = body;
    while (isspace((unsigned char)*trimmed)) trimmed++;
    cJSON *nested = NULL;
    cJSON *payload = root;
    const char *text = body;
    if (*trimmed == '{') {
        nested = cJSON_Parse(trimmed);
        if (nested != NULL && cJSON_IsObject(nested)) {
            const char *nestedText = jsonStringValue(nested, "message");
            if (nestedText != NULL) {
                payload = nested;
                text = nestedText;
            }
        }
    }
    if (text == NULL) {
        if (nested != NULL) cJSON_Delete(nested);
        return NTFY_PARSE_INVALID;
    }

    if (!jsonRicValue(payload, &out->ric) && payload != root) {
        jsonRicValue(root, &out->ric);
    }

    cJSON *extra = cJSON_GetObjectItem(payload, "extra");
    const char *receivedAt = extra != NULL ? jsonStringValue(extra, "received_at") : NULL;
    if (receivedAt != NULL) {
        time_t parsedTime = parseIso8601(receivedAt);
        if (parsedTime > 0) out->timestamp = parsedTime;
    }

    if (out->ric < 0) {
        const char *keys[] = { "title", "footer" };
        for (int i = 0; i < 2 && out->ric < 0; i++) {
            if (findRicInText(jsonStringValue(payload, keys[i]), &out->ric)) break;
            if (payload != root) findRicInText(jsonStringValue(root, keys[i]), &out->ric);
        }
    }
    if (out->ric < 0) findRicInText(text, &out->ric);

    size_t textLen = ntfyMessageTextLength(text);
    if (!copyNtfyMessageText(out->text, sizeof(out->text), text, textLen)) {
        if (nested != NULL) cJSON_Delete(nested);
        return NTFY_PARSE_TOO_LARGE;
    }
    if (nested != NULL) cJSON_Delete(nested);
    return out->ric >= 0 ? NTFY_PARSE_OK : NTFY_PARSE_NO_RIC;
}

static char ntfyRespBuf[NTFY_RESP_MAX];
static int ntfyRespLen = 0;
static bool ntfyRespOverflow = false;

static esp_err_t ntfyHttpEventHandler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        int remaining = NTFY_RESP_MAX - 1 - ntfyRespLen;
        int copyLen = evt->data_len;
        if (copyLen > remaining) {
            copyLen = remaining;
            ntfyRespOverflow = true;
        }
        if (copyLen > 0) {
            memcpy(ntfyRespBuf + ntfyRespLen, evt->data, copyLen);
            ntfyRespLen += copyLen;
            ntfyRespBuf[ntfyRespLen] = 0;
        }
        if (evt->data_len > remaining) ntfyRespOverflow = true;
    }
    return ESP_OK;
}

static int processNtfyResponse(char *buffer) {
    int processed = 0;
    bool stateChanged = false;
    char *saveptr = NULL;
    char *line = strtok_r(buffer, "\n", &saveptr);
    while (line != NULL) {
        size_t lineLen = strlen(line);
        if (lineLen > 0 && line[lineLen - 1] == '\r') line[lineLen - 1] = 0;
        if (line[0] != 0) {
            cJSON *root = cJSON_Parse(line);
            if (root == NULL) {
                ESP_LOGW(TAG_WIFI, "Invalid JSON line in ntfy response");
            } else {
                NtfyMessage msg;
                NtfyParseStatus status = parseNtfyMessage(root, &msg);
                if (status == NTFY_PARSE_OK && strcmp(msg.id, ntfyLastId) != 0) {
                    bool matched = processIncomingMessage(msg.ric, -1, msg.text, msg.timestamp, true);
                    ntfyMessageCount++;
                    processed++;
                    ESP_LOGI(TAG_WIFI, "ntfy RIC %d: %s", msg.ric, matched ? "matched" : "ignored");
                } else if (status != NTFY_PARSE_OK && msg.id[0] != 0) {
                    ESP_LOGW(TAG_WIFI, "Skipping ntfy message %.32s (status %d)", msg.id, status);
                }
                if (msg.id[0] != 0 && strcmp(msg.id, ntfyLastId) != 0) {
                    strcpy(ntfyLastId, msg.id);
                    stateChanged = true;
                }
                cJSON_Delete(root);
            }
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }
    if (stateChanged) saveNtfyState();
    return processed;
}

static bool base64Encode(const char *input, char *output, size_t outputSize) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t inputLen = strlen(input);
    size_t out = 0;
    for (size_t i = 0; i < inputLen; i += 3) {
        uint32_t triple = (uint8_t)input[i] << 16;
        if (i + 1 < inputLen) triple |= (uint8_t)input[i + 1] << 8;
        if (i + 2 < inputLen) triple |= (uint8_t)input[i + 2];
        char encoded[4] = {
            alphabet[(triple >> 18) & 0x3f],
            alphabet[(triple >> 12) & 0x3f],
            (i + 1 < inputLen) ? alphabet[(triple >> 6) & 0x3f] : '=',
            (i + 2 < inputLen) ? alphabet[triple & 0x3f] : '='
        };
        if (out + 5 > outputSize) return false;
        memcpy(output + out, encoded, 4);
        out += 4;
    }
    if (out + 1 > outputSize) return false;
    output[out] = 0;
    return true;
}

static esp_err_t setNtfyBasicAuth(esp_http_client_handle_t client) {
    if (NTFY_USER[0] == 0 && NTFY_PASS[0] == 0) return ESP_OK;
    char auth[NTFY_USER_MAX + NTFY_PASS_MAX + 2];
    snprintf(auth, sizeof(auth), "%s:%s", NTFY_USER, NTFY_PASS);
    char encoded[((NTFY_USER_MAX + NTFY_PASS_MAX + 2) * 4) / 3 + 8];
    if (!base64Encode(auth, encoded, sizeof(encoded))) return ESP_FAIL;
    char header[sizeof(encoded) + 8];
    snprintf(header, sizeof(header), "Basic %s", encoded);
    return esp_http_client_set_header(client, "Authorization", header);
}

static char ntfyRequestUrl[NTFY_URL_MAX + NTFY_TOPIC_MAX * 3 + NTFY_ID_MAX * 3 + 64];

static int fetchNtfyMessages() {
    ntfyLastError = 0;
    resetNtfyStateForConfig();
    if (!NTFY_ENABLED || !WIFI_ENABLED || !wifiConnected) return -1;
    if ((strncmp(NTFY_URL, "http://", 7) != 0 && strncmp(NTFY_URL, "https://", 8) != 0) ||
        NTFY_TOPIC[0] == 0) {
        ESP_LOGE(TAG_WIFI, "ntfy URL and topic are required");
        ntfyLastError = -1;
        return -1;
    }
    if ((NTFY_USER[0] != 0 || NTFY_PASS[0] != 0) && strncmp(NTFY_URL, "https://", 8) != 0) {
        ESP_LOGE(TAG_WIFI, "ntfy credentials require HTTPS");
        ntfyLastError = -1;
        return -1;
    }
    if (ntfyLastId[0] == 0 && ntfyBaseline <= 0) {
        if (!clockValid) {
            ESP_LOGW(TAG_WIFI, "Valid time is required for the initial ntfy baseline");
            ntfyLastError = -1;
            return -1;
        }
        ntfyBaseline = time(NULL);
        saveNtfyState();
    }

    char topic[NTFY_TOPIC_MAX * 3];
    char since[NTFY_ID_MAX * 3];
    if (!urlEncodeComponent(NTFY_TOPIC, topic, sizeof(topic))) {
        ntfyLastError = -1;
        return -1;
    }
    if (ntfyLastId[0] != 0) {
        if (!urlEncodeComponent(ntfyLastId, since, sizeof(since))) {
            ntfyLastError = -1;
            return -1;
        }
    } else {
        snprintf(since, sizeof(since), "%ld", (long)ntfyBaseline);
    }

    size_t baseLen = strlen(NTFY_URL);
    while (baseLen > 0 && NTFY_URL[baseLen - 1] == '/') baseLen--;
    int urlLen = snprintf(ntfyRequestUrl, sizeof(ntfyRequestUrl), "%.*s/%s/json?poll=1&since=%s",
                          (int)baseLen, NTFY_URL, topic, since);
    if (urlLen < 0 || urlLen >= (int)sizeof(ntfyRequestUrl)) {
        ntfyLastError = -1;
        return -1;
    }

    ntfyRespLen = 0;
    ntfyRespBuf[0] = 0;
    ntfyRespOverflow = false;
    esp_http_client_config_t config = {};
    config.url = ntfyRequestUrl;
    config.event_handler = ntfyHttpEventHandler;
    config.timeout_ms = 15000;
    config.buffer_size = 1024;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ntfyLastError = -1;
        return -1;
    }
    esp_err_t err = esp_http_client_set_method(client, HTTP_METHOD_GET);
    if (err == ESP_OK) err = esp_http_client_set_header(client, "Accept", "application/x-ndjson");
    if (err == ESP_OK) err = setNtfyBasicAuth(client);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        ntfyLastError = (int)err;
        return -1;
    }

    err = esp_http_client_perform(client);
    int statusCode = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    ntfyLastPoll = time(NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "ntfy poll failed: %d", err);
        ntfyLastError = (int)err;
        return -1;
    }
    if (statusCode != 200) {
        ESP_LOGE(TAG_WIFI, "ntfy poll HTTP status %d", statusCode);
        ntfyLastError = statusCode;
        return -1;
    }
    if (ntfyRespOverflow) {
        char *lastNewline = strrchr(ntfyRespBuf, '\n');
        if (lastNewline == NULL) {
            ESP_LOGE(TAG_WIFI, "ntfy response has no complete JSON line");
            ntfyLastError = -1;
            return -1;
        }
        *lastNewline = 0;
        ESP_LOGW(TAG_WIFI, "ntfy response truncated; processing complete lines");
    }

    int count = processNtfyResponse(ntfyRespBuf);
    ESP_LOGI(TAG_WIFI, "ntfy poll complete: %d new messages", count);
    return count;
}

static bool ntfyPowerSaveAttempted = false;

static void configureNtfyPowerSave() {
    if (ntfyPowerSaveAttempted) return;
    ntfyPowerSaveAttempted = true;
    esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG_WIFI, "WiFi modem sleep unavailable (%d); ntfy polling remains active", err);
    } else {
        ESP_LOGI(TAG_WIFI, "WiFi modem sleep enabled for ntfy polling");
    }
}

// TODO: Revisit WiFi polling handover. Unfiltered GET /api/calls returns 403
// for this non-admin DAPNET account. Requires read-all permission or a
// companion bridge that filters calls and pushes them to the pager.
// Fetch DAPNET messages via HTTP API and process new ones.
// Returns number of new messages processed, or -1 on error.
static int fetchDapnetMessages() {
    if (!WIFI_ENABLED || !wifiConnected) return -1;
    if (strlen(DAPNET_USER) == 0 || strlen(DAPNET_PASS) == 0) {
        ESP_LOGW(TAG_WIFI, "DAPNET credentials not set");
        return -1;
    }

    dapnetRespLen = 0;
    dapnetRespBuf[0] = 0;

    // Build Basic Auth header
    char authStr[DAPNET_USER_MAX + DAPNET_PASS_MAX + 2];
    snprintf(authStr, sizeof(authStr), "%s:%s", DAPNET_USER, DAPNET_PASS);

    // Base64 encode for Basic Auth
    // Simple base64 encoding (standard alphabet)
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char b64Auth[((DAPNET_USER_MAX + DAPNET_PASS_MAX + 2) * 4) / 3 + 8];
    int b64Len = 0;
    int authLen = strlen(authStr);
    for (int i = 0; i < authLen; i += 3) {
        uint32_t triple = (uint8_t)authStr[i] << 16;
        if (i + 1 < authLen) triple |= (uint8_t)authStr[i + 1] << 8;
        if (i + 2 < authLen) triple |= (uint8_t)authStr[i + 2];
        b64Auth[b64Len++] = b64[(triple >> 18) & 0x3F];
        b64Auth[b64Len++] = b64[(triple >> 12) & 0x3F];
        b64Auth[b64Len++] = (i + 1 < authLen) ? b64[(triple >> 6) & 0x3F] : '=';
        b64Auth[b64Len++] = (i + 2 < authLen) ? b64[triple & 0x3F] : '=';
    }
    b64Auth[b64Len] = 0;

    char authHeader[192];
    snprintf(authHeader, sizeof(authHeader), "Basic %s", b64Auth);

    esp_http_client_config_t config = {};
    config.url = DAPNET_API_URL;
    config.event_handler = dapnetHttpEventHandler;
    config.timeout_ms = 10000;
    config.buffer_size = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG_WIFI, "HTTP client init failed");
        return -1;
    }

    esp_err_t headerErr = esp_http_client_set_method(client, HTTP_METHOD_GET);
    if (headerErr == ESP_OK) {
        headerErr = esp_http_client_set_header(client, "Authorization", authHeader);
    }
    if (headerErr == ESP_OK) {
        headerErr = esp_http_client_set_header(client, "Accept", "application/json");
    }
    if (headerErr != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "Failed to set HTTP request headers: %d", headerErr);
        esp_http_client_cleanup(client);
        return -1;
    }

    ESP_LOGI(TAG_WIFI, "Fetching DAPNET calls...");
    esp_err_t err = esp_http_client_perform(client);
    int statusCode = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || statusCode != 200) {
        ESP_LOGE(TAG_WIFI, "HTTP request failed: err=%d status=%d", err, statusCode);
        if (dapnetRespLen > 0) {
            ESP_LOGE(TAG_WIFI, "HTTP response: %.300s", dapnetRespBuf);
        }
        if (statusCode == 401) {
            ESP_LOGE(TAG_WIFI, "DAPNET rejected the username or password");
        } else if (statusCode == 403) {
            ESP_LOGE(TAG_WIFI, "DAPNET denied read permission for /api/calls");
        }
        return -1;
    }

    ESP_LOGI(TAG_WIFI, "Got %d bytes, parsing...", dapnetRespLen);

    cJSON *root = cJSON_Parse(dapnetRespBuf);
    if (root == NULL || !cJSON_IsArray(root)) {
        ESP_LOGE(TAG_WIFI, "JSON parse failed");
        if (root) cJSON_Delete(root);
        return -1;
    }

    int newCount = 0;
    time_t newestTimestamp = lastDapnetFetch;
    int arraySize = cJSON_GetArraySize(root);

    for (int i = 0; i < arraySize; i++) {
        cJSON *call = cJSON_GetArrayItem(root, i);
        if (call == NULL) continue;

        // Get timestamp for dedup
        cJSON *createdAt = cJSON_GetObjectItem(call, "created_at");
        if (createdAt == NULL) createdAt = cJSON_GetObjectItem(call, "timestamp");
        time_t callTime = 0;
        if (createdAt != NULL && cJSON_IsString(createdAt)) {
            callTime = parseIso8601(createdAt->valuestring);
        }

        // Skip already-fetched messages
        if (callTime > 0 && callTime <= lastDapnetFetch) continue;
        if (callTime > newestTimestamp) newestTimestamp = callTime;

        // Get message text
        cJSON *text = cJSON_GetObjectItem(call, "data");
        if (text == NULL) text = cJSON_GetObjectItem(call, "text");
        if (text == NULL || !cJSON_IsString(text)) continue;

        // Get RICs from recipients
        cJSON *recipients = cJSON_GetObjectItem(call, "recipients");
        if (recipients == NULL) continue;
        cJSON *pocsag = cJSON_GetObjectItem(recipients, "pocsag");
        if (pocsag == NULL || !cJSON_IsArray(pocsag)) continue;

        int ricCount = cJSON_GetArraySize(pocsag);
        for (int j = 0; j < ricCount; j++) {
            cJSON *ricObj = cJSON_GetArrayItem(pocsag, j);
            if (ricObj == NULL) continue;
            cJSON *ric = cJSON_GetObjectItem(ricObj, "ric");
            if (ric == NULL || !cJSON_IsNumber(ric)) continue;

            int ricAddr = ric->valueint;
            // Sync traffic does not need a normal enabled ADDRESSES slot.
            bool matched = ricAddr == REPEATER_NAME_SYNC_RIC;
            for (int k = 0; !matched && k < MAX_RICS; k++) {
                if (rics[k].address == ricAddr && rics[k].address != -1 && rics[k].enabled) {
                    matched = true;
                }
            }
            if (matched) {
                if (DEBUG_VERBOSE == RADIO_VERBOSE_RIC) {
                    ESP_LOGI(TAG_WIFI, "DAPNET msg for RIC %d", ricAddr);
                } else if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
                    ESP_LOGI(TAG_WIFI, "DAPNET msg for RIC %d: %.50s", ricAddr, text->valuestring);
                }
                // Use -1 as RSSI to indicate DAPNET source (no RF RSSI)
                processIncomingMessage(ricAddr, -1, text->valuestring, callTime, true);
                newCount++;
            }
        }
    }

    cJSON_Delete(root);

    // Update last fetch timestamp
    if (newestTimestamp > lastDapnetFetch) {
        lastDapnetFetch = newestTimestamp;
        saveDapnetLastFetch();
    }

    ESP_LOGI(TAG_WIFI, "DAPNET fetch complete: %d new messages", newCount);
    return newCount;
}

// Scan for known WiFi networks. Returns index of first match, or -1.
static int scanForKnownNetworks() {
    wifiState = WIFI_STATE_SCANNING;

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGE(TAG_WIFI, "WiFi start failed: %d", err);
        wifiState = WIFI_STATE_ERROR;
        return -1;
    }

    vTaskDelay(pdMS_TO_TICKS(500));

    wifi_scan_config_t scanConfig = {};
    scanConfig.show_hidden = false;
    scanConfig.scan_type = WIFI_SCAN_TYPE_ACTIVE;

    err = esp_wifi_scan_start(&scanConfig, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "WiFi scan failed: %d", err);
        wifiState = WIFI_STATE_ERROR;
        return -1;
    }

    uint16_t apCount = 0;
    esp_wifi_scan_get_ap_num(&apCount);
    if (apCount == 0) {
        ESP_LOGI(TAG_WIFI, "No networks found");
        return -1;
    }

    // Allocate scan results
    wifi_ap_record_t *apRecords = (wifi_ap_record_t *)calloc(apCount, sizeof(wifi_ap_record_t));
    if (apRecords == NULL) {
        ESP_LOGE(TAG_WIFI, "Failed to allocate scan results");
        return -1;
    }

    err = esp_wifi_scan_get_ap_records(&apCount, apRecords);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "Failed to get scan records: %d", err);
        free(apRecords);
        return -1;
    }

    int matchIdx = -1;
    for (int i = 0; i < apCount && matchIdx < 0; i++) {
        for (int j = 0; j < MAX_WIFI_NETWORKS; j++) {
            if (strlen(wifiNetworks[j].ssid) > 0 &&
                strcmp((char *)apRecords[i].ssid, wifiNetworks[j].ssid) == 0) {
                ESP_LOGI(TAG_WIFI, "Found known network: %s (slot %d)",
                         wifiNetworks[j].ssid, j);
                matchIdx = j;
                break;
            }
        }
    }

    free(apRecords);
    return matchIdx;
}

// Connect to a known network by index. Returns true on success.
static bool connectToNetwork(int netIdx) {
    if (!WIFI_ENABLED) return false;

    wifiState = WIFI_STATE_CONNECTING;
    wifiConnected = false;
    expireRepeaterName(REPEATER_NAME_SOURCE_WIFI);

    wifi_config_t wifiConfig = {};
    strncpy((char *)wifiConfig.sta.ssid, wifiNetworks[netIdx].ssid, WIFI_SSID_MAX - 1);
    strncpy((char *)wifiConfig.sta.password, wifiNetworks[netIdx].password, WIFI_PASS_MAX - 1);

    xEventGroupClearBits(wifiEventGroup, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifiConfig);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "WiFi set config failed: %d", err);
        wifiState = WIFI_STATE_ERROR;
        return false;
    }

    ESP_LOGI(TAG_WIFI, "Connecting to %s...", wifiNetworks[netIdx].ssid);
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "WiFi connect failed: %d", err);
        wifiState = WIFI_STATE_ERROR;
        return false;
    }

    // Wait for connection (max 15 seconds)
    EventBits_t bits = xEventGroupWaitBits(wifiEventGroup,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_CONFIG_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));

    if ((bits & WIFI_CONNECTED_BIT) && WIFI_ENABLED) {
        ESP_LOGI(TAG_WIFI, "Connected to %s", wifiNetworks[netIdx].ssid);
        return true;
    }

    ESP_LOGW(TAG_WIFI, "Connection to %s failed or timed out", wifiNetworks[netIdx].ssid);
    wifiState = WIFI_STATE_ERROR;
    return false;
}

static bool syncTimeOverWifi() {
    if (!WIFI_ENABLED || !wifiConnected) return false;
    if (TIME_SOURCE != TIME_SOURCE_WIFI) {
        ESP_LOGD(TAG_WIFI, "NTP sync skipped; time RIC source selected");
        return false;
    }
    ntpTimeAvailable = false;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(WIFI_NTP_SERVER);
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "NTP init failed: %d", err);
        return false;
    }

    err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(8000));
    esp_netif_sntp_deinit();
    if (err != ESP_OK) {
        ESP_LOGW(TAG_WIFI, "NTP sync failed: %d", err);
        return false;
    }

    time_t now = time(NULL);
    if (now <= 0) {
        ESP_LOGW(TAG_WIFI, "NTP sync returned an invalid clock");
        return false;
    }
    struct tm timeInfo = {};
    localtime_r(&now, &timeInfo);
    char timeStr[32];
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeInfo);
    ESP_LOGI(TAG_WIFI, "Time synced over WiFi: %s (UTC offset %.2f hours)", timeStr, TIMEZONE_OFFSET_H);
    ntpTimeAvailable = true;
    markClockUpdated();
    return true;
}

static void disconnectWiFi() {
    wifiConnected = false;
    expireRepeaterName(REPEATER_NAME_SOURCE_WIFI);
    ntpTimeAvailable = false;
    ntfyPowerSaveAttempted = false;
    if (!NTFY_ENABLED) {
        esp_wifi_set_ps(WIFI_PS_NONE);
    }
    esp_wifi_disconnect();
    esp_wifi_stop();
    wifiState = WIFI_STATE_OFF;
}

void vWifiTask(void *pvParameters) {
    ESP_LOGI(TAG_WIFI, "WiFi task starting");

    // Initialize NVS (required for WiFi)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "NVS init failed: %d", ret);
        vTaskDelete(NULL);
        return;
    }

    // Initialize WiFi event group
    wifiEventGroup = xEventGroupCreate();
    if (wifiEventGroup == NULL) {
        ESP_LOGE(TAG_WIFI, "Event group creation failed");
        vTaskDelete(NULL);
        return;
    }

    // Initialize TCP/IP stack (defensive: may already be initialized)
    ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG_WIFI, "netif init failed: %d", ret);
        vTaskDelete(NULL);
        return;
    }
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG_WIFI, "event loop create failed: %d", ret);
        vTaskDelete(NULL);
        return;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t initConfig = WIFI_INIT_CONFIG_DEFAULT();
    ret = esp_wifi_init(&initConfig);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "WiFi init failed: %d", ret);
        vTaskDelete(NULL);
        return;
    }

    esp_event_handler_instance_register(WIFI_EVENT,
        ESP_EVENT_ANY_ID, &wifiEventHandler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT,
        IP_EVENT_STA_GOT_IP, &wifiEventHandler, NULL, NULL);

    ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "WiFi set mode failed: %d", ret);
        vTaskDelete(NULL);
        return;
    }

    // Load last DAPNET fetch timestamp
    loadDapnetLastFetch();
    ESP_LOGI(TAG_WIFI, "Last DAPNET fetch: %ld", (long)lastDapnetFetch);
    loadNtfyState();

    // Initial delay before first check (let system stabilize)
    vTaskDelay(pdMS_TO_TICKS(10000));

    for (;;) {
        EventBits_t configBits = xEventGroupWaitBits(wifiEventGroup, WIFI_CONFIG_BIT,
                                      pdTRUE, pdFALSE, 0);
        if ((configBits & WIFI_CONFIG_BIT) && wifiConnected) {
            disconnectWiFi();
        }
        if (!WIFI_ENABLED) {
            if (wifiConnected) disconnectWiFi();
            wifiState = WIFI_STATE_OFF;
            xEventGroupWaitBits(wifiEventGroup, WIFI_CONFIG_BIT,
                                pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
            continue;
        }

        if (!NTFY_ENABLED && wifiConnected) {
            disconnectWiFi();
        }

        if (NTFY_ENABLED && wifiConnected) {
            if (TIME_SOURCE == TIME_SOURCE_WIFI && !ntpTimeAvailable) {
                syncTimeOverWifi();
            }
            configureNtfyPowerSave();
            wifiState = WIFI_STATE_FETCHING;
            int count = fetchNtfyMessages();
            wifiState = count >= 0 ? WIFI_STATE_NTFY : WIFI_STATE_ERROR;

            bool interrupted = false;
            for (int i = 0; i < NTFY_POLL_INTERVAL_SEC; i++) {
                EventBits_t bits = xEventGroupWaitBits(wifiEventGroup,
                    WIFI_CONFIG_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
                if ((bits & (WIFI_CONFIG_BIT | WIFI_FAIL_BIT)) != 0 ||
                    !WIFI_ENABLED || !NTFY_ENABLED || !wifiConnected) {
                    interrupted = true;
                    break;
                }
            }
            EventBits_t pendingBits = xEventGroupGetBits(wifiEventGroup);
            if (interrupted || (pendingBits & (WIFI_CONFIG_BIT | WIFI_FAIL_BIT)) ||
                !WIFI_ENABLED || !NTFY_ENABLED || !wifiConnected) {
                disconnectWiFi();
            }
            continue;
        }

        ESP_LOGI(TAG_WIFI, "Starting WiFi check cycle...");
        int netIdx = scanForKnownNetworks();
        if (netIdx >= 0) {
            if (connectToNetwork(netIdx)) {
                if (NTFY_ENABLED) continue;
                if (TIME_SOURCE == TIME_SOURCE_WIFI) syncTimeOverWifi();
                wifiState = WIFI_STATE_FETCHING;
                int count = fetchDapnetMessages();
                if (count >= 0) {
                    ESP_LOGI(TAG_WIFI, "Fetched %d new messages", count);
                    wifiState = WIFI_STATE_OFF;
                } else {
                    wifiState = WIFI_STATE_ERROR;
                }
                disconnectWiFi();
            } else {
                disconnectWiFi();
            }
        } else {
            ESP_LOGI(TAG_WIFI, "No known networks in range");
            disconnectWiFi();
        }

        int sleepSeconds = NTFY_ENABLED ? NTFY_POLL_INTERVAL_SEC : WIFI_CHECK_INTERVAL_MIN * 60;
        if (NTFY_ENABLED) {
            ESP_LOGI(TAG_WIFI, "Retrying WiFi in %d seconds", sleepSeconds);
        } else {
            ESP_LOGI(TAG_WIFI, "Sleeping for %d minutes", WIFI_CHECK_INTERVAL_MIN);
        }
        for (int i = 0; i < sleepSeconds && WIFI_ENABLED; i++) {
            EventBits_t bits = xEventGroupWaitBits(wifiEventGroup, WIFI_CONFIG_BIT,
                                    pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
            if (bits & WIFI_CONFIG_BIT) break;
        }
    }
}

void vRadioTask(void *pvParameters) {
    bool wdtSubscribed = (esp_task_wdt_add(NULL) == ESP_OK);
    if (!wdtSubscribed) {
        ESP_LOGW(TAG_RADIO, "RadioTask: WDT add failed, running without watchdog");
    }

    ESP_LOGI(TAG_RADIO, "Radio task starting on core %d", xPortGetCoreID());

    if (sxradio.begin(getRadioFrequency(), TAG_RADIO, ESP_LOG_INFO) != 0) {
        ESP_LOGE(TAG_RADIO, "Radio init failed! Radio task halting.");
        // MUST unregister from watchdog before deleting task,
        // otherwise TWDT waits forever for a dead task and triggers.
        if (wdtSubscribed) esp_task_wdt_delete(NULL);
        vTaskDelete(NULL);
        return;
    }
    applyLogLevels();
    sxradio.setVerboseMode(DEBUG_VERBOSE);

    bool rxActive = false;
    if (rfRequested) {
        if (sxradio.startRx() != 0) {
            ESP_LOGE(TAG_RADIO, "Radio startRx failed! Radio task halting.");
            if (wdtSubscribed) esp_task_wdt_delete(NULL);
            vTaskDelete(NULL);
            return;
        }
        rxActive = true;
        ESP_LOGI(TAG_RADIO, "Radio receiving...");
    } else {
        if (sxradio.stopRx() != 0) {
            ESP_LOGE(TAG_RADIO, "Radio stopRx failed during initialization");
        }
        ESP_LOGI(TAG_RADIO, "Radio asleep for WiFi-only mode");
    }

    for (;;) {
        esp_task_wdt_reset();

        bool requested = rfRequested;
        if (requested != rxActive) {
            if (requested) {
                if (sxradio.startRx() == 0) {
                    rxActive = true;
                    ESP_LOGI(TAG_RADIO, "Radio RX restored");
                } else {
                    ESP_LOGE(TAG_RADIO, "Radio startRx failed; will retry");
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            } else {
                if (sxradio.stopRx() == 0) {
                    rxActive = false;
                    ESP_LOGI(TAG_RADIO, "Radio asleep for WiFi-only mode");
                } else {
                    ESP_LOGE(TAG_RADIO, "Radio stopRx failed; will retry");
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            }
        }

        bool rfMessageReceived = false;
        if (rxActive) {
            int avail = sxradio.available();
            if (avail > 0) {
                int addr = 0;
                int len = sxradio.readMessage((uint8_t *)message, sizeof(message) - 1, &addr);
                if (len > 0) {
                    message[len] = 0;
                    rfMessageReceived = true;
                    updateHandoffRuntime(true);
                    processIncomingMessage(addr, sxradio.getRSSI(), message);
                }
            }
        }
        if (!rfMessageReceived) {
            updateHandoffRuntime(false);
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void vLedTask(void *pvParameters) {
    for (;;) {
        ledState = !ledState;
        gpio_set_level(LED, ledState);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

// ISR: ONLY set volatile flags. No UI calls, no logging, no allocations.
static void IRAM_ATTR gpio_isr_handler(void *arg) {
    uint32_t gpio_num = (uint32_t)arg;
    if (gpio_num == UP) {
        btnUpPending = true;
    } else if (gpio_num == OK) {
        btnOkPending = true;
    } else if (gpio_num == DOWN) {
        btnDownPending = true;
    }
}

// ============================================================
// Serial command interface (for WebSerial configuration tool)
// ============================================================

// 4096 bytes accommodates a full 64-note RIC_SET and the other config headers.
// Large configs are sent RIC-by-RIC to stay within this limit.
#define SERIAL_CMD_MAX 4096
static char cmdBuf[SERIAL_CMD_MAX];
static CustomRingtone pendingCustomRingtones[CUSTOM_RINGTONE_COUNT];
static bool customRingtoneUploadActive = false;

static bool recoverMessageRewrite() {
    return recoverStoredMessageRewrite(&messageFilePaths);
}

static bool recoverMessageRewriteForRestore() {
    return recoverStoredMessageRewriteForRestore(&messageFilePaths);
}

static bool clearStoredMessages() {
    if (!recoverMessageStoreForAction()) return false;
    FILE *output = fopen(MSG_TEMP_FILE, "w");
    if (output == NULL) return false;
    int flushResult = fflush(output);
    int closeResult = fclose(output);
    if (flushResult != 0 || closeResult != 0) {
        remove(MSG_TEMP_FILE);
        return false;
    }
    return commitStoredMessageStagedFile(&messageFilePaths, MSG_TEMP_FILE);
}

static bool resetMessageStoreFiles() {
    MessageStoreLock lock;
    msgRestoreActive = false;
    msgRestoreCount = 0;
    msgRestoreLastActivityUs = 0;
    messageSummariesValid = false;
    // The library removes restore/temp/backup/current before recreating current.
    return resetStoredMessageStore(&messageFilePaths);
}

static bool recoverMessageStore() {
    MessageStoreLock lock;
    if (msgRestoreActive) return false;
    if (!recoverMessageRewrite()) {
        ESP_LOGW(TAG_SPIFFS,
                 "Message history is ambiguous; discarding messages only");
        if (!resetMessageStoreFiles()) return false;
    }
    if (compactStoredMessageStore(&messageFilePaths)) return true;

    // A second-pass read/close or compaction failure can also leave a partial
    // current. Reset once and retry rather than latching storage unavailable.
    ESP_LOGW(TAG_SPIFFS,
             "Message compaction failed; resetting messages only and retrying");
    if (!resetMessageStoreFiles()) return false;
    return compactStoredMessageStore(&messageFilePaths);
}

static bool ensureSpiffsRegistered() {
    MessageStoreLock lock;
    if (spiffsRegistered) return true;
    const esp_err_t result = esp_vfs_spiffs_register(&spiffsConfig);
    if (result != ESP_OK) {
        ESP_LOGW(TAG_SPIFFS, "SPIFFS registration failed: %d", (int)result);
        return false;
    }
    spiffsRegistered = true;
    return true;
}

static bool ensureMessageStoreReady() {
    MessageStoreLock lock;
    if (messageStoreReady) return true;
    if (msgRestoreActive || !ensureSpiffsRegistered()) return false;
    const bool recovered = recoverMessageStore();
    // Recovery may remove, replace, or compact current on either outcome.
    // Publish the resulting map before any following command, including an
    // inactive restore command that only reports an error.
    messageStoreReady = recovered;
    messageSummariesValid = false;
    const int loadResult = loadMessageSummaries();
    noteMessageStoreChanged();
    if (!recovered || loadResult < 0) {
        messageStoreReady = false;
        return false;
    }
    return true;
}

static bool recoverMessageStoreForRestoreCommit() {
    MessageStoreLock lock;
    if (!msgRestoreActive) return false;
    struct stat restoreStat;
    if (stat(MSG_RESTORE_FILE, &restoreStat) != 0) return false;
    // This path is intentionally non-destructive. If validation fails, abort
    // leaves the staged name for the next ordinary action to reset explicitly.
    if (!recoverMessageRewriteForRestore()) return false;
    if (!messageSummariesValid) {
        const int loadResult = loadMessageSummaries();
        noteMessageStoreChanged();
        if (loadResult < 0) messageStoreReady = false;
        return loadResult >= 0;
    }
    return true;
}

static void abortMessageRestore(const char *error) {
    msgRestoreActive = false;
    msgRestoreCount = 0;
    msgRestoreLastActivityUs = 0;
    messageSummariesValid = false;
    // Force on-demand full recovery before the next storage user. This also
    // resets any staged name left by an interrupted or rejected restore.
    messageStoreReady = false;
    // Leave any staged file for the next explicit message-only recovery reset;
    // removing one alias can damage another name that shares its SPIFFS object.
    char response[160];
    size_t length = (size_t)snprintf(response, sizeof(response), "ERR:%s\n", error);
    if (length >= sizeof(response)) length = sizeof(response) - 1;
    serialWrite(response, length);
}

// Serial output helper: writes to stdout (routes to USB-JTAG on S3 Mini,
// UART0/CP2102 on TTGO). Thread-safe via mutex when available.
static void serialWrite(const char *data, size_t len) {
    if (serialMutex != NULL) {
        xSemaphoreTake(serialMutex, portMAX_DELAY);
    }
    fwrite(data, 1, len, stdout);
    fflush(stdout);
    if (serialMutex != NULL) {
        xSemaphoreGive(serialMutex);
    }
}

static void addRicNotificationConfig(cJSON *entry, const RicEntry *ric) {
    cJSON_AddNumberToObject(entry, "pr", ric->priority);
    cJSON_AddNumberToObject(entry, "rt", ric->ringtone);
    cJSON_AddNumberToObject(entry, "vb", ric->vibration);
}

static void resetCustomRingtoneLibrary(CustomRingtone *ringtones) {
    memset(ringtones, 0, sizeof(CustomRingtone) * CUSTOM_RINGTONE_COUNT);
}

static void addCustomRingtoneConfig(cJSON *entry, const CustomRingtone *ringtone) {
    cJSON_AddStringToObject(entry, "name", ringtone->name);
    cJSON *notes = cJSON_CreateArray();
    for (int i = 0; i < ringtone->melody.count; i++) {
        cJSON *note = cJSON_CreateObject();
        cJSON_AddNumberToObject(note, "n", ringtone->melody.entries[i].note);
        cJSON_AddNumberToObject(note, "d", ringtone->melody.entries[i].durationMs);
        cJSON_AddItemToArray(notes, note);
    }
    cJSON_AddItemToObject(entry, "notes", notes);
}

static void addCustomRingtoneLibrary(cJSON *root, const CustomRingtone *ringtones) {
    cJSON *items = cJSON_CreateArray();
    for (int i = 0; i < CUSTOM_RINGTONE_COUNT; i++) {
        cJSON *entry = cJSON_CreateObject();
        addCustomRingtoneConfig(entry, &ringtones[i]);
        cJSON_AddItemToArray(items, entry);
    }
    cJSON_AddItemToObject(root, "CUSTOM_RINGTONES", items);
}

static void recoverCustomRingtoneStore() {
    struct stat st;
    bool hasCurrent = stat(CUSTOM_RINGTONE_FILE, &st) == 0;
    bool hasBackup = stat(CUSTOM_RINGTONE_BACKUP_FILE, &st) == 0;
    if (!hasCurrent && hasBackup) {
        rename(CUSTOM_RINGTONE_BACKUP_FILE, CUSTOM_RINGTONE_FILE);
    } else if (hasCurrent && hasBackup) {
        remove(CUSTOM_RINGTONE_BACKUP_FILE);
    }
    remove(CUSTOM_RINGTONE_TEMP_FILE);
}

static void readCustomRingtones() {
    resetCustomRingtoneLibrary(customRingtones);
    resetCustomRingtoneLibrary(pendingCustomRingtones);
    customRingtoneUploadActive = false;
    recoverCustomRingtoneStore();
    FILE *f = fopen(CUSTOM_RINGTONE_FILE, "r");
    if (f == NULL) {
        ESP_LOGI(TAG_SPIFFS, "No custom ringtone store; using blank slots");
        return;
    }
    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize <= 0 || fileSize > CUSTOM_RINGTONE_FILE_MAX) {
        ESP_LOGE(TAG_SPIFFS, "Invalid custom ringtone store size");
        fclose(f);
        return;
    }
    char *content = (char *)malloc((size_t)fileSize + 1);
    if (content == NULL) {
        ESP_LOGE(TAG_SPIFFS, "Could not allocate custom ringtone store buffer");
        fclose(f);
        return;
    }
    size_t bytesRead = fread(content, 1, (size_t)fileSize, f);
    fclose(f);
    content[bytesRead] = 0;
    cJSON *root = cJSON_Parse(content);
    free(content);
    bool valid = bytesRead == (size_t)fileSize && root != NULL && cJSON_IsObject(root);
    cJSON *items = valid ? cJSON_GetObjectItem(root, "CUSTOM_RINGTONES") : NULL;
    valid = items != NULL && cJSON_IsArray(items) && cJSON_GetArraySize(items) <= CUSTOM_RINGTONE_COUNT;
    int count = valid ? cJSON_GetArraySize(items) : 0;
    for (int i = 0; valid && i < count; i++) {
        cJSON *entry = cJSON_GetArrayItem(items, i);
        if (!cJSON_IsObject(entry)) {
            valid = false;
        } else {
            parseCustomRingtoneConfig(entry, &pendingCustomRingtones[i]);
        }
    }
    if (valid) {
        memcpy(customRingtones, pendingCustomRingtones, sizeof(customRingtones));
        ESP_LOGI(TAG_SPIFFS, "Loaded %d custom ringtones", count);
    } else {
        resetCustomRingtoneLibrary(customRingtones);
        resetCustomRingtoneLibrary(pendingCustomRingtones);
        ESP_LOGE(TAG_SPIFFS, "Invalid custom ringtone store; using blank slots");
    }
    if (root != NULL) cJSON_Delete(root);
}

static bool saveCustomRingtones(const CustomRingtone *ringtones) {
    if (ringtones == NULL) return false;
    recoverCustomRingtoneStore();
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return false;
    addCustomRingtoneLibrary(root, ringtones);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return false;
    bool saved = false;
    FILE *f = fopen(CUSTOM_RINGTONE_TEMP_FILE, "w");
    if (f != NULL) {
        bool writeOk = fputs(json, f) >= 0;
        if (fclose(f) != 0) writeOk = false;
        if (writeOk) {
            struct stat st;
            bool hadOriginal = stat(CUSTOM_RINGTONE_FILE, &st) == 0;
            if (hadOriginal && rename(CUSTOM_RINGTONE_FILE, CUSTOM_RINGTONE_BACKUP_FILE) != 0) writeOk = false;
            if (writeOk && rename(CUSTOM_RINGTONE_TEMP_FILE, CUSTOM_RINGTONE_FILE) == 0) {
                saved = true;
                if (hadOriginal) remove(CUSTOM_RINGTONE_BACKUP_FILE);
            } else {
                if (hadOriginal && stat(CUSTOM_RINGTONE_FILE, &st) != 0) {
                    rename(CUSTOM_RINGTONE_BACKUP_FILE, CUSTOM_RINGTONE_FILE);
                }
                remove(CUSTOM_RINGTONE_TEMP_FILE);
            }
        } else {
            remove(CUSTOM_RINGTONE_TEMP_FILE);
        }
    }
    free(json);
    if (!saved) ESP_LOGE(TAG_SPIFFS, "Could not save custom ringtone store");
    return saved;
}

static bool saveConfig() {
    ESP_LOGI(TAG_SPIFFS, "saveConfig: start");
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        ESP_LOGE(TAG_SPIFFS, "saveConfig: allocation failed");
        return false;
    }
    cJSON_AddStringToObject(root, "PAGER_NAME", PAGER_NAME);
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);
    cJSON_AddNumberToObject(root, "REPEATER_NAME_SYNC_RIC", REPEATER_NAME_SYNC_RIC);
    cJSON_AddNumberToObject(root, "TIMEZONE_OFFSET_H", TIMEZONE_OFFSET_H);
    cJSON_AddNumberToObject(root, "TIME_SOURCE", TIME_SOURCE);
    cJSON_AddBoolToObject(root, "TIME_RIC_FALLBACK", TIME_RIC_FALLBACK);
    cJSON_AddBoolToObject(root, "MSG_NEWEST_FIRST", MSG_NEWEST_FIRST);
    cJSON_AddNumberToObject(root, "DEBUG_VERBOSE", DEBUG_VERBOSE);
    cJSON_AddNumberToObject(root, "BACKLIGHT_SLEEP_TIME", BACKLIGHT_SLEEP_TIME);
    cJSON_AddNumberToObject(root, "DISPLAY_SLEEP_TIME", DISPLAY_SLEEP_TIME);
    cJSON_AddNumberToObject(root, "SCROLL_SPEED", SCROLL_SPEED);
    cJSON_AddNumberToObject(root, "FREQUENCY", FREQUENCY_MHZ);
    cJSON_AddNumberToObject(root, "OFFSET", OFFSET_MHZ);
    addLoggerConfig(root);

    cJSON *addrs = cJSON_CreateArray();
    for (int i = 0; i < MAX_RICS; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "a", rics[i].address);
        cJSON_AddNumberToObject(entry, "en", rics[i].enabled ? 1 : 0);
        cJSON_AddNumberToObject(entry, "no", rics[i].notify ? 1 : 0);
        cJSON_AddNumberToObject(entry, "vi", rics[i].notifyVibrate ? 1 : 0);
        cJSON_AddNumberToObject(entry, "bu", rics[i].notifyBuzzer ? 1 : 0);
        cJSON_AddNumberToObject(entry, "fl", rics[i].notifyFlash ? 1 : 0);
        addRicNotificationConfig(entry, &rics[i]);
        cJSON_AddStringToObject(entry, "c", rics[i].comment);
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

    // WiFi / DAPNET / ntfy settings
    RadioHandoffState handoffConfig = getHandoffState();
    cJSON_AddStringToObject(root, "WIFI_RF_MODE", radioHandoffModeName(handoffConfig.mode));
    cJSON_AddNumberToObject(root, "WIFI_RF_HANDOFF_TIMEOUT_SEC", handoffConfig.timeoutSec);
    cJSON_AddBoolToObject(root, "WIFI_ENABLED", handoffConfig.mode != RADIO_HANDOFF_RF_ONLY);
    cJSON_AddNumberToObject(root, "WIFI_CHECK_INTERVAL_MIN", WIFI_CHECK_INTERVAL_MIN);
    cJSON_AddStringToObject(root, "DAPNET_USER", DAPNET_USER);
    cJSON_AddStringToObject(root, "DAPNET_PASS", DAPNET_PASS);
    cJSON_AddBoolToObject(root, "NTFY_ENABLED", NTFY_ENABLED);
    cJSON_AddStringToObject(root, "NTFY_URL", NTFY_URL);
    cJSON_AddStringToObject(root, "NTFY_USER", NTFY_USER);
    cJSON_AddStringToObject(root, "NTFY_PASS", NTFY_PASS);
    cJSON_AddStringToObject(root, "NTFY_TOPIC", NTFY_TOPIC);
    cJSON_AddNumberToObject(root, "NTFY_POLL_INTERVAL_SEC", NTFY_POLL_INTERVAL_SEC);

    cJSON *wifiNets = cJSON_CreateArray();
    for (int i = 0; i < MAX_WIFI_NETWORKS; i++) {
        cJSON *net = cJSON_CreateObject();
        cJSON_AddStringToObject(net, "ssid", wifiNetworks[i].ssid);
        cJSON_AddStringToObject(net, "pass", wifiNetworks[i].password);
        cJSON_AddItemToArray(wifiNets, net);
    }
    cJSON_AddItemToObject(root, "WIFI_NETWORKS", wifiNets);

    ESP_LOGI(TAG_SPIFFS, "saveConfig: JSON built, printing...");

    char *jsonStr = cJSON_PrintUnformatted(root);
    bool saved = false;
    if (jsonStr != NULL) {
        ESP_LOGI(TAG_SPIFFS, "saveConfig: JSON printed (%d bytes), writing...", (int)strlen(jsonStr));
        FILE *f = fopen("/spiffs/config.json", "w");
        if (f != NULL) {
            bool writeOk = fputs(jsonStr, f) >= 0;
            if (fclose(f) != 0) writeOk = false;
            if (writeOk) {
                saved = true;
                ESP_LOGI(TAG_SPIFFS, "Config saved");
            } else {
                ESP_LOGE(TAG_SPIFFS, "Config write failed");
            }
        } else {
            ESP_LOGE(TAG_SPIFFS, "Could not open config file for writing");
        }
        free(jsonStr);
    } else {
        ESP_LOGE(TAG_SPIFFS, "saveConfig: JSON allocation failed");
    }
    cJSON_Delete(root);
    if (saved) {
        ESP_LOGI(TAG_SPIFFS, "saveConfig: done");
    } else {
        ESP_LOGE(TAG_SPIFFS, "saveConfig: failed");
    }
    markNetworkStatusPending();
    return saved;
}

static void serialSendConfig() {
    MessageStoreLock lock;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "PAGER_NAME", PAGER_NAME);
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);
    cJSON_AddNumberToObject(root, "REPEATER_NAME_SYNC_RIC", REPEATER_NAME_SYNC_RIC);
    cJSON_AddNumberToObject(root, "TIMEZONE_OFFSET_H", TIMEZONE_OFFSET_H);
    cJSON_AddNumberToObject(root, "TIME_SOURCE", TIME_SOURCE);
    cJSON_AddBoolToObject(root, "TIME_RIC_FALLBACK", TIME_RIC_FALLBACK);
    cJSON_AddBoolToObject(root, "MSG_NEWEST_FIRST", MSG_NEWEST_FIRST);
    cJSON_AddNumberToObject(root, "DEBUG_VERBOSE", DEBUG_VERBOSE);
    cJSON_AddNumberToObject(root, "BACKLIGHT_SLEEP_TIME", BACKLIGHT_SLEEP_TIME);
    cJSON_AddNumberToObject(root, "DISPLAY_SLEEP_TIME", DISPLAY_SLEEP_TIME);
    cJSON_AddNumberToObject(root, "SCROLL_SPEED", SCROLL_SPEED);
    cJSON_AddNumberToObject(root, "FREQUENCY", FREQUENCY_MHZ);
    cJSON_AddNumberToObject(root, "OFFSET", OFFSET_MHZ);
    addLoggerConfig(root);
    addCustomRingtoneLibrary(root, customRingtones);

    cJSON *addrs = cJSON_CreateArray();
    for (int i = 0; i < MAX_RICS; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "a", rics[i].address);
        cJSON_AddNumberToObject(entry, "en", rics[i].enabled ? 1 : 0);
        cJSON_AddNumberToObject(entry, "no", rics[i].notify ? 1 : 0);
        cJSON_AddNumberToObject(entry, "vi", rics[i].notifyVibrate ? 1 : 0);
        cJSON_AddNumberToObject(entry, "bu", rics[i].notifyBuzzer ? 1 : 0);
        cJSON_AddNumberToObject(entry, "fl", rics[i].notifyFlash ? 1 : 0);
        addRicNotificationConfig(entry, &rics[i]);
        cJSON_AddStringToObject(entry, "c", rics[i].comment);
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

    // WiFi / DAPNET / ntfy settings
    RadioHandoffState handoffConfig = getHandoffState();
    cJSON_AddStringToObject(root, "WIFI_RF_MODE", radioHandoffModeName(handoffConfig.mode));
    cJSON_AddNumberToObject(root, "WIFI_RF_HANDOFF_TIMEOUT_SEC", handoffConfig.timeoutSec);
    cJSON_AddBoolToObject(root, "WIFI_ENABLED", handoffConfig.mode != RADIO_HANDOFF_RF_ONLY);
    cJSON_AddNumberToObject(root, "WIFI_CHECK_INTERVAL_MIN", WIFI_CHECK_INTERVAL_MIN);
    cJSON_AddStringToObject(root, "DAPNET_USER", DAPNET_USER);
    cJSON_AddStringToObject(root, "DAPNET_PASS", DAPNET_PASS);
    cJSON_AddBoolToObject(root, "NTFY_ENABLED", NTFY_ENABLED);
    cJSON_AddStringToObject(root, "NTFY_URL", NTFY_URL);
    cJSON_AddStringToObject(root, "NTFY_USER", NTFY_USER);
    cJSON_AddStringToObject(root, "NTFY_PASS", NTFY_PASS);
    cJSON_AddStringToObject(root, "NTFY_TOPIC", NTFY_TOPIC);
    cJSON_AddNumberToObject(root, "NTFY_POLL_INTERVAL_SEC", NTFY_POLL_INTERVAL_SEC);

    cJSON *wifiNets = cJSON_CreateArray();
    for (int i = 0; i < MAX_WIFI_NETWORKS; i++) {
        cJSON *net = cJSON_CreateObject();
        cJSON_AddStringToObject(net, "ssid", wifiNetworks[i].ssid);
        cJSON_AddStringToObject(net, "pass", wifiNetworks[i].password);
        cJSON_AddItemToArray(wifiNets, net);
    }
    cJSON_AddItemToObject(root, "WIFI_NETWORKS", wifiNets);

    char *jsonStr = cJSON_PrintUnformatted(root);
    if (jsonStr != NULL) {
        size_t jsonLength = strlen(jsonStr);
        char *response = (char *)malloc(jsonLength + 8);
        if (response != NULL) {
            memcpy(response, "CONFIG:", 7);
            memcpy(response + 7, jsonStr, jsonLength);
            response[7 + jsonLength] = '\n';
            serialWrite(response, jsonLength + 8);
            free(response);
        } else {
            serialWrite("ERR:Out of memory\n", sizeof("ERR:Out of memory\n") - 1);
        }
        free(jsonStr);
    }
    cJSON_Delete(root);
}

static bool serialHandleMessageRestoreCommand(const char *cmd) {
    MessageStoreLock lock;
    expireMessageRestoreIfIdle();

    if (strcmp(cmd, "MSG_RESTORE_ABORT") == 0) {
        const bool resetOk = ensureSpiffsRegistered() && resetMessageStoreFiles();
        messageStoreReady = resetOk;
        // Invalidate indices even if reset only partially completed.
        loadMessageSummaries();
        noteMessageStoreChanged();
        if (resetOk) {
            serialWrite("OK:MSG_RESTORE_ABORT\n",
                        sizeof("OK:MSG_RESTORE_ABORT\n") - 1);
        } else {
            serialWrite("ERR:Message restore abort failed\n",
                        sizeof("ERR:Message restore abort failed\n") - 1);
        }
        return true;
    }
    if (strcmp(cmd, "MSG_RESTORE_BEGIN") == 0) {
        msgRestoreActive = false;
        const bool recovered = recoverMessageStore();
        // Boot-style recovery can reset or compact current even when the
        // following restore cannot start. Publish that state before replying.
        loadMessageSummaries();
        noteMessageStoreChanged();
        if (!recovered) {
            messageStoreReady = false;
            abortMessageRestore("Message restore recovery failed");
            return true;
        }
        messageStoreReady = true;
        FILE *f = fopen(MSG_RESTORE_FILE, "w");
        if (f == NULL) {
            abortMessageRestore("Message restore begin failed");
            return true;
        }
        if (fclose(f) != 0) {
            abortMessageRestore("Message restore begin failed");
            return true;
        }
        msgRestoreCount = 0;
        msgRestoreLastActivityUs = esp_timer_get_time();
        msgRestoreActive = true;
        serialWrite("OK:MSG_RESTORE_BEGIN\n", sizeof("OK:MSG_RESTORE_BEGIN\n") - 1);
        return true;
    }
    if (strncmp(cmd, "MSG_RESTORE ", 12) == 0) {
        if (!msgRestoreActive) {
            abortMessageRestore("Message restore not started");
            return true;
        }
        if (msgRestoreCount >= STORED_MESSAGE_COUNT_MAX) {
            abortMessageRestore("Too many messages");
            return true;
        }
        StoredMessage parsed;
        if (!parseStoredMessage(cmd + 12, &parsed)) {
            abortMessageRestore("Invalid stored message");
            return true;
        }
        int lineLength = formatStoredMessage(msgRestoreLine, sizeof(msgRestoreLine), &parsed);
        size_t inputLength = strlen(cmd + 12);
        if (lineLength <= 0 || lineLength >= MSG_LINE_LEN ||
            inputLength != (size_t)lineLength - 1 ||
            strncmp(cmd + 12, msgRestoreLine, inputLength) != 0) {
            abortMessageRestore("Message must be a canonical version 3 row");
            return true;
        }
        FILE *f = fopen(MSG_RESTORE_FILE, "a");
        if (f == NULL) {
            abortMessageRestore("Message restore write failed");
            return true;
        }
        int writeResult = fputs(msgRestoreLine, f);
        int flushResult = fflush(f);
        int closeResult = fclose(f);
        if (writeResult == EOF || flushResult != 0 || closeResult != 0) {
            abortMessageRestore("Message restore write failed");
            return true;
        }
        msgRestoreCount++;
        msgRestoreLastActivityUs = esp_timer_get_time();
        serialWrite("OK:MSG_RESTORE\n", sizeof("OK:MSG_RESTORE\n") - 1);
        return true;
    }
    if (strcmp(cmd, "MSG_RESTORE_END") == 0) {
        if (!msgRestoreActive) {
            abortMessageRestore("Message restore not started");
            return true;
        }
        msgRestoreLastActivityUs = esp_timer_get_time();
        const int restoredCount = msgRestoreCount;
        const bool committed = recoverMessageStoreForRestoreCommit() &&
            commitStoredMessageStagedFile(&messageFilePaths, MSG_RESTORE_FILE);
        msgRestoreActive = false;
        msgRestoreLastActivityUs = 0;
        // Commit may have removed/replaced current before reporting failure.
        // Always rebuild and advance before returning either result.
        loadMessageSummaries();
        noteMessageStoreChanged();
        if (!committed) {
            messageStoreReady = false;
            abortMessageRestore("Message restore commit failed");
            return true;
        }
        messageStoreReady = true;
        char response[64];
        int length = snprintf(response, sizeof(response), "OK:MSG_RESTORE_END %d\n", restoredCount);
        serialWrite(response, length);
        return true;
    }
    return false;
}

static void serialWriteMessageStoreMarker(const char *marker) {
    char line[64];
    int length = snprintf(line, sizeof(line), "%s %lu\n", marker,
                          (unsigned long)messageStoreGeneration);
    if (length > 0 && length < (int)sizeof(line)) {
        serialWrite(line, (size_t)length);
    }
}

static void serialSendStoredMessages() {
    MessageStoreLock lock;
    if (!recoverMessageStoreForAction()) {
        serialWrite("ERR:Message read failed\n", sizeof("ERR:Message read failed\n") - 1);
        return;
    }
    serialWriteMessageStoreMarker("MSGS_BEGIN");
    FILE *f = fopen(MSG_FILE, "r");
    if (f == NULL && errno == ENOENT) {
        serialWriteMessageStoreMarker("MSGS_END");
        return;
    }
    if (f == NULL) {
        serialWrite("ERR:Message read failed\n", sizeof("ERR:Message read failed\n") - 1);
        serialWriteMessageStoreMarker("MSGS_END");
        return;
    }

    bool ok = true;
    while (fgets(msgSerialLine, MSG_LINE_LEN, f)) {
        StoredMessage parsed;
        if (!parseStoredMessage(msgSerialLine, &parsed)) continue;
        int length = formatStoredMessage(msgSerialLine, MSG_LINE_LEN, &parsed);
        if (length <= 0 || length >= MSG_LINE_LEN) {
            ok = false;
            break;
        }
        serialWrite(msgSerialLine, (size_t)length);
    }
    if (ferror(f)) ok = false;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        serialWrite("ERR:Message read failed\n", sizeof("ERR:Message read failed\n") - 1);
        serialWriteMessageStoreMarker("MSGS_END");
        return;
    }
    serialWriteMessageStoreMarker("MSGS_END");
}

static bool trailingSpacesOnly(const char *text) {
    while (*text != 0) {
        if (!isspace((unsigned char)*text)) return false;
        text++;
    }
    return true;
}

static bool parseMessageIndex(const char *text, int *index, const char **endOut) {
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (end == text || errno == ERANGE || value < 0 || value > 2147483647L) {
        return false;
    }
    *index = (int)value;
    *endOut = end;
    return true;
}

static bool parseMessageReadState(const char *text, int *readState,
                                  const char **endOut) {
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (end == text || errno == ERANGE || value < 0 || value > 1) {
        return false;
    }
    *readState = (int)value;
    *endOut = end;
    return true;
}

typedef enum {
    MESSAGE_GENERATION_ARGUMENT_OK,
    MESSAGE_GENERATION_ARGUMENT_INVALID,
    MESSAGE_GENERATION_ARGUMENT_STALE,
} MessageGenerationArgument;

static MessageGenerationArgument checkMessageGenerationArgument(const char *text) {
    while (isspace((unsigned char)*text)) text++;
    if (*text == 0) return MESSAGE_GENERATION_ARGUMENT_OK;
    if (*text == '-') return MESSAGE_GENERATION_ARGUMENT_INVALID;
    errno = 0;
    char *end = NULL;
    unsigned long long value = strtoull(text, &end, 10);
    if (end == text || errno == ERANGE || value > UINT32_MAX ||
        !trailingSpacesOnly(end)) {
        return MESSAGE_GENERATION_ARGUMENT_INVALID;
    }
    return (uint32_t)value == messageStoreGeneration
               ? MESSAGE_GENERATION_ARGUMENT_OK
               : MESSAGE_GENERATION_ARGUMENT_STALE;
}

static void serialHandleCommand(const char *cmd) {
    const bool storageCommand =
        (cmd[0] == 'M' && cmd[1] == 'S' && cmd[2] == 'G' && cmd[3] == '_') ||
        strncmp(cmd, "SIM_MSG", 7) == 0 || strncmp(cmd, "FACTORY_RESET", 13) == 0;
    const bool explicitRestoreAbort = strcmp(cmd, "MSG_RESTORE_ABORT") == 0;
    if (!messageStoreReady && storageCommand && !explicitRestoreAbort &&
        !ensureMessageStoreReady()) {
        serialWrite("ERR:Storage not ready\n", sizeof("ERR:Storage not ready\n") - 1);
        return;
    }
    if (serialHandleMessageRestoreCommand(cmd)) return;
    if (strncmp(cmd, "PING", 4) == 0) {
        serialWrite("PONG\n", 5);
    } else if (strncmp(cmd, "VERSION", 7) == 0) {
        char versionBuf[128];
        int len = snprintf(versionBuf, sizeof(versionBuf), "VERSION:%s\n", CODE_REV);
        serialWrite(versionBuf, len);
    } else if (strncmp(cmd, "SET_TIME ", 9) == 0) {
        const char *value = cmd + 9;
        char *end = NULL;
        errno = 0;
        long long epoch = strtoll(value, &end, 10);
        bool valid = errno != ERANGE && end != value && epoch > 0 &&
                     (long long)(time_t)epoch == epoch;
        double offset = TIMEZONE_OFFSET_H;
        bool hasOffset = false;
        if (valid && *end != '\0') {
            if (*end != ' ') {
                valid = false;
            } else {
                const char *offsetValue = end + 1;
                char *offsetEnd = NULL;
                errno = 0;
                offset = strtod(offsetValue, &offsetEnd);
                hasOffset = true;
                valid = errno != ERANGE && offsetEnd != offsetValue && *offsetEnd == '\0' &&
                        isfinite(offset) && offset >= -12 && offset <= 14;
                if (valid) offset = sanitizeTimezoneOffset(offset);
            }
        }
        if (!valid) {
            serialWrite("ERR:Invalid SET_TIME\n", sizeof("ERR:Invalid SET_TIME\n") - 1);
            return;
        }
        if (hasOffset) {
            TIMEZONE_OFFSET_H = offset;
            applyTimezone();
        }
        if (!setClockFromEpoch((time_t)epoch)) {
            serialWrite("ERR:SET_TIME failed\n", sizeof("ERR:SET_TIME failed\n") - 1);
            return;
        }
        if (hasOffset && !saveConfig()) {
            serialWrite("ERR:Config save failed\n", sizeof("ERR:Config save failed\n") - 1);
            return;
        }
        serialWrite("OK:SET_TIME\n", sizeof("OK:SET_TIME\n") - 1);
    } else if (strncmp(cmd, "CONFIG_GET", 10) == 0) {
        serialSendConfig();
    } else if (strcmp(cmd, "RINGTONES_BEGIN") == 0) {
        resetCustomRingtoneLibrary(pendingCustomRingtones);
        customRingtoneUploadActive = true;
        serialWrite("OK:RINGTONES_BEGIN\n", sizeof("OK:RINGTONES_BEGIN\n") - 1);
    } else if (strncmp(cmd, "RINGTONE_SET ", 13) == 0) {
        const char *value = cmd + 13;
        const char *space = strchr(value, ' ');
        int ringtone = atoi(value);
        if (!customRingtoneUploadActive || space == NULL || ringtone < CUSTOM_RINGTONE_FIRST ||
            ringtone > NOTIFICATION_RINGTONE_MAX) {
            serialWrite("ERR:Bad RINGTONE_SET\n", sizeof("ERR:Bad RINGTONE_SET\n") - 1);
            return;
        }
        cJSON *root = cJSON_Parse(space + 1);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }
        if (!cJSON_IsObject(root)) {
            cJSON_Delete(root);
            serialWrite("ERR:Bad RINGTONE_SET\n", sizeof("ERR:Bad RINGTONE_SET\n") - 1);
            return;
        }
        parseCustomRingtoneConfig(root, &pendingCustomRingtones[ringtone - CUSTOM_RINGTONE_FIRST]);
        cJSON_Delete(root);
        serialWrite("OK:RINGTONE\n", sizeof("OK:RINGTONE\n") - 1);
    } else if (strcmp(cmd, "RINGTONES_END") == 0) {
        if (!customRingtoneUploadActive) {
            serialWrite("ERR:No ringtone upload\n", sizeof("ERR:No ringtone upload\n") - 1);
            return;
        }
        if (!saveCustomRingtones(pendingCustomRingtones)) {
            customRingtoneUploadActive = false;
            serialWrite("ERR:Ringtone save failed\n", sizeof("ERR:Ringtone save failed\n") - 1);
            return;
        }
        MessageStoreLock lock;
        memcpy(customRingtones, pendingCustomRingtones, sizeof(customRingtones));
        customRingtoneUploadActive = false;
        serialWrite("OK:Ringtones saved\n", sizeof("OK:Ringtones saved\n") - 1);
    } else if (strncmp(cmd, "CONFIG_BEGIN ", 13) == 0) {
        // Start RIC-by-RIC config upload: parse header, clear all RICs
        const char *json = cmd + 13;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }
        int repeaterSyncRic;
        if (!parseRepeaterSyncRicConfig(root, &repeaterSyncRic)) {
            cJSON_Delete(root);
            serialWrite("ERR:Invalid repeater sync RIC\n", sizeof("ERR:Invalid repeater sync RIC\n") - 1);
            return;
        }
        cJSON *pagerName = cJSON_GetObjectItem(root, "PAGER_NAME");
        if (pagerName != NULL && cJSON_IsString(pagerName)) {
            strncpy(PAGER_NAME, pagerName->valuestring, sizeof(PAGER_NAME) - 1);
            PAGER_NAME[sizeof(PAGER_NAME) - 1] = 0;
        }
        cJSON *cs = cJSON_GetObjectItem(root, "CALLSIGN");
        if (cs != NULL && cJSON_IsString(cs)) {
            strncpy(CALLSIGN, cs->valuestring, 31);
            CALLSIGN[31] = 0;
        }
        cJSON *xt = cJSON_GetObjectItem(root, "XTIME_ADDRESS");
        if (xt != NULL && cJSON_IsNumber(xt)) {
            XTIME_ADDRESS = xt->valueint;
        }
        applyRepeaterSyncRic(repeaterSyncRic);
        cJSON *timezone = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valuedouble);
            applyTimezone();
        }
        parseTimeSourceConfig(root);
        parseRadioConfig(root);
        parseMessageConfig(root);
        parseDisplayConfig(root);
        parseLoggerConfig(root);
        cJSON_Delete(root);
        // Clear all RICs
        for (int i = 0; i < MAX_RICS; i++) {
            rics[i].address = -1;
            rics[i].enabled = false;
            rics[i].notify = false;
            rics[i].notifyVibrate = false;
            rics[i].notifyBuzzer = false;
            rics[i].notifyFlash = false;
            rics[i].priority = 0;
            rics[i].ringtone = 0;
            rics[i].vibration = 0;
            rics[i].comment[0] = 0;
        }
        serialWrite("OK:BEGIN\n", sizeof("OK:BEGIN\n") - 1);
    } else if (strncmp(cmd, "RIC_SET ", 8) == 0) {
        // Set a single RIC: RIC_SET <index> <json>
        const char *p = cmd + 8;
        int index = atoi(p);
        const char *space = strchr(p, ' ');
        if (space == NULL || index < 0 || index >= MAX_RICS) {
            serialWrite("ERR:Bad RIC_SET\n", sizeof("ERR:Bad RIC_SET\n") - 1);
            return;
        }
        const char *json = space + 1;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }
        cJSON *a  = cJSON_GetObjectItem(root, "a");
        cJSON *en = cJSON_GetObjectItem(root, "en");
        cJSON *no = cJSON_GetObjectItem(root, "no");
        cJSON *vi = cJSON_GetObjectItem(root, "vi");
        cJSON *bu = cJSON_GetObjectItem(root, "bu");
        cJSON *fl = cJSON_GetObjectItem(root, "fl");
        cJSON *c  = cJSON_GetObjectItem(root, "c");
        if (a != NULL && cJSON_IsNumber(a)) {
            rics[index].address = a->valueint;
            rics[index].enabled = (en != NULL) ? (en->valueint != 0) : (a->valueint != -1);
            rics[index].notify = (no != NULL) ? (no->valueint != 0) : false;
            rics[index].notifyVibrate = (vi != NULL) ? (vi->valueint != 0) : false;
            rics[index].notifyBuzzer = (bu != NULL) ? (bu->valueint != 0) : false;
            rics[index].notifyFlash = (fl != NULL) ? (fl->valueint != 0) : false;
            parseRicNotificationConfig(root, &rics[index]);
            if (c != NULL && cJSON_IsString(c)) {
                strncpy(rics[index].comment, c->valuestring, RIC_COMMENT_MAX - 1);
                rics[index].comment[RIC_COMMENT_MAX - 1] = 0;
            } else {
                rics[index].comment[0] = 0;
            }
            logRicRangeWarning(index, rics[index].address);
        }
        cJSON_Delete(root);
        serialWrite("OK:RIC\n", 7);
    } else if (strncmp(cmd, "CONFIG_END", 10) == 0) {
        // Finalize RIC-by-RIC upload: save to SPIFFS
        MessageStoreLock lock;
        if (!saveConfig()) {
            serialWrite("ERR:Config save failed\n", sizeof("ERR:Config save failed\n") - 1);
            return;
        }
        uiHandler.setMsgNewestFirst(MSG_NEWEST_FIRST);
        uiHandler.setDebugVerbose(DEBUG_VERBOSE);
        uiHandler.setBacklightSleepTime(BACKLIGHT_SLEEP_TIME);
        uiHandler.setDisplaySleepTime(DISPLAY_SLEEP_TIME);
        uiHandler.setScrollSpeed(static_cast<UIScrollSpeed>(SCROLL_SPEED));
        loadMessageSummaries();
        loadRicSummaries();
        noteMessageStoreChanged();
        serialWrite("OK:Config saved\n", 16);
    } else if (strncmp(cmd, "WIFI_BEGIN ", 11) == 0) {
        // Start WiFi config upload with DAPNET and ntfy settings
        pendingHandoffValid = false;
        const char *json = cmd + 11;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }
        RadioHandoffState currentHandoff = getHandoffState();
        RadioHandoffMode requestedMode = currentHandoff.mode;
        uint32_t requestedTimeoutSec = currentHandoff.timeoutSec;
        cJSON *modeItem = cJSON_GetObjectItem(root, "mode");
        bool hasMode = modeItem != NULL;
        if (hasMode) {
            RadioHandoffMode parsedMode;
            if (!cJSON_IsString(modeItem) ||
                !radioHandoffParseMode(modeItem->valuestring, &parsedMode)) {
                cJSON_Delete(root);
                serialWrite("ERR:Invalid WiFi RF mode\n", sizeof("ERR:Invalid WiFi RF mode\n") - 1);
                return;
            }
            requestedMode = parsedMode;
        }
        cJSON *timeoutItem = cJSON_GetObjectItem(root, "handoffTimeoutSec");
        if (timeoutItem != NULL && !parseHandoffTimeout(timeoutItem, &requestedTimeoutSec)) {
            cJSON_Delete(root);
            serialWrite("ERR:Invalid WiFi RF handoff timeout\n",
                        sizeof("ERR:Invalid WiFi RF handoff timeout\n") - 1);
            return;
        }
        cJSON *en = cJSON_GetObjectItem(root, "enabled");
        if (!hasMode && en != NULL) {
            requestedMode = cJSON_IsTrue(en) ? RADIO_HANDOFF_WIFI_RF : RADIO_HANDOFF_RF_ONLY;
        }
        pendingHandoffMode = requestedMode;
        pendingHandoffTimeoutSec = requestedTimeoutSec;
        pendingHandoffValid = true;
        cJSON *interval = cJSON_GetObjectItem(root, "interval");
        if (interval != NULL && cJSON_IsNumber(interval)) {
            WIFI_CHECK_INTERVAL_MIN = interval->valueint;
            if (WIFI_CHECK_INTERVAL_MIN < 1) WIFI_CHECK_INTERVAL_MIN = 1;
        }
        cJSON *user = cJSON_GetObjectItem(root, "user");
        if (user != NULL && cJSON_IsString(user)) {
            strncpy(DAPNET_USER, user->valuestring, DAPNET_USER_MAX - 1);
            DAPNET_USER[DAPNET_USER_MAX - 1] = 0;
        }
        cJSON *pass = cJSON_GetObjectItem(root, "pass");
        if (pass != NULL && cJSON_IsString(pass)) {
            strncpy(DAPNET_PASS, pass->valuestring, DAPNET_PASS_MAX - 1);
            DAPNET_PASS[DAPNET_PASS_MAX - 1] = 0;
        }
        cJSON *ntfyEnabled = cJSON_GetObjectItem(root, "ntfyEnabled");
        if (ntfyEnabled != NULL && cJSON_IsBool(ntfyEnabled)) {
            NTFY_ENABLED = cJSON_IsTrue(ntfyEnabled);
        }
        cJSON *ntfyUrl = cJSON_GetObjectItem(root, "ntfyUrl");
        if (ntfyUrl != NULL && cJSON_IsString(ntfyUrl)) {
            strncpy(NTFY_URL, ntfyUrl->valuestring, NTFY_URL_MAX - 1);
            NTFY_URL[NTFY_URL_MAX - 1] = 0;
        }
        cJSON *ntfyUser = cJSON_GetObjectItem(root, "ntfyUser");
        if (ntfyUser != NULL && cJSON_IsString(ntfyUser)) {
            strncpy(NTFY_USER, ntfyUser->valuestring, NTFY_USER_MAX - 1);
            NTFY_USER[NTFY_USER_MAX - 1] = 0;
        }
        cJSON *ntfyPass = cJSON_GetObjectItem(root, "ntfyPass");
        if (ntfyPass != NULL && cJSON_IsString(ntfyPass)) {
            strncpy(NTFY_PASS, ntfyPass->valuestring, NTFY_PASS_MAX - 1);
            NTFY_PASS[NTFY_PASS_MAX - 1] = 0;
        }
        cJSON *ntfyTopic = cJSON_GetObjectItem(root, "ntfyTopic");
        if (ntfyTopic != NULL && cJSON_IsString(ntfyTopic)) {
            strncpy(NTFY_TOPIC, ntfyTopic->valuestring, NTFY_TOPIC_MAX - 1);
            NTFY_TOPIC[NTFY_TOPIC_MAX - 1] = 0;
        }
        cJSON *ntfyPollInterval = cJSON_GetObjectItem(root, "ntfyPollInterval");
        if (ntfyPollInterval != NULL && cJSON_IsNumber(ntfyPollInterval)) {
            NTFY_POLL_INTERVAL_SEC = ntfyPollInterval->valueint;
            if (NTFY_POLL_INTERVAL_SEC < 5) NTFY_POLL_INTERVAL_SEC = 5;
            if (NTFY_POLL_INTERVAL_SEC > 3600) NTFY_POLL_INTERVAL_SEC = 3600;
        }
        cJSON *timezone = cJSON_GetObjectItem(root, "timezone");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valuedouble);
            applyTimezone();
        }
        parseTimeSourceConfig(root);
        cJSON_Delete(root);
        // Clear all WiFi networks
        for (int i = 0; i < MAX_WIFI_NETWORKS; i++) {
            wifiNetworks[i].ssid[0] = 0;
            wifiNetworks[i].password[0] = 0;
        }
        serialWrite("OK:WIFI_BEGIN\n", 14);
    } else if (strncmp(cmd, "WIFI_SET ", 9) == 0) {
        // Set a single WiFi network: WIFI_SET <index> {"ssid":"...","pass":"..."}
        const char *p = cmd + 9;
        int index = atoi(p);
        const char *space = strchr(p, ' ');
        if (space == NULL || index < 0 || index >= MAX_WIFI_NETWORKS) {
            serialWrite("ERR:Bad WIFI_SET\n", sizeof("ERR:Bad WIFI_SET\n") - 1);
            return;
        }
        const char *json = space + 1;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }
        cJSON *ssid = cJSON_GetObjectItem(root, "ssid");
        cJSON *pass = cJSON_GetObjectItem(root, "pass");
        if (ssid != NULL && cJSON_IsString(ssid)) {
            strncpy(wifiNetworks[index].ssid, ssid->valuestring, WIFI_SSID_MAX - 1);
            wifiNetworks[index].ssid[WIFI_SSID_MAX - 1] = 0;
        }
        if (pass != NULL && cJSON_IsString(pass)) {
            strncpy(wifiNetworks[index].password, pass->valuestring, WIFI_PASS_MAX - 1);
            wifiNetworks[index].password[WIFI_PASS_MAX - 1] = 0;
        }
        cJSON_Delete(root);
        serialWrite("OK:WIFI\n", 8);
    } else if (strncmp(cmd, "WIFI_END", 8) == 0) {
        // Finalize WiFi config upload and apply the complete handoff settings
        if (pendingHandoffValid) {
            applyHandoffMode(pendingHandoffMode, pendingHandoffTimeoutSec);
            pendingHandoffValid = false;
        }
        if (!saveConfig()) {
            serialWrite("ERR:Config save failed\n", sizeof("ERR:Config save failed\n") - 1);
            return;
        }
        if (wifiEventGroup != NULL) {
            xEventGroupSetBits(wifiEventGroup, WIFI_CONFIG_BIT);
        }
        serialWrite("OK:WiFi saved\n", 14);
    } else if (strncmp(cmd, "WIFI_STATUS", 11) == 0) {
        // Report current WiFi state
        char statusBuf[256];
        RadioHandoffState handoff = getHandoffState();
        const char *stateStr = "OFF";
        switch (wifiState) {
            case WIFI_STATE_SCANNING:   stateStr = "SCANNING"; break;
            case WIFI_STATE_CONNECTING: stateStr = "CONNECTING"; break;
            case WIFI_STATE_FETCHING:   stateStr = "FETCHING"; break;
            case WIFI_STATE_ERROR:      stateStr = "ERROR"; break;
            case WIFI_STATE_NTFY:       stateStr = "NTFY"; break;
            default:                    stateStr = "OFF"; break;
        }
        int len = snprintf(statusBuf, sizeof(statusBuf),
            "WIFI_STATUS:enabled=%d state=%s last_fetch=%ld mode=%s timeout=%lu rf=%d\n",
            WIFI_ENABLED, stateStr, (long)lastDapnetFetch,
            radioHandoffModeName(handoff.mode), (unsigned long)handoff.timeoutSec, rfRequested);
        serialWrite(statusBuf, len);
    } else if (strncmp(cmd, "NTFY_STATUS", 11) == 0) {
        const char *stateStr = wifiState == WIFI_STATE_NTFY ? "NTFY" :
                               wifiState == WIFI_STATE_ERROR ? "ERROR" :
                               wifiConnected ? "CONNECTED" : "OFFLINE";
        char statusBuf[192];
        int len = snprintf(statusBuf, sizeof(statusBuf),
            "NTFY_STATUS:enabled=%d,connected=%d,state=%s,last_poll=%ld,last_error=%d,messages=%lu\n",
            NTFY_ENABLED, wifiConnected ? 1 : 0, stateStr, (long)ntfyLastPoll,
            ntfyLastError, ntfyMessageCount);
        serialWrite(statusBuf, len);
    } else if (strncmp(cmd, "CONFIG_SET ", 11) == 0) {
        const char *json = cmd + 11;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", sizeof("ERR:Invalid JSON\n") - 1);
            return;
        }

        int repeaterSyncRic;
        if (!parseRepeaterSyncRicConfig(root, &repeaterSyncRic)) {
            cJSON_Delete(root);
            serialWrite("ERR:Invalid repeater sync RIC\n", sizeof("ERR:Invalid repeater sync RIC\n") - 1);
            return;
        }
        cJSON *pagerName = cJSON_GetObjectItem(root, "PAGER_NAME");
        if (pagerName != NULL && cJSON_IsString(pagerName)) {
            strncpy(PAGER_NAME, pagerName->valuestring, sizeof(PAGER_NAME) - 1);
            PAGER_NAME[sizeof(PAGER_NAME) - 1] = 0;
        }
        cJSON *cs = cJSON_GetObjectItem(root, "CALLSIGN");
        if (cs != NULL && cJSON_IsString(cs)) {
            strncpy(CALLSIGN, cs->valuestring, 31);
            CALLSIGN[31] = 0;
        }

        cJSON *xt = cJSON_GetObjectItem(root, "XTIME_ADDRESS");
        if (xt != NULL && cJSON_IsNumber(xt)) {
            XTIME_ADDRESS = xt->valueint;
        }
        applyRepeaterSyncRic(repeaterSyncRic);
        cJSON *timezone = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valuedouble);
            applyTimezone();
        }
        parseTimeSourceConfig(root);
        parseRadioConfig(root);
        parseMessageConfig(root);
        parseDisplayConfig(root);
        parseLoggerConfig(root);

        cJSON *addrs = cJSON_GetObjectItem(root, "ADDRESSES");
        if (addrs != NULL && cJSON_IsArray(addrs)) {
            cJSON *addr = NULL;
            int i = 0;
            cJSON_ArrayForEach(addr, addrs) {
                if (i >= MAX_RICS) break;
                if (cJSON_IsObject(addr)) {
                    cJSON *a  = cJSON_GetObjectItem(addr, "a");
                    cJSON *en = cJSON_GetObjectItem(addr, "en");
                    cJSON *no = cJSON_GetObjectItem(addr, "no");
                    cJSON *vi = cJSON_GetObjectItem(addr, "vi");
                    cJSON *bu = cJSON_GetObjectItem(addr, "bu");
                    cJSON *fl = cJSON_GetObjectItem(addr, "fl");
                    cJSON *c  = cJSON_GetObjectItem(addr, "c");
                    if (a != NULL && cJSON_IsNumber(a)) {
                        rics[i].address = a->valueint;
                        rics[i].enabled = (en != NULL) ? (en->valueint != 0) : (a->valueint != -1);
                        rics[i].notify = (no != NULL) ? (no->valueint != 0) : false;
                        rics[i].notifyVibrate = (vi != NULL) ? (vi->valueint != 0) : false;
                        rics[i].notifyBuzzer = (bu != NULL) ? (bu->valueint != 0) : false;
                        rics[i].notifyFlash = (fl != NULL) ? (fl->valueint != 0) : false;
                        parseRicNotificationConfig(addr, &rics[i]);
                        if (c != NULL && cJSON_IsString(c)) {
                            strncpy(rics[i].comment, c->valuestring, RIC_COMMENT_MAX - 1);
                            rics[i].comment[RIC_COMMENT_MAX - 1] = 0;
                        } else {
                            rics[i].comment[0] = 0;
                        }
                        i++;
                    }
                }
            }
            for (; i < MAX_RICS; i++) {
                rics[i].address = -1;
                rics[i].enabled = false;
                rics[i].notify = false;
                rics[i].notifyVibrate = false;
                rics[i].notifyBuzzer = false;
                rics[i].notifyFlash = false;
                rics[i].priority = 0;
                rics[i].ringtone = 0;
                rics[i].vibration = 0;
                rics[i].comment[0] = 0;
            }
        }

        cJSON_Delete(root);
        MessageStoreLock lock;
        if (!saveConfig()) {
            serialWrite("ERR:Config save failed\n", sizeof("ERR:Config save failed\n") - 1);
            return;
        }
        uiHandler.setMsgNewestFirst(MSG_NEWEST_FIRST);
        uiHandler.setDebugVerbose(DEBUG_VERBOSE);
        uiHandler.setBacklightSleepTime(BACKLIGHT_SLEEP_TIME);
        uiHandler.setDisplaySleepTime(DISPLAY_SLEEP_TIME);
        uiHandler.setScrollSpeed(static_cast<UIScrollSpeed>(SCROLL_SPEED));
        loadMessageSummaries();
        noteMessageStoreChanged();
        serialWrite("OK:Config saved\n", 16);
    } else if (strncmp(cmd, "MSG_GET", 7) == 0) {
        serialSendStoredMessages();
    } else if (strncmp(cmd, "MSG_CLEAR", 9) == 0) {
        MessageStoreLock lock;
        if (!recoverMessageStoreForAction()) {
            serialWrite("ERR:Message clear failed\n", sizeof("ERR:Message clear failed\n") - 1);
            return;
        }
        MessageGenerationArgument generationStatus = checkMessageGenerationArgument(cmd + 9);
        if (generationStatus != MESSAGE_GENERATION_ARGUMENT_OK) {
            if (generationStatus == MESSAGE_GENERATION_ARGUMENT_STALE) {
                serialWrite("ERR:Stale message index\n", sizeof("ERR:Stale message index\n") - 1);
            } else {
                serialWrite("ERR:Invalid generation\n", sizeof("ERR:Invalid generation\n") - 1);
            }
            return;
        }
        if (!cancelMessageRestoreForMutation()) {
            serialWrite("ERR:Message restore active\n",
                        sizeof("ERR:Message restore active\n") - 1);
            return;
        }
        const bool cleared = clearStoredMessages();
        loadMessageSummaries();
        noteMessageStoreChanged();
        if (!cleared) {
            serialWrite("ERR:Message clear failed\n", sizeof("ERR:Message clear failed\n") - 1);
        } else {
            serialWrite("OK:Messages cleared\n", sizeof("OK:Messages cleared\n") - 1);
        }
    } else if (strncmp(cmd, "MSG_DELETE ", 11) == 0) {
        MessageStoreLock lock;
        if (!recoverMessageStoreForAction()) {
            serialWrite("ERR:Message operation failed\n",
                        sizeof("ERR:Message operation failed\n") - 1);
            return;
        }
        int targetIdx = -1;
        const char *end = NULL;
        bool valid = parseMessageIndex(cmd + 11, &targetIdx, &end);
        MessageGenerationArgument generationStatus = MESSAGE_GENERATION_ARGUMENT_OK;
        if (valid) generationStatus = checkMessageGenerationArgument(end);
        StoredMessageRewriteResult result = STORED_MESSAGE_REWRITE_INVALID;
        if (valid && generationStatus == MESSAGE_GENERATION_ARGUMENT_OK) {
            if (!cancelMessageRestoreForMutation()) {
                serialWrite("ERR:Message restore active\n",
                            sizeof("ERR:Message restore active\n") - 1);
                return;
            }
            result = rewriteStoredMessageInFile(&messageFilePaths, targetIdx, true, 0);
            loadMessageSummaries();
            noteMessageStoreChanged();
        }
        if (generationStatus == MESSAGE_GENERATION_ARGUMENT_STALE) {
            serialWrite("ERR:Stale message index\n", sizeof("ERR:Stale message index\n") - 1);
        } else if (generationStatus == MESSAGE_GENERATION_ARGUMENT_INVALID) {
            serialWrite("ERR:Invalid generation\n", sizeof("ERR:Invalid generation\n") - 1);
        } else if (result == STORED_MESSAGE_REWRITE_INVALID) {
            serialWrite("ERR:Invalid index\n", sizeof("ERR:Invalid index\n") - 1);
        } else if (result == STORED_MESSAGE_REWRITE_ERROR) {
            serialWrite("ERR:Message operation failed\n",
                        sizeof("ERR:Message operation failed\n") - 1);
        } else {
            serialWrite("OK:Message deleted\n", sizeof("OK:Message deleted\n") - 1);
        }
    } else if (strncmp(cmd, "MSG_READ ", 9) == 0) {
        MessageStoreLock lock;
        if (!recoverMessageStoreForAction()) {
            serialWrite("ERR:Message operation failed\n",
                        sizeof("ERR:Message operation failed\n") - 1);
            return;
        }
        int targetIdx = -1;
        int readState = 1;
        const char *end = NULL;
        bool valid = parseMessageIndex(cmd + 9, &targetIdx, &end);
        if (valid && *end != 0) {
            if (!isspace((unsigned char)*end)) {
                valid = false;
            } else {
                while (isspace((unsigned char)*end)) end++;
                if (*end != 0) valid = parseMessageReadState(end, &readState, &end);
            }
        }
        MessageGenerationArgument generationStatus = MESSAGE_GENERATION_ARGUMENT_OK;
        if (valid) generationStatus = checkMessageGenerationArgument(end);
        StoredMessageRewriteResult result = STORED_MESSAGE_REWRITE_INVALID;
        if (valid && generationStatus == MESSAGE_GENERATION_ARGUMENT_OK) {
            if (!cancelMessageRestoreForMutation()) {
                serialWrite("ERR:Message restore active\n",
                            sizeof("ERR:Message restore active\n") - 1);
                return;
            }
            result = rewriteStoredMessageInFile(
                &messageFilePaths, targetIdx, false, readState);
            loadMessageSummaries();
            noteMessageStoreChanged();
        }
        if (generationStatus == MESSAGE_GENERATION_ARGUMENT_STALE) {
            serialWrite("ERR:Stale message index\n", sizeof("ERR:Stale message index\n") - 1);
        } else if (generationStatus == MESSAGE_GENERATION_ARGUMENT_INVALID) {
            serialWrite("ERR:Invalid generation\n", sizeof("ERR:Invalid generation\n") - 1);
        } else if (result == STORED_MESSAGE_REWRITE_INVALID) {
            serialWrite("ERR:Invalid index\n", sizeof("ERR:Invalid index\n") - 1);
        } else if (result == STORED_MESSAGE_REWRITE_ERROR) {
            serialWrite("ERR:Message operation failed\n",
                        sizeof("ERR:Message operation failed\n") - 1);
        } else {
            serialWrite("OK:Message updated\n", sizeof("OK:Message updated\n") - 1);
        }
    } else if (strncmp(cmd, "FACTORY_RESET", 13) == 0) {
        MessageStoreLock lock;
        // Erase config and messages, reboot
        msgRestoreActive = false;
        remove(MSG_RESTORE_FILE);
        remove(MSG_BACKUP_FILE);
        remove(MSG_TEMP_FILE);
        remove("/spiffs/config.json");
        remove(CUSTOM_RINGTONE_FILE);
        remove(CUSTOM_RINGTONE_TEMP_FILE);
        remove(CUSTOM_RINGTONE_BACKUP_FILE);
        remove("/spiffs/messages.csv");
        serialWrite("OK:Factory reset\n", 17);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (strncmp(cmd, "SPIFFS_LS", 9) == 0) {
        // List files in /spiffs with sizes
        DIR *dir = opendir("/spiffs");
        if (dir != NULL) {
            struct dirent *entry;
            serialWrite("FILES_BEGIN\n", 12);
            while ((entry = readdir(dir)) != NULL) {
                char path[64];
                snprintf(path, sizeof(path), "/spiffs/%.50s", entry->d_name);
                struct stat st;
                if (stat(path, &st) == 0) {
                    char line[128];
                    int len = snprintf(line, sizeof(line), "%.100s %lu bytes\n",
                                       entry->d_name, (unsigned long)st.st_size);
                    serialWrite(line, len);
                } else {
                    char line[64];
                    int len = snprintf(line, sizeof(line), "%.60s\n", entry->d_name);
                    serialWrite(line, len);
                }
            }
            serialWrite("FILES_END\n", 10);
            closedir(dir);
        } else {
            serialWrite("ERR:Cannot open /spiffs\n", sizeof("ERR:Cannot open /spiffs\n") - 1);
        }
    } else if (strncmp(cmd, "SPLASH", 6) == 0) {
        // Redisplay splash screen on demand (no reset needed)
        if (displayReady) {
            uiHandler.splashScreen(true);
            displayActivityPending = true;
            serialWrite("OK:Splash shown\n", sizeof("OK:Splash shown\n") - 1);
            serialWrite("EVT:SCREEN\n", 11); // trigger web tool capture
        } else {
            serialWrite("ERR:Display not ready\n", 22);
        }
    } else if (strncmp(cmd, "REBOOT", 6) == 0) {
        serialWrite("OK:Rebooting\n", 13);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else if (strncmp(cmd, "STATUS", 6) == 0) {
        char buf[128];
        int len = snprintf(buf, sizeof(buf),
            "STATUS:uptime=%lu,rssi=%d,xtime=%d,free_heap=%lu\n",
            (unsigned long)(esp_timer_get_time() / 1000000),
            RSSI, gotXTIME ? 1 : 0,
            (unsigned long)esp_get_free_heap_size());
        serialWrite(buf, len);
    } else if (strncmp(cmd, "SCREEN_CAPTURE", 14) == 0) {
        if (!displayReady) {
            serialWrite("ERR:Display not ready yet\n", 26);
            return;
        }
        // Send framebuffer as hex-encoded lines (32 bytes / 64 hex chars per line)
        // Uses manual hex conversion (much faster than snprintf per byte)
        static const char hexChars[] = "0123456789ABCDEF";
        uint8_t *fb = uiHandler.getFramebuffer();
        size_t fbSize = uiHandler.getFramebufferSize();
        serialWrite("SCREEN_BEGIN\n", 13);
        char hexLine[65];
        for (size_t i = 0; i < fbSize; i += 32) {
            size_t chunkLen = (fbSize - i) < 32 ? (fbSize - i) : 32;
            for (size_t j = 0; j < chunkLen; j++) {
                uint8_t b = fb[i + j];
                hexLine[j * 2]     = hexChars[(b >> 4) & 0x0F];
                hexLine[j * 2 + 1] = hexChars[b & 0x0F];
            }
            hexLine[chunkLen * 2] = 0;
            serialWrite(hexLine, chunkLen * 2);
            serialWrite("\n", 1);
            // Yield to other tasks between chunks to avoid starving the WDT
            if ((i & 0x7F) == 0) vTaskDelay(1);
        }
        serialWrite("SCREEN_END\n", 11);
    } else if (strncmp(cmd, "BTN_UP", 6) == 0) {
        btnUpPending = true;
        serialWrite("OK:BTN_UP\n", 10);
    } else if (strncmp(cmd, "BTN_OK", 6) == 0) {
        btnOkPending = true;
        serialWrite("OK:BTN_OK\n", 10);
    } else if (strncmp(cmd, "BTN_DOWN", 8) == 0) {
        btnDownPending = true;
        serialWrite("OK:BTN_DOWN\n", 12);
    } else if (strncmp(cmd, "SIM_MSG ", 8) == 0) {
        // Simulate message reception: SIM_MSG <ric> <rssi> <text>
        // Injects a fake message through the same path as the radio task.
        const char *p = cmd + 8;
        int simRic = atoi(p);
        const char *sp1 = strchr(p, ' ');
        if (sp1 == NULL) {
            serialWrite("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n", sizeof("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n") - 1);
            return;
        }
        int simRssi = atoi(sp1 + 1);
        const char *sp2 = strchr(sp1 + 1, ' ');
        if (sp2 == NULL) {
            serialWrite("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n", sizeof("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n") - 1);
            return;
        }
        const char *simText = sp2 + 1;

        // Copy into the global message buffer (same as radio task)
        strncpy(message, simText, sizeof(message) - 1);
        message[sizeof(message) - 1] = 0;

        if (DEBUG_VERBOSE == RADIO_VERBOSE_RIC) {
            ESP_LOGI(TAG_MAIN, "SIM_MSG: ric=%d rssi=%d", simRic, simRssi);
        } else if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
            ESP_LOGI(TAG_MAIN, "SIM_MSG: ric=%d rssi=%d text='%.40s'", simRic, simRssi, message);
        }

        bool matched = processIncomingMessage(simRic, simRssi, message);
        if (matched) {
            serialWrite("OK:Simulated\n", 13);
        } else {
            serialWrite("ERR:RIC not configured\n", 23);
        }
    } else {
        serialWrite("ERR:Unknown command\n", 20);
    }
}

void vSerialTask(void *pvParameters) {
    // Use stdin/stdout instead of UART driver.
    // On S3 Mini: routes through USB-JTAG (native USB port)
    // On TTGO: routes through UART0 → CP2102 bridge
    // This works on both boards without hardware-specific code.

    // Set stdin to non-blocking mode
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    ESP_LOGI(TAG_MAIN, "Serial command interface ready (stdin/stdout)");

    int cmdLen = 0;
    bool cmdOverflow = false;
    uint8_t rxBuf[256];

    for (;;) {
        int len = read(STDIN_FILENO, rxBuf, sizeof(rxBuf));
        if (len > 0) {
            for (int i = 0; i < len; i++) {
                char c = (char)rxBuf[i];
                if (c == '\n' || c == '\r') {
                    if (cmdOverflow) {
                        serialWrite("ERR:Command too long\n", sizeof("ERR:Command too long\n") - 1);
                        cmdOverflow = false;
                        cmdLen = 0;
                    } else if (cmdLen > 0) {
                        cmdBuf[cmdLen] = 0;
                        ESP_LOGI(TAG_MAIN, "Serial cmd (%d bytes): %.40s", cmdLen, cmdBuf);
                        serialHandleCommand(cmdBuf);
                        cmdLen = 0;
                    }
                } else if (!cmdOverflow) {
                    if (cmdLen < SERIAL_CMD_MAX - 1) {
                        cmdBuf[cmdLen++] = c;
                    } else {
                        cmdOverflow = true;
                        cmdLen = 0;
                        ESP_LOGW(TAG_MAIN, "Serial cmd buffer overflow; discarding command");
                    }
                }
            }
            vTaskDelay(1);
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void app_main() {
    // Create serial mutex before any task can write to stdout
    serialMutex = xSemaphoreCreateMutex();
    messageStoreMutex = xSemaphoreCreateRecursiveMutexStatic(&messageStoreMutexStorage);
    if (messageStoreMutex == NULL) {
        ESP_LOGE(TAG_MAIN, "Failed to create incoming message mutex");
        esp_restart();
        return;
    }
    notificationMutex = xSemaphoreCreateMutex();
    if (notificationMutex == NULL) {
        ESP_LOGE(TAG_MAIN, "Failed to create message notification mutex");
    }

#if defined(S3MINI) && defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t usbSerialConfig = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        usbSerialConfig.tx_buffer_size = 2048;
        usbSerialConfig.rx_buffer_size = 4096;
        esp_err_t usbErr = usb_serial_jtag_driver_install(&usbSerialConfig);
        if (usbErr != ESP_OK) {
            ESP_LOGE(TAG_MAIN, "Failed to install USB Serial JTAG driver (%d)", (int)usbErr);
        }
    }
    if (usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_vfs_use_driver();
        ESP_LOGI(TAG_MAIN, "USB Serial JTAG driver initialized for serial I/O");
    }
#endif

    // --- Start serial task FIRST so we always have debug connectivity,
    // even if display/radio/SPIFFS init blocks or fails ---
    xTaskCreate(vSerialTask, "SerialTask", 8192, NULL, SerialTaskPriority, NULL);
    ESP_LOGI(TAG_MAIN, "Serial task started early");

    {
        // The serial task starts early for diagnostics. Keep storage clients
        // out until recovery, configuration, the final index map, and its
        // generation have all been published as one boot state.
        MessageStoreLock lock;
        messageStoreReady = ensureSpiffsRegistered() && recoverMessageStore();
        readConfig();
        applyTimezone();
        dumpMessages();
        loadMessageSummaries();
        noteMessageStoreChanged();
    }
    if (!messageStoreReady) {
        ESP_LOGE(TAG_SPIFFS,
                 "Initial message storage recovery failed; later commands will retry");
    }

#if defined(S3MINI) && defined(ST7567)
    // --- Initialize shared SPI bus for both display (ST7567) and radio ---
    // The display doesn't use MISO, but the radio does. Initialize the bus
    // once with all pins so both devices can share it. Each device adds
    // itself to the bus with its own CS pin.
    {
        spi_bus_config_t sharedBus = {};
        sharedBus.sclk_io_num   = SCK;       // 12 (shared with display)
        sharedBus.mosi_io_num   = MOSI;      // 11 (shared with display)
        sharedBus.miso_io_num   = LORA_MISO; // 13 (radio only, display ignores)
        sharedBus.quadwp_io_num = -1;
        sharedBus.quadhd_io_num = -1;
        sharedBus.max_transfer_sz = 512;
        esp_err_t ret = spi_bus_initialize(SPI2_HOST, &sharedBus, SPI_DMA_CH_AUTO);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG_MAIN, "Shared SPI bus init failed: %d", ret);
        } else {
            ESP_LOGI(TAG_MAIN, "Shared SPI bus initialized (SCK=%d MOSI=%d MISO=%d)",
                     SCK, MOSI, LORA_MISO);
        }
    }
#endif

    ESP_LOGI(TAG_MAIN, "Initializing display...");
    uiHandler.init(CALLSIGN, TAG_UI, CODE_REV, ESP_LOG_WARN);
    ESP_LOGI(TAG_MAIN, "Display initialized, showing splash");
    uiHandler.splashScreen();
    displayReady = true;

    // --- GPIO init ---
    gpio_set_direction(LED, GPIO_MODE_OUTPUT);
    gpio_set_direction(BUZZER, GPIO_MODE_OUTPUT);
    gpio_set_direction(VIBRATOR, GPIO_MODE_OUTPUT);
    gpio_set_level(BUZZER, 0);
    gpio_set_level(VIBRATOR, 0);

    gpio_config_t btnConf = {
        .pin_bit_mask = (1ULL << UP) | (1ULL << OK) | (1ULL << DOWN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&btnConf);

    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(UP, gpio_isr_handler, (void *)UP);
    gpio_isr_handler_add(OK, gpio_isr_handler, (void *)OK);
    gpio_isr_handler_add(DOWN, gpio_isr_handler, (void *)DOWN);

    // --- Log levels (system + per-tag) ---
    applyLogLevels();

    // --- Watchdog ---
    // Handle case where TWDT was already initialized (e.g. after esp_restart()
    // which doesn't fully reset peripheral state on ESP32-S3)
    esp_task_wdt_config_t wdtConfig = {
        .timeout_ms      = WDT_TIMEOUT_S * 1000,
        .idle_core_mask  = 0,
        .trigger_panic   = true,
    };
    esp_err_t wdtErr = esp_task_wdt_init(&wdtConfig);
    if (wdtErr == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG_MAIN, "TWDT already initialized, reconfiguring...");
        esp_task_wdt_deinit();
        wdtErr = esp_task_wdt_init(&wdtConfig);
    }
    if (wdtErr != ESP_OK) {
        ESP_LOGW(TAG_MAIN, "TWDT init failed (%d), continuing without watchdog", wdtErr);
    }

    // --- Tasks (serial already started at top of app_main) ---
    xTaskCreate(vLedTask, "LedTask", 2048, NULL, LedTaskPriority, NULL);
    xTaskCreate(vUITask, "UITask", 12288, NULL, UITaskPriority, NULL);
    xTaskCreate(vRadioTask, "RadioTask", 8192, NULL, RadioTaskPriority, NULL);
    xTaskCreate(vWifiTask, "WifiTask", 12288, NULL, WifiTaskPriority, NULL);

    ESP_LOGI(TAG_MAIN, "All tasks started. app_main returning.");
    // app_main can return: FreeRTOS scheduler keeps running the tasks.
}
