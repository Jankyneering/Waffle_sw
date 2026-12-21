#include <cJSON.h>
#include <dirent.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_http_client.h>
#include <esp_http_server.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <lwip/ip4_addr.h>
#include <nvs_flash.h>
#include <fcntl.h>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "UIHandler.h"
#include "radioHandler.h"
#include "messageStore.h"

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
static bool clockValid          = false;
static volatile int RSSI        = -180;

#define NOTIFY_VIBRATE 0x01
#define NOTIFY_BUZZER  0x02
#define NOTIFY_FLASH   0x04

#define MESSAGE_NOTIFICATION_QUEUE_LENGTH 8
typedef struct {
    char text[512];
    int messageIndex;
    uint8_t mask;
} MessageNotification;

static QueueHandle_t messageNotificationQueue = NULL;
static SemaphoreHandle_t messageStoreMutex = NULL;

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
    char comment[RIC_COMMENT_MAX];
} RicEntry;

char CALLSIGN[32] = "N0CALL";
int XTIME_ADDRESS = 208;
int TIMEZONE_OFFSET_H = 0;
bool MSG_NEWEST_FIRST = true;
int DEBUG_VERBOSE = RADIO_VERBOSE_RIC;
double FREQUENCY_MHZ = FREQUENCY;
double OFFSET_MHZ = OFFSET;
RicEntry rics[MAX_RICS];

// === WiFi / DAPNET Handover Configuration ===
#define MAX_WIFI_NETWORKS 32
#define WIFI_SSID_MAX 32
#define WIFI_PASS_MAX 64
#define DAPNET_USER_MAX 32
#define DAPNET_PASS_MAX 64
#define PUSH_TOKEN_MAX 65
#define PUSH_HTTP_PORT 80
#define PUSH_HTTP_PATH "/page"
#define PUSH_BODY_MAX 2048

typedef struct {
    char ssid[WIFI_SSID_MAX];
    char password[WIFI_PASS_MAX];
} WiFiNetwork;

bool WIFI_ENABLED = false;
int WIFI_CHECK_INTERVAL_MIN = 5;  // minutes between DAPNET fetch attempts
char DAPNET_USER[DAPNET_USER_MAX] = "";
char DAPNET_PASS[DAPNET_PASS_MAX] = "";
bool PUSH_ENABLED = false;
char PUSH_TOKEN[PUSH_TOKEN_MAX] = "";
WiFiNetwork wifiNetworks[MAX_WIFI_NETWORKS];

// WiFi runtime state (for status icon and task coordination)
typedef enum {
    WIFI_STATE_OFF = 0,      // WiFi disabled or idle between checks
    WIFI_STATE_SCANNING,     // Scanning for known networks
    WIFI_STATE_CONNECTING,   // Connecting to a known network
    WIFI_STATE_FETCHING,     // Fetching DAPNET messages
    WIFI_STATE_ERROR,        // Last attempt failed
    WIFI_STATE_LISTENING,
} WiFiState;

static volatile WiFiState wifiState = WIFI_STATE_OFF;
static volatile bool wifiConnected = false;
static time_t lastDapnetFetch = 0;  // Unix timestamp of last successful fetch
static EventGroupHandle_t wifiEventGroup = NULL;
static httpd_handle_t pushServer = NULL;
static const int WIFI_CONNECTED_BIT = BIT0;
static const int WIFI_FAIL_BIT = BIT1;
static const int WIFI_CONFIG_BIT = BIT2;

#define DAPNET_API_URL "http://hampager.de/api/calls"
#define DAPNET_LAST_FILE "/spiffs/dapnet_last.txt"
#define WIFI_NTP_SERVER "pool.ntp.org"

static const UBaseType_t UITaskPriority    = 2;
static const UBaseType_t RadioTaskPriority = 3;
static const UBaseType_t LedTaskPriority   = 1;
static const UBaseType_t SerialTaskPriority = 1;
static const UBaseType_t WifiTaskPriority  = 1;

static const char *TAG_MAIN   = "[MAIN      ]";
static const char *TAG_UI     = "[UI_Handler]";
static const char *TAG_LED    = "[LED       ]";
static const char *TAG_RADIO  = "[RADIO     ]";
static const char *TAG_WIFI   = "[WIFI      ]";
static const char *TAG_SPIFFS = "[SPIFFS    ]";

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

// Forward declarations (functions defined later in file)
static void serialWrite(const char *data, size_t len);
static void saveConfig();
static int loadMessageSummaries(int *listedCount = nullptr);
static void loadRicSummaries();

static void logRicRangeWarning(int index, int address) {
    if (address != -1 && (address < 0 || address > POCSAG_MAX_RIC)) {
        ESP_LOGW(TAG_SPIFFS,
                 "RIC[%d]=%d is outside the 21-bit POCSAG RF range 0..%d; value kept unchanged",
                 index, address, POCSAG_MAX_RIC);
    }
}

// Static buffer for message file read/write operations (16KB in BSS, not stack).
// Task stacks are heap-allocated on ESP32-S3 — a 16KB stack array overflows
// the stack and corrupts adjacent heap metadata (TLSF assert on next malloc).
#define MSG_LINES_MAX 64
#define MSG_LINE_LEN 384
static char msgLines[MSG_LINES_MAX][MSG_LINE_LEN];
static int msgFileIndices[UI_MSG_LIST_SIZE];

#ifdef SSD1306
UIHandler uiHandler(PIN_SDA, PIN_SCL);
#endif
#ifdef ST7567
UIHandler uiHandler(MOSI, SCK, LCD_CS, LCD_DC, LCD_RST, LCD_BACKLIGHT);
#endif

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
    .max_files              = 5,
    .format_if_mount_failed = true,
};

static int sanitizeTimezoneOffset(int offset) {
    if (offset < -12) return -12;
    if (offset > 14) return 14;
    return offset;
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

static void applyTimezone() {
    char tz[32];
    if (TIMEZONE_OFFSET_H == 0) {
        snprintf(tz, sizeof(tz), "UTC0");
    } else {
        snprintf(tz, sizeof(tz), "UTC%+d", -TIMEZONE_OFFSET_H);
    }
    if (setenv("TZ", tz, 1) != 0) {
        ESP_LOGE(TAG_MAIN, "Failed to set timezone");
        return;
    }
    tzset();
}

void readConfig() {
    // Initialize defaults: all slots unused, notifications off
    for (int i = 0; i < MAX_RICS; i++) {
        rics[i].address = -1;
        rics[i].enabled = false;
        rics[i].notify = false;
        rics[i].notifyVibrate = false;
        rics[i].notifyBuzzer = false;
        rics[i].notifyFlash = false;
        rics[i].comment[0] = 0;
    }

    FREQUENCY_MHZ = FREQUENCY;
    OFFSET_MHZ = OFFSET;

    // WiFi defaults
    WIFI_ENABLED = false;
    WIFI_CHECK_INTERVAL_MIN = 5;
    TIMEZONE_OFFSET_H = 0;
    MSG_NEWEST_FIRST = true;
    DEBUG_VERBOSE = RADIO_VERBOSE_RIC;
    resetLoggerConfig();
    DAPNET_USER[0] = 0;
    DAPNET_PASS[0] = 0;
    PUSH_ENABLED = false;
    PUSH_TOKEN[0] = 0;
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

    cJSON *xtime_address = cJSON_GetObjectItem(root, "XTIME_ADDRESS");
    if (xtime_address != NULL && cJSON_IsNumber(xtime_address)) {
        ESP_LOGI(TAG_SPIFFS, "XTIME_ADDRESS: %d", xtime_address->valueint);
        XTIME_ADDRESS = xtime_address->valueint;
    }

    cJSON *timezoneOffset = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
    if (timezoneOffset != NULL && cJSON_IsNumber(timezoneOffset)) {
        TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezoneOffset->valueint);
    }

    parseRadioConfig(root);
    parseMessageConfig(root);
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
                // New format: {"a":addr,"en":0/1,"no":0/1,"vi":0/1,"bu":0/1,"fl":0/1,"c":"comment"}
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
            } else if (cJSON_IsArray(addr)) {
                // Old format: [address, priority, "comment"] — migrate to new model
                cJSON *a0 = cJSON_GetArrayItem(addr, 0);
                cJSON *a1 = cJSON_GetArrayItem(addr, 1);
                cJSON *a2 = cJSON_GetArrayItem(addr, 2);
                if (a0 != NULL && a1 != NULL) {
                    rics[i].address = a0->valueint;
                    // Old priority 1=high, 2=normal → map to enabled+notify
                    rics[i].enabled = (a0->valueint != -1);
                    rics[i].notify = (a1->valueint == 1); // priority 1 → notify
                    rics[i].notifyVibrate = false;
                    rics[i].notifyBuzzer = (a1->valueint == 1);
                    rics[i].notifyFlash = (a1->valueint == 1);
                    if (a2 != NULL && cJSON_IsString(a2)) {
                        strncpy(rics[i].comment, a2->valuestring, RIC_COMMENT_MAX - 1);
                        rics[i].comment[RIC_COMMENT_MAX - 1] = 0;
                    }
                    ESP_LOGI(TAG_SPIFFS, "RIC[%d]: %d (legacy prio=%d) '%s'",
                             i, rics[i].address, a1->valueint, rics[i].comment);
                    logRicRangeWarning(i, rics[i].address);
                    i++;
                }
            }
        }
    }

    // === WiFi / DAPNET settings ===
    cJSON *wifiEnabled = cJSON_GetObjectItem(root, "WIFI_ENABLED");
    if (wifiEnabled != NULL && cJSON_IsBool(wifiEnabled)) {
        WIFI_ENABLED = cJSON_IsTrue(wifiEnabled);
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

    cJSON *pushEnabled = cJSON_GetObjectItem(root, "PUSH_ENABLED");
    if (pushEnabled != NULL && cJSON_IsBool(pushEnabled)) {
        PUSH_ENABLED = cJSON_IsTrue(pushEnabled);
    }

    cJSON *pushToken = cJSON_GetObjectItem(root, "PUSH_TOKEN");
    if (pushToken != NULL && cJSON_IsString(pushToken)) {
        strncpy(PUSH_TOKEN, pushToken->valuestring, PUSH_TOKEN_MAX - 1);
        PUSH_TOKEN[PUSH_TOKEN_MAX - 1] = 0;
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

void setTime(const char *msg) {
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
    ESP_LOGI(TAG_RADIO, "Setting time from %s: %s", utc ? "UTC" : "local", asctime(&tm));
    struct timeval now = {.tv_sec = t, .tv_usec = 0};
    if (settimeofday(&now, NULL) != 0) {
        ESP_LOGE(TAG_MAIN, "Failed to set system time");
        return;
    }
    clockValid = true;
    gotXTIME = true;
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

// Load message summaries from SPIFFS into UIHandler
static int loadMessageSummaries(int *listedCount) {
    MessageStoreLock lock;
    for (int i = 0; i < UI_MSG_LIST_SIZE; i++) msgFileIndices[i] = -1;

    FILE *f = fopen("/spiffs/messages.csv", "r");
    if (f == NULL) {
        uiHandler.setMessageCount(0);
        uiHandler.setUnreadCount(0);
        uiHandler.setLastMessagePreview(nullptr);
        if (listedCount != nullptr) *listedCount = 0;
        return 0;
    }

    char line[MSG_LINE_LEN];
    StoredMessage parsed;
    int rawCount = 0;
    int totalCount = 0;
    while (rawCount < MSG_LINES_MAX && fgets(line, sizeof(line), f)) {
        if (parseStoredMessage(line, &parsed)) totalCount++;
        rawCount++;
    }

    if (totalCount == 0) {
        fclose(f);
        uiHandler.setMessageCount(0);
        uiHandler.setUnreadCount(0);
        uiHandler.setLastMessagePreview(nullptr);
        if (listedCount != nullptr) *listedCount = 0;
        return 0;
    }

    int start = MSG_NEWEST_FIRST && totalCount > UI_MSG_LIST_SIZE
                    ? totalCount - UI_MSG_LIST_SIZE
                    : 0;
    int end = start + UI_MSG_LIST_SIZE;
    if (end > totalCount) end = totalCount;

    rewind(f);
    int rawIndex = 0;
    int validIndex = 0;
    int count = 0;
    int unread = 0;
    while (rawIndex < MSG_LINES_MAX && fgets(line, sizeof(line), f)) {
        if (!parseStoredMessage(line, &parsed)) {
            rawIndex++;
            continue;
        }
        if (validIndex == totalCount - 1) {
            uiHandler.setLastMessagePreview(parsed.text);
        }

        if (validIndex >= start && validIndex < end) {
            int uiIndex = MSG_NEWEST_FIRST ? end - 1 - validIndex : validIndex - start;
            const char *comment = "";
            for (int i = 0; i < MAX_RICS; i++) {
                if (rics[i].address == parsed.address && rics[i].address != -1) {
                    comment = rics[i].comment;
                    break;
                }
            }
            msgFileIndices[uiIndex] = rawIndex;
            uiHandler.setMessageSummary(uiIndex, parsed.readFlag != 0, parsed.address,
                                        parsed.rssi, comment, parsed.text, parsed.timestamp);
            if (!parsed.readFlag) unread++;
            count++;
        }
        validIndex++;
        rawIndex++;
    }
    fclose(f);

    ESP_LOGI(TAG_SPIFFS, "loadMessageSummaries: count=%d unread=%d total=%d newest=%d",
             count, unread, totalCount, MSG_NEWEST_FIRST ? 1 : 0);
    uiHandler.setMessageCount(count);
    uiHandler.setUnreadCount(unread);
    if (listedCount != nullptr) *listedCount = count;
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
    int rawIndex = 0;
    while (rawIndex <= fileIndex && fgets(line, sizeof(line), f)) {
        if (rawIndex == fileIndex) {
            StoredMessage parsed;
            if (parseStoredMessage(line, &parsed)) {
                uiHandler.displayMessage(parsed.text, parsed.timestamp);
            }
            break;
        }
        rawIndex++;
    }
    fclose(f);
}

// Handle pending actions from the UI state machine
static void handleUIActions() {
    int msgIndex = -1;
    int action = uiHandler.getPendingAction(&msgIndex);
    if (action == UI_ACTION_NONE) return;
    MessageStoreLock lock;

    switch (action) {
    case 100: // Load message text for detail view
        loadMessageText(msgIndex);
        break;

    case UI_ACTION_MARK_READ:
    case UI_ACTION_MARK_UNREAD: {
        int readState = (action == UI_ACTION_MARK_READ) ? 1 : 0;
        int fileIndex = mapMessageFileIndex(msgIndex);
        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f != NULL) {
            int count = 0;
            while (count < MSG_LINES_MAX && fgets(msgLines[count], sizeof(msgLines[count]), f)) count++;
            fclose(f);
            if (fileIndex >= 0 && fileIndex < count) {
                StoredMessage parsed;
                if (parseStoredMessage(msgLines[fileIndex], &parsed)) {
                    parsed.readFlag = readState;
                    formatStoredMessage(msgLines[fileIndex], MSG_LINE_LEN, &parsed);
                }

                FILE *out = fopen("/spiffs/messages.csv", "w");
                if (out != NULL) {
                    for (int i = 0; i < count; i++) fputs(msgLines[i], out);
                    fclose(out);
                }
            }
            loadMessageSummaries();
        }
        break;
    }

    case UI_ACTION_DELETE_MSG: {
        int fileIndex = mapMessageFileIndex(msgIndex);
        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f != NULL) {
            int count = 0;
            while (count < MSG_LINES_MAX && fgets(msgLines[count], sizeof(msgLines[count]), f)) count++;
            fclose(f);
            FILE *out = fopen("/spiffs/messages.csv", "w");
            if (out != NULL) {
                for (int i = 0; i < count; i++) {
                    if (i != fileIndex) fputs(msgLines[i], out);
                }
                fclose(out);
            }
            loadMessageSummaries();
        }
        break;
    }

    case UI_ACTION_ERASE_ALL: {
        FILE *f = fopen("/spiffs/messages.csv", "w");
        if (f != NULL) fclose(f);
        loadMessageSummaries();
        break;
    }

    case UI_ACTION_FACTORY_RESET:
        remove("/spiffs/config.json");
        remove("/spiffs/messages.csv");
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

    case UI_ACTION_WIFI_TOGGLED: {
        WIFI_ENABLED = uiHandler.getWifiEnabled();
        uiHandler.setWifiEnabled(WIFI_ENABLED);
        ESP_LOGI(TAG_MAIN, "WiFi toggled: enabled=%d", WIFI_ENABLED);
        saveConfig();
        break;
    }

    case UI_ACTION_MSG_ORDER_TOGGLED: {
        MSG_NEWEST_FIRST = uiHandler.getMsgNewestFirst();
        saveConfig();
        loadMessageSummaries();
        break;
    }

    case UI_ACTION_DEBUG_VERBOSE_CHANGED: {
        DEBUG_VERBOSE = sanitizeVerboseMode(uiHandler.getDebugVerbose());
        sxradio.setVerboseMode(DEBUG_VERBOSE);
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
    loadMessageSummaries();
    loadRicSummaries();
    uiHandler.setWifiEnabled(WIFI_ENABLED);
    uiHandler.setWifiState((int)wifiState);
    uiHandler.redraw();

    uint32_t currentTimeS  = 0;
    uint32_t RSSIlastTimeS = 0;
    uint32_t UILastAction  = 0;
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
                UILastAction = currentTimeS;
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
#ifndef DISPLAY_ALWAYS_ON
        if (currentTimeS - UILastAction > DISPLAY_SLEEP_TIME && !uiHandler.sleepFlag) {
            ESP_LOGI(TAG_MAIN, "UI going to sleep");
            uiHandler.sleep();
        }
#endif
        if (currentTimeS - UILastAction > BACKLIGHT_SLEEP_TIME && uiHandler.getBacklightState()) {
            uiHandler.backlight(0);
        }

        // --- Redraw on demand ---
        if (uiHandler.getRedrawFlag() > 0) {
            UILastAction = currentTimeS;
            uiHandler.redraw();
            uiHandler.backlight(1);
            uiHandler.sleepFlag ? uiHandler.sleep() : uiHandler.wake();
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

        // --- New message with notifications ---
        MessageNotification notification;
        UIState uiState = uiHandler.getState();
        if (messageNotificationQueue != NULL &&
            uiState != UI_STATE_POPUP_MESSAGE && uiState != UI_STATE_MARK_READ &&
            xQueueReceive(messageNotificationQueue, &notification, 0) == pdTRUE) {
            uiHandler.displayMessage(notification.text);

            // Trigger enabled notification methods
            uint8_t mask = notification.mask;

            if (mask & NOTIFY_BUZZER) {
                gpio_set_level(BUZZER, 1);
                vTaskDelay(pdMS_TO_TICKS(BUZZER_BEEP_MS));
                gpio_set_level(BUZZER, 0);
            }
            if (mask & NOTIFY_VIBRATE) {
                gpio_set_level(VIBRATOR, 1);
                vTaskDelay(pdMS_TO_TICKS(VIBRATOR_PULSE_MS));
                gpio_set_level(VIBRATOR, 0);
            }
            if (mask & NOTIFY_FLASH) {
                for (int f = 0; f < SCREEN_FLASH_COUNT; f++) {
                    uiHandler.backlight(0);
                    vTaskDelay(pdMS_TO_TICKS(SCREEN_FLASH_MS));
                    uiHandler.backlight(1);
                    vTaskDelay(pdMS_TO_TICKS(SCREEN_FLASH_MS));
                }
            }

            // Switch UI to message detail view (stays until button press)
            uiHandler.showMessagePopup(notification.text, notification.messageIndex);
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
// Returns true if the address matched a configured RIC.
static bool processIncomingMessageLocked(int addr, int rssi, const char *incomingMessage, time_t timestamp) {
    address = addr;
    RSSI = rssi;
    newRSSI = true;
    if (timestamp <= 0 && clockValid) timestamp = time(NULL);
    if (timestamp < 0) timestamp = 0;

    if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
        ESP_LOGI(TAG_RADIO, "Msg from %d (RSSI %d): %s", address, RSSI, incomingMessage);
    }

    if (address == XTIME_ADDRESS) {
        setTime(incomingMessage);
    }

    for (int i = 0; i < MAX_RICS; i++) {
        if (rics[i].address == address && rics[i].address != -1) {
            ESP_LOGI(TAG_RADIO, "Address matched slot %d (en=%d no=%d, '%s')",
                     i, rics[i].enabled, rics[i].notify, rics[i].comment);

            if (!rics[i].enabled) {
                ESP_LOGI(TAG_RADIO, "RIC disabled, ignoring message");
                return true; // matched but disabled
            }

            // Store message with read=0 (unread)
            {
                FILE *f = fopen("/spiffs/messages.csv", "a");
                if (f != NULL) {
                    StoredMessage stored = {};
                    stored.format = STORED_MESSAGE_V2;
                    stored.readFlag = 0;
                    stored.address = address;
                    stored.rssi = RSSI;
                    stored.timestamp = (long)timestamp;
                    strncpy(stored.text, incomingMessage, sizeof(stored.text) - 1);
                    char line[MSG_LINE_LEN];
                    if (formatStoredMessage(line, sizeof(line), &stored) > 0) {
                        fputs(line, f);
                    }
                    fclose(f);
                }
            }

            // Push message event to web tool
            {
                char evtBuf[512];
                int evtLen = snprintf(evtBuf, sizeof(evtBuf),
                    "EVT:MSG2,%d,%d,%.31s,%ld,%.300s\n",
                    address, RSSI, rics[i].comment, (long)timestamp, incomingMessage);
                serialWrite(evtBuf, evtLen);
            }

            int listedCount = 0;
            int totalCount = loadMessageSummaries(&listedCount);

            // Trigger notifications if enabled for this RIC
            if (rics[i].notify) {
                MessageNotification notification;
                snprintf(notification.text, sizeof(notification.text), "%d: %.500s", address, incomingMessage);
                notification.messageIndex = -1;
                if (listedCount > 0 && totalCount < MSG_LINES_MAX) {
                    if (MSG_NEWEST_FIRST) {
                        notification.messageIndex = 0;
                    } else if (totalCount <= UI_MSG_LIST_SIZE) {
                        notification.messageIndex = listedCount - 1;
                    }
                }
                notification.mask = 0;
                if (rics[i].notifyVibrate) notification.mask |= NOTIFY_VIBRATE;
                if (rics[i].notifyBuzzer)  notification.mask |= NOTIFY_BUZZER;
                if (rics[i].notifyFlash)   notification.mask |= NOTIFY_FLASH;

                if (messageNotificationQueue == NULL ||
                    xQueueSend(messageNotificationQueue, &notification, 0) != pdTRUE) {
                    ESP_LOGW(TAG_RADIO, "Notification queue unavailable or full; message stored without popup");
                }
            }
            return true;
        }
    }
    return false; // no matching RIC
}

static bool processIncomingMessage(int addr, int rssi, const char *incomingMessage, time_t timestamp = 0) {
    MessageStoreLock lock;
    return processIncomingMessageLocked(addr, rssi, incomingMessage, timestamp);
}

// ============================================================
// WiFi / DAPNET Handover
// ============================================================

static void wifiEventHandler(void *arg, esp_event_base_t eventBase,
                             int32_t eventId, void *eventData) {
    if (eventBase == WIFI_EVENT && eventId == WIFI_EVENT_STA_DISCONNECTED) {
        wifiConnected = false;
        xEventGroupSetBits(wifiEventGroup, WIFI_FAIL_BIT);
    } else if (eventBase == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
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

static bool getWifiIpAddress(char *buf, size_t bufSize) {
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) return false;
    esp_netif_ip_info_t ipInfo;
    if (esp_netif_get_ip_info(netif, &ipInfo) != ESP_OK || ipInfo.ip.addr == 0) {
        return false;
    }
    snprintf(buf, bufSize, IPSTR, IP2STR(&ipInfo.ip));
    return true;
}

typedef enum {
    PUSH_MESSAGE_OK,
    PUSH_MESSAGE_INVALID,
    PUSH_MESSAGE_TOO_LARGE,
} PushMessageStatus;

static PushMessageStatus parsePushMessage(cJSON *root, int *ric, char *text,
                                          size_t textSize, time_t *timestamp) {
    if (root == NULL || !cJSON_IsObject(root)) return PUSH_MESSAGE_INVALID;
    cJSON *messageJson = cJSON_GetObjectItem(root, "message");
    cJSON *extra = cJSON_GetObjectItem(root, "extra");
    if (messageJson == NULL || !cJSON_IsString(messageJson) ||
        messageJson->valuestring == NULL || extra == NULL || !cJSON_IsObject(extra)) {
        return PUSH_MESSAGE_INVALID;
    }
    cJSON *ricJson = cJSON_GetObjectItem(extra, "ric");
    if (ricJson == NULL || !cJSON_IsNumber(ricJson)) return PUSH_MESSAGE_INVALID;
    int parsedRic = ricJson->valueint;
    if (parsedRic <= 0 || parsedRic > POCSAG_MAX_RIC ||
        ricJson->valuedouble != (double)parsedRic) {
        return PUSH_MESSAGE_INVALID;
    }
    size_t messageLen = strlen(messageJson->valuestring);
    if (messageLen >= textSize || messageLen >= STORED_MESSAGE_TEXT_MAX) {
        return PUSH_MESSAGE_TOO_LARGE;
    }
    memcpy(text, messageJson->valuestring, messageLen + 1);
    *ric = parsedRic;
    *timestamp = 0;
    cJSON *receivedAt = cJSON_GetObjectItem(extra, "received_at");
    if (receivedAt != NULL && cJSON_IsString(receivedAt) && receivedAt->valuestring != NULL) {
        *timestamp = parseIso8601(receivedAt->valuestring);
    }
    return PUSH_MESSAGE_OK;
}

static esp_err_t pushHttpError(httpd_req_t *req, const char *status, const char *message) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, message, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t pushHttpHandler(httpd_req_t *req) {
    if (req->method != HTTP_POST) {
        httpd_resp_set_hdr(req, "Allow", "POST");
        return pushHttpError(req, "405 Method Not Allowed", "POST only");
    }
    if (PUSH_TOKEN[0] != 0) {
        char token[PUSH_TOKEN_MAX];
        esp_err_t headerErr = httpd_req_get_hdr_value_str(req, "X-Api-Key", token, sizeof(token));
        if (headerErr != ESP_OK || strcmp(token, PUSH_TOKEN) != 0) {
            return pushHttpError(req, "401 Unauthorized", "Unauthorized");
        }
    }
    if (req->content_len == 0) {
        return pushHttpError(req, "400 Bad Request", "Empty request");
    }
    if (req->content_len >= PUSH_BODY_MAX) {
        return pushHttpError(req, "413 Payload Too Large", "Request too large");
    }

    char body[PUSH_BODY_MAX];
    size_t received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (ret <= 0) return pushHttpError(req, "400 Bad Request", "Incomplete request");
        received += ret;
    }
    body[received] = 0;

    cJSON *root = cJSON_Parse(body);
    int ric = 0;
    char text[STORED_MESSAGE_TEXT_MAX];
    time_t timestamp = 0;
    PushMessageStatus parseStatus = parsePushMessage(root, &ric, text, sizeof(text), &timestamp);
    if (root != NULL) cJSON_Delete(root);
    if (parseStatus == PUSH_MESSAGE_TOO_LARGE) {
        return pushHttpError(req, "413 Payload Too Large", "Message too long");
    }
    if (parseStatus != PUSH_MESSAGE_OK) {
        return pushHttpError(req, "400 Bad Request", "Expected message and extra.ric");
    }

    bool matched = processIncomingMessage(ric, -1, text, timestamp);
    ESP_LOGI(TAG_WIFI, "Bridge push RIC %d: %s", ric, matched ? "matched" : "ignored");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{}", 2);
}

static bool startPushServer() {
    if (pushServer != NULL) return true;
    if (!PUSH_ENABLED || !wifiConnected) return false;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = PUSH_HTTP_PORT;
    config.stack_size = 12288;
    config.max_uri_handlers = 4;
    config.lru_purge_enable = true;
    esp_err_t err = httpd_start(&pushServer, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "Push HTTP server start failed: %d", err);
        pushServer = NULL;
        return false;
    }

    httpd_uri_t page = {};
    page.uri = PUSH_HTTP_PATH;
    page.method = HTTP_POST;
    page.handler = pushHttpHandler;
    err = httpd_register_uri_handler(pushServer, &page);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_WIFI, "Push URI registration failed: %d", err);
        httpd_stop(pushServer);
        pushServer = NULL;
        return false;
    }

    char ip[16];
    if (getWifiIpAddress(ip, sizeof(ip))) {
        ESP_LOGI(TAG_WIFI, "Bridge push receiver: http://%s%s", ip, PUSH_HTTP_PATH);
    }
    return true;
}

static void stopPushServer() {
    if (pushServer != NULL) {
        httpd_stop(pushServer);
        pushServer = NULL;
    }
}

static bool pushPowerSaveAttempted = false;

static void configurePushPowerSave() {
    if (pushPowerSaveAttempted) return;
    pushPowerSaveAttempted = true;
    esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG_WIFI, "WiFi modem sleep unavailable (%d); push receiver remains active", err);
    } else {
        ESP_LOGI(TAG_WIFI, "WiFi modem sleep enabled for bridge pushes");
    }
}

// TODO: Revisit WiFi polling handover. Unfiltered GET /api/calls returns 403
// for this non-admin DAPNET account. Requires read-all permission or a
// companion bridge that filters calls and pushes them to the pager.
// Fetch DAPNET messages via HTTP API and process new ones.
// Returns number of new messages processed, or -1 on error.
static int fetchDapnetMessages() {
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
            // Check if this RIC matches any of our subscribed RICs
            for (int k = 0; k < MAX_RICS; k++) {
                if (rics[k].address == ricAddr && rics[k].address != -1 && rics[k].enabled) {
                    if (DEBUG_VERBOSE == RADIO_VERBOSE_RIC) {
                        ESP_LOGI(TAG_WIFI, "DAPNET msg for RIC %d", ricAddr);
                    } else if (DEBUG_VERBOSE == RADIO_VERBOSE_MESSAGE) {
                        ESP_LOGI(TAG_WIFI, "DAPNET msg for RIC %d: %.50s", ricAddr, text->valuestring);
                    }
                    // Use -1 as RSSI to indicate DAPNET source (no RF RSSI)
                    processIncomingMessage(ricAddr, -1, text->valuestring, callTime);
                    newCount++;
                    break; // Only process once per RIC match
                }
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
    wifiState = WIFI_STATE_CONNECTING;
    wifiConnected = false;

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
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG_WIFI, "Connected to %s", wifiNetworks[netIdx].ssid);
        return true;
    }

    ESP_LOGW(TAG_WIFI, "Connection to %s failed or timed out", wifiNetworks[netIdx].ssid);
    wifiState = WIFI_STATE_ERROR;
    return false;
}

static bool syncTimeOverWifi() {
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
    struct tm timeInfo = {};
    localtime_r(&now, &timeInfo);
    char timeStr[32];
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeInfo);
    ESP_LOGI(TAG_WIFI, "Time synced over WiFi: %s (UTC%+d)", timeStr, TIMEZONE_OFFSET_H);
    clockValid = true;
    gotXTIME = true;
    return true;
}

static void disconnectWiFi() {
    stopPushServer();
    wifiConnected = false;
    pushPowerSaveAttempted = false;
    if (!PUSH_ENABLED) {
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

    // Initial delay before first check (let system stabilize)
    vTaskDelay(pdMS_TO_TICKS(10000));

    for (;;) {
        EventBits_t configBits = xEventGroupWaitBits(wifiEventGroup, WIFI_CONFIG_BIT,
                                      pdTRUE, pdFALSE, 0);
        if ((configBits & WIFI_CONFIG_BIT) && (wifiConnected || pushServer != NULL)) {
            disconnectWiFi();
        }
        if (!WIFI_ENABLED) {
            if (wifiConnected || pushServer != NULL) disconnectWiFi();
            wifiState = WIFI_STATE_OFF;
            xEventGroupWaitBits(wifiEventGroup, WIFI_CONFIG_BIT,
                                pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
            continue;
        }

        if ((!PUSH_ENABLED || !wifiConnected) && (wifiConnected || pushServer != NULL)) {
            disconnectWiFi();
        }

        if (PUSH_ENABLED && wifiConnected) {
            wifiState = WIFI_STATE_LISTENING;
            configurePushPowerSave();
            if (!startPushServer()) wifiState = WIFI_STATE_ERROR;

            bool interrupted = false;
            for (int i = 0; i < WIFI_CHECK_INTERVAL_MIN * 60; i++) {
                EventBits_t bits = xEventGroupWaitBits(wifiEventGroup,
                    WIFI_CONFIG_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
                if (bits != 0 || !WIFI_ENABLED || !PUSH_ENABLED || !wifiConnected) {
                    interrupted = true;
                    break;
                }
            }
            EventBits_t pendingBits = xEventGroupGetBits(wifiEventGroup);
            if (interrupted || (pendingBits & (WIFI_CONFIG_BIT | WIFI_FAIL_BIT)) ||
                !WIFI_ENABLED || !PUSH_ENABLED || !wifiConnected) {
                disconnectWiFi();
                continue;
            }

            if (DAPNET_USER[0] != 0 && DAPNET_PASS[0] != 0) {
                wifiState = WIFI_STATE_FETCHING;
                int count = fetchDapnetMessages();
                if (count >= 0) ESP_LOGI(TAG_WIFI, "Fetched %d new messages", count);
            }
            wifiState = pushServer != NULL ? WIFI_STATE_LISTENING : WIFI_STATE_ERROR;
            continue;
        }

        ESP_LOGI(TAG_WIFI, "Starting WiFi check cycle...");
        int netIdx = scanForKnownNetworks();
        if (netIdx >= 0) {
            if (connectToNetwork(netIdx)) {
                syncTimeOverWifi();
                if (PUSH_ENABLED) {
                    configurePushPowerSave();
                    bool listening = startPushServer();
                    wifiState = listening ? WIFI_STATE_LISTENING : WIFI_STATE_ERROR;
                    if (DAPNET_USER[0] != 0 && DAPNET_PASS[0] != 0) {
                        wifiState = WIFI_STATE_FETCHING;
                        int count = fetchDapnetMessages();
                        if (count >= 0) ESP_LOGI(TAG_WIFI, "Fetched %d new messages", count);
                        wifiState = listening ? WIFI_STATE_LISTENING : WIFI_STATE_ERROR;
                    }
                    continue;
                }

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

        ESP_LOGI(TAG_WIFI, "Sleeping for %d minutes", WIFI_CHECK_INTERVAL_MIN);
        for (int i = 0; i < WIFI_CHECK_INTERVAL_MIN * 60 && WIFI_ENABLED; i++) {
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

    if (sxradio.startRx() != 0) {
        ESP_LOGE(TAG_RADIO, "Radio startRx failed! Radio task halting.");
        if (wdtSubscribed) esp_task_wdt_delete(NULL);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG_RADIO, "Radio receiving...");

    for (;;) {
        esp_task_wdt_reset();

        int avail = sxradio.available();
        if (avail > 0) {
            int addr = 0;
            int len  = sxradio.readMessage((uint8_t *)message, sizeof(message) - 1, &addr);
            if (len > 0) {
                message[len] = 0;
                processIncomingMessage(addr, sxradio.getRSSI(), message);
            }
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

// 512 bytes is enough for one RIC_SET command (~75 bytes) or CONFIG_BEGIN.
// Large configs are sent RIC-by-RIC to stay within this limit.
#define SERIAL_CMD_MAX 512
static char cmdBuf[SERIAL_CMD_MAX];

// Static buffer for message file read/write operations.
// NOT on stack — 64*256 = 16KB would overflow task stacks (which are
// heap-allocated on ESP32-S3, causing heap corruption when overflowed).
// These operations are non-reentrant; messageStoreMutex serializes UI, serial,
// radio, DAPNET, and bridge HTTP access to the shared buffers.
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

static void saveConfig() {
    ESP_LOGI(TAG_SPIFFS, "saveConfig: start");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);
    cJSON_AddNumberToObject(root, "TIMEZONE_OFFSET_H", TIMEZONE_OFFSET_H);
    cJSON_AddBoolToObject(root, "MSG_NEWEST_FIRST", MSG_NEWEST_FIRST);
    cJSON_AddNumberToObject(root, "DEBUG_VERBOSE", DEBUG_VERBOSE);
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
        cJSON_AddStringToObject(entry, "c", rics[i].comment);
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

    // WiFi / DAPNET settings
    cJSON_AddBoolToObject(root, "WIFI_ENABLED", WIFI_ENABLED);
    cJSON_AddNumberToObject(root, "WIFI_CHECK_INTERVAL_MIN", WIFI_CHECK_INTERVAL_MIN);
    cJSON_AddStringToObject(root, "DAPNET_USER", DAPNET_USER);
    cJSON_AddStringToObject(root, "DAPNET_PASS", DAPNET_PASS);
    cJSON_AddBoolToObject(root, "PUSH_ENABLED", PUSH_ENABLED);
    cJSON_AddStringToObject(root, "PUSH_TOKEN", PUSH_TOKEN);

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
    if (jsonStr != NULL) {
        ESP_LOGI(TAG_SPIFFS, "saveConfig: JSON printed (%d bytes), writing...", (int)strlen(jsonStr));
        FILE *f = fopen("/spiffs/config.json", "w");
        if (f != NULL) {
            fputs(jsonStr, f);
            fclose(f);
            ESP_LOGI(TAG_SPIFFS, "Config saved");
        }
        free(jsonStr);
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG_SPIFFS, "saveConfig: done");
}

static void serialSendConfig() {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);
    cJSON_AddNumberToObject(root, "TIMEZONE_OFFSET_H", TIMEZONE_OFFSET_H);
    cJSON_AddBoolToObject(root, "MSG_NEWEST_FIRST", MSG_NEWEST_FIRST);
    cJSON_AddNumberToObject(root, "DEBUG_VERBOSE", DEBUG_VERBOSE);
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
        cJSON_AddStringToObject(entry, "c", rics[i].comment);
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

    // WiFi / DAPNET settings
    cJSON_AddBoolToObject(root, "WIFI_ENABLED", WIFI_ENABLED);
    cJSON_AddNumberToObject(root, "WIFI_CHECK_INTERVAL_MIN", WIFI_CHECK_INTERVAL_MIN);
    cJSON_AddStringToObject(root, "DAPNET_USER", DAPNET_USER);
    cJSON_AddStringToObject(root, "DAPNET_PASS", DAPNET_PASS);
    cJSON_AddBoolToObject(root, "PUSH_ENABLED", PUSH_ENABLED);
    cJSON_AddStringToObject(root, "PUSH_TOKEN", PUSH_TOKEN);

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
        serialWrite("CONFIG:", 7);
        serialWrite(jsonStr, strlen(jsonStr));
        serialWrite("\n", 1);
        free(jsonStr);
    }
    cJSON_Delete(root);
}

static void serialHandleCommand(const char *cmd) {
    if (strncmp(cmd, "PING", 4) == 0) {
        serialWrite("PONG\n", 5);
    } else if (strncmp(cmd, "CONFIG_GET", 10) == 0) {
        serialSendConfig();
    } else if (strncmp(cmd, "CONFIG_BEGIN ", 13) == 0) {
        // Start RIC-by-RIC config upload: parse header, clear all RICs
        const char *json = cmd + 13;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", 16);
            return;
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
        cJSON *timezone = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valueint);
            applyTimezone();
        }
        parseRadioConfig(root);
        parseMessageConfig(root);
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
            rics[i].comment[0] = 0;
        }
        serialWrite("OK:BEGIN\n", 10);
    } else if (strncmp(cmd, "RIC_SET ", 8) == 0) {
        // Set a single RIC: RIC_SET <index> <json>
        const char *p = cmd + 8;
        int index = atoi(p);
        const char *space = strchr(p, ' ');
        if (space == NULL || index < 0 || index >= MAX_RICS) {
            serialWrite("ERR:Bad RIC_SET\n", 15);
            return;
        }
        const char *json = space + 1;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", 16);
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
        saveConfig();
        uiHandler.setMsgNewestFirst(MSG_NEWEST_FIRST);
        uiHandler.setDebugVerbose(DEBUG_VERBOSE);
        loadMessageSummaries();
        loadRicSummaries();
        serialWrite("OK:Config saved\n", 16);
    } else if (strncmp(cmd, "WIFI_BEGIN ", 11) == 0) {
        // Start WiFi config upload: WIFI_BEGIN {enabled,interval,user,pass,timezone}
        const char *json = cmd + 11;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", 16);
            return;
        }
        cJSON *en = cJSON_GetObjectItem(root, "enabled");
        if (en != NULL) WIFI_ENABLED = cJSON_IsTrue(en);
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
        cJSON *pushEnabled = cJSON_GetObjectItem(root, "pushEnabled");
        if (pushEnabled != NULL && cJSON_IsBool(pushEnabled)) {
            PUSH_ENABLED = cJSON_IsTrue(pushEnabled);
        }
        cJSON *pushToken = cJSON_GetObjectItem(root, "pushToken");
        if (pushToken != NULL && cJSON_IsString(pushToken)) {
            strncpy(PUSH_TOKEN, pushToken->valuestring, PUSH_TOKEN_MAX - 1);
            PUSH_TOKEN[PUSH_TOKEN_MAX - 1] = 0;
        }
        cJSON *timezone = cJSON_GetObjectItem(root, "timezone");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valueint);
            applyTimezone();
        }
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
            serialWrite("ERR:Bad WIFI_SET\n", 16);
            return;
        }
        const char *json = space + 1;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", 16);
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
        // Finalize WiFi config upload
        saveConfig();
        if (wifiEventGroup != NULL) {
            xEventGroupSetBits(wifiEventGroup, WIFI_CONFIG_BIT);
        }
        serialWrite("OK:WiFi saved\n", 14);
    } else if (strncmp(cmd, "WIFI_STATUS", 11) == 0) {
        // Report current WiFi state
        char statusBuf[128];
        const char *stateStr = "OFF";
        switch (wifiState) {
            case WIFI_STATE_SCANNING:   stateStr = "SCANNING"; break;
            case WIFI_STATE_CONNECTING: stateStr = "CONNECTING"; break;
            case WIFI_STATE_FETCHING:   stateStr = "FETCHING"; break;
            case WIFI_STATE_ERROR:      stateStr = "ERROR"; break;
            case WIFI_STATE_LISTENING:  stateStr = "LISTENING"; break;
            default:                    stateStr = "OFF"; break;
        }
        int len = snprintf(statusBuf, sizeof(statusBuf),
            "WIFI_STATUS:enabled=%d state=%s last_fetch=%ld\n",
            WIFI_ENABLED, stateStr, (long)lastDapnetFetch);
        serialWrite(statusBuf, len);
    } else if (strncmp(cmd, "PUSH_STATUS", 11) == 0) {
        char ip[16] = "unknown";
        getWifiIpAddress(ip, sizeof(ip));
        char statusBuf[192];
        int len = snprintf(statusBuf, sizeof(statusBuf),
            "PUSH_STATUS:enabled=%d listening=%d ip=%s path=%s\n",
            PUSH_ENABLED, pushServer != NULL ? 1 : 0, ip, PUSH_HTTP_PATH);
        serialWrite(statusBuf, len);
    } else if (strncmp(cmd, "CONFIG_SET ", 11) == 0) {
        const char *json = cmd + 11;
        cJSON *root = cJSON_Parse(json);
        if (root == NULL) {
            serialWrite("ERR:Invalid JSON\n", 16);
            return;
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
        cJSON *timezone = cJSON_GetObjectItem(root, "TIMEZONE_OFFSET_H");
        if (timezone != NULL && cJSON_IsNumber(timezone)) {
            TIMEZONE_OFFSET_H = sanitizeTimezoneOffset(timezone->valueint);
            applyTimezone();
        }
        parseRadioConfig(root);
        parseMessageConfig(root);
        parseLoggerConfig(root);

        cJSON *addrs = cJSON_GetObjectItem(root, "ADDRESSES");
        if (addrs != NULL && cJSON_IsArray(addrs)) {
            cJSON *addr = NULL;
            int i = 0;
            cJSON_ArrayForEach(addr, addrs) {
                if (i >= MAX_RICS) break;
                if (cJSON_IsObject(addr)) {
                    // New object format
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
                        if (c != NULL && cJSON_IsString(c)) {
                            strncpy(rics[i].comment, c->valuestring, RIC_COMMENT_MAX - 1);
                            rics[i].comment[RIC_COMMENT_MAX - 1] = 0;
                        } else {
                            rics[i].comment[0] = 0;
                        }
                        i++;
                    }
                } else if (cJSON_IsArray(addr)) {
                    // Legacy array format: [address, priority, "comment"]
                    cJSON *a0 = cJSON_GetArrayItem(addr, 0);
                    cJSON *a1 = cJSON_GetArrayItem(addr, 1);
                    cJSON *a2 = cJSON_GetArrayItem(addr, 2);
                    if (a0 != NULL && a1 != NULL) {
                        rics[i].address = a0->valueint;
                        rics[i].enabled = (a0->valueint != -1);
                        rics[i].notify = (a1->valueint == 1);
                        rics[i].notifyVibrate = false;
                        rics[i].notifyBuzzer = (a1->valueint == 1);
                        rics[i].notifyFlash = (a1->valueint == 1);
                        if (a2 != NULL && cJSON_IsString(a2)) {
                            strncpy(rics[i].comment, a2->valuestring, RIC_COMMENT_MAX - 1);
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
                rics[i].comment[0] = 0;
            }
        }

        cJSON_Delete(root);
        saveConfig();
        uiHandler.setMsgNewestFirst(MSG_NEWEST_FIRST);
        uiHandler.setDebugVerbose(DEBUG_VERBOSE);
        loadMessageSummaries();
        serialWrite("OK:Config saved\n", 16);
    } else if (strncmp(cmd, "MSG_GET", 7) == 0) {
        MessageStoreLock lock;
        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f != NULL) {
            char line[MSG_LINE_LEN];
            serialWrite("MSGS_BEGIN\n", 11);
            while (fgets(line, sizeof(line), f)) {
                serialWrite(line, strlen(line));
            }
            serialWrite("MSGS_END\n", 9);
            fclose(f);
        } else {
            serialWrite("MSGS_BEGIN\nMSGS_END\n", 20);
        }
    } else if (strncmp(cmd, "MSG_CLEAR", 9) == 0) {
        MessageStoreLock lock;
        FILE *f = fopen("/spiffs/messages.csv", "w");
        if (f != NULL) fclose(f);
        serialWrite("OK:Messages cleared\n", 20);
    } else if (strncmp(cmd, "MSG_DELETE ", 11) == 0) {
        MessageStoreLock lock;
        // Delete message at index: MSG_DELETE <index>
        int targetIdx = atoi(cmd + 11);
        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f == NULL) {
            serialWrite("ERR:No messages\n", 16);
            return;
        }
        // Read all lines, write back except target
        int count = 0;
        while (count < MSG_LINES_MAX && fgets(msgLines[count], sizeof(msgLines[count]), f)) {
            count++;
        }
        fclose(f);

        FILE *out = fopen("/spiffs/messages.csv", "w");
        if (out != NULL) {
            for (int i = 0; i < count; i++) {
                if (i != targetIdx) {
                    fputs(msgLines[i], out);
                }
            }
            fclose(out);
            serialWrite("OK:Message deleted\n", 19);
        } else {
            serialWrite("ERR:Write failed\n", 16);
        }
    } else if (strncmp(cmd, "MSG_READ ", 9) == 0) {
        MessageStoreLock lock;
        // Mark message as read: MSG_READ <index> <0|1>
        int targetIdx = atoi(cmd + 9);
        const char *sp = strchr(cmd + 9, ' ');
        int readState = (sp != NULL) ? atoi(sp + 1) : 1;

        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f == NULL) {
            serialWrite("ERR:No messages\n", 16);
            return;
        }
        int count = 0;
        while (count < MSG_LINES_MAX && fgets(msgLines[count], sizeof(msgLines[count]), f)) {
            count++;
        }
        fclose(f);

        if (targetIdx >= 0 && targetIdx < count) {
            StoredMessage parsed;
            if (parseStoredMessage(msgLines[targetIdx], &parsed)) {
                parsed.readFlag = readState;
                formatStoredMessage(msgLines[targetIdx], MSG_LINE_LEN, &parsed);
            }

            FILE *out = fopen("/spiffs/messages.csv", "w");
            if (out != NULL) {
                for (int i = 0; i < count; i++) {
                    fputs(msgLines[i], out);
                }
                fclose(out);
                serialWrite("OK:Message updated\n", 19);
            } else {
                serialWrite("ERR:Write failed\n", 16);
            }
        } else {
            serialWrite("ERR:Invalid index\n", 18);
        }
    } else if (strncmp(cmd, "FACTORY_RESET", 13) == 0) {
        MessageStoreLock lock;
        // Erase config and messages, reboot
        remove("/spiffs/config.json");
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
            serialWrite("ERR:Cannot open /spiffs\n", 23);
        }
    } else if (strncmp(cmd, "SPLASH", 6) == 0) {
        // Redisplay splash screen on demand (no reset needed)
        if (displayReady) {
            uiHandler.splashScreen();
            serialWrite("OK:Splash shown\n", 15);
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
            serialWrite("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n", 36);
            return;
        }
        int simRssi = atoi(sp1 + 1);
        const char *sp2 = strchr(sp1 + 1, ' ');
        if (sp2 == NULL) {
            serialWrite("ERR:Usage: SIM_MSG <ric> <rssi> <text>\n", 36);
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
    uint8_t rxBuf[64];

    for (;;) {
        int len = read(STDIN_FILENO, rxBuf, sizeof(rxBuf));
        if (len > 0) {
            for (int i = 0; i < len; i++) {
                char c = (char)rxBuf[i];
                if (c == '\n' || c == '\r') {
                    if (cmdLen > 0) {
                        cmdBuf[cmdLen] = 0;
                        ESP_LOGI(TAG_MAIN, "Serial cmd (%d bytes): %.40s", cmdLen, cmdBuf);
                        serialHandleCommand(cmdBuf);
                        cmdLen = 0;
                    }
                } else if (cmdLen < SERIAL_CMD_MAX - 1) {
                    cmdBuf[cmdLen++] = c;
                } else {
                    // Buffer full — command will be truncated
                    static bool overflowWarned = false;
                    if (!overflowWarned) {
                        ESP_LOGW(TAG_MAIN, "Serial cmd buffer overflow! Command truncated.");
                        overflowWarned = true;
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void app_main() {
    // Create serial mutex before any task can write to stdout
    serialMutex = xSemaphoreCreateMutex();
    messageStoreMutex = xSemaphoreCreateRecursiveMutex();
    if (messageStoreMutex == NULL) {
        ESP_LOGE(TAG_MAIN, "Failed to create incoming message mutex");
    }
    messageNotificationQueue = xQueueCreate(MESSAGE_NOTIFICATION_QUEUE_LENGTH, sizeof(MessageNotification));
    if (messageNotificationQueue == NULL) {
        ESP_LOGE(TAG_MAIN, "Failed to create message notification queue");
    }

    // --- Start serial task FIRST so we always have debug connectivity,
    // even if display/radio/SPIFFS init blocks or fails ---
    xTaskCreate(vSerialTask, "SerialTask", 4096, NULL, SerialTaskPriority, NULL);
    ESP_LOGI(TAG_MAIN, "Serial task started early");

    esp_vfs_spiffs_register(&spiffsConfig);
    readConfig();
    applyTimezone();
    dumpMessages();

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
    xTaskCreate(vWifiTask, "WifiTask", 6144, NULL, WifiTaskPriority, NULL);

    ESP_LOGI(TAG_MAIN, "All tasks started. app_main returning.");
    // app_main can return: FreeRTOS scheduler keeps running the tasks.
}
