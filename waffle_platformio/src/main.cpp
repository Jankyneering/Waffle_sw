#include <cJSON.h>
#include <dirent.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "UIHandler.h"
#include "radioHandler.h"

#include "config.h"

extern "C" {
void app_main(void);
}

#define DEBOUNCE_MS 50
#define WDT_TIMEOUT_S 30

static bool ledState = false;

// Inter-task communication flags (volatile: written by radio task, read by UI task)
static volatile bool newRSSI    = false;
static volatile bool newMessage = false;
static volatile bool gotXTIME   = false;
static volatile int RSSI        = -180;

// Static buffers (no heap allocation, no leaks)
static char message[256];
static char fullMessage[512];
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
#define RIC_COMMENT_MAX 32

char CALLSIGN[32] = "N0CALL";
int XTIME_ADDRESS = 208;
int ADDRESSES[MAX_RICS][2];
char ADDRESS_COMMENTS[MAX_RICS][RIC_COMMENT_MAX];

static const UBaseType_t UITaskPriority    = 2;
static const UBaseType_t RadioTaskPriority = 3;
static const UBaseType_t LedTaskPriority   = 1;
static const UBaseType_t SerialTaskPriority = 1;

static const char *TAG_MAIN   = "[MAIN      ]";
static const char *TAG_UI     = "[UI_Handler]";
static const char *TAG_LED    = "[LED       ]";
static const char *TAG_RADIO  = "[RADIO     ]";

// Forward declarations (functions defined later in file)
static void serialWrite(const char *data, size_t len);
static const char *TAG_SPIFFS = "[SPIFFS    ]";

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

void readConfig() {
    // Initialize defaults
    memset(ADDRESS_COMMENTS, 0, sizeof(ADDRESS_COMMENTS));
    for (int i = 0; i < MAX_RICS; i++) {
        ADDRESSES[i][0] = -1;
        ADDRESSES[i][1] = -1;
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

    cJSON *addresses = cJSON_GetObjectItem(root, "ADDRESSES");
    if (addresses != NULL && cJSON_IsArray(addresses)) {
        cJSON *addr = NULL;
        int i       = 0;
        cJSON_ArrayForEach(addr, addresses) {
            if (i >= MAX_RICS) break;
            cJSON *a0 = cJSON_GetArrayItem(addr, 0);
            cJSON *a1 = cJSON_GetArrayItem(addr, 1);
            cJSON *a2 = cJSON_GetArrayItem(addr, 2); // optional comment
            if (a0 != NULL && a1 != NULL) {
                ADDRESSES[i][0] = a0->valueint;
                ADDRESSES[i][1] = a1->valueint;
                if (a2 != NULL && cJSON_IsString(a2)) {
                    strncpy(ADDRESS_COMMENTS[i], a2->valuestring, RIC_COMMENT_MAX - 1);
                    ADDRESS_COMMENTS[i][RIC_COMMENT_MAX - 1] = 0;
                }
                ESP_LOGI(TAG_SPIFFS, "RIC[%d]: %d, prio=%d, '%s'",
                         i, a0->valueint, a1->valueint, ADDRESS_COMMENTS[i]);
                i++;
            }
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
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        ESP_LOGI(TAG_SPIFFS, "%s", line);
    }
    fclose(f);
}

void setTime(const char *msg) {
    ESP_LOGI(TAG_MAIN, "Address is XTIME");
    if (strncmp(msg, "XTIME=", 6) != 0) {
        ESP_LOGE(TAG_MAIN, "Invalid XTIME message");
        return;
    }

    // Format: "XTIME=HHMM DDMM YY" -> "XTIME=HHMMDDMMYY"
    struct tm tm = {};
    tm.tm_year   = 2000 + (msg[14] - '0') * 10 + (msg[15] - '0') - 1900;
    tm.tm_mon    = (msg[12] - '0') * 10 + (msg[13] - '0') - 1;
    tm.tm_mday   = (msg[10] - '0') * 10 + (msg[11] - '0');
    tm.tm_hour   = (msg[6] - '0') * 10 + (msg[7] - '0');
    tm.tm_min    = (msg[8] - '0') * 10 + (msg[9] - '0');
    tm.tm_sec    = 0;
    time_t t     = mktime(&tm);
    ESP_LOGI(TAG_RADIO, "Setting time: %s", asctime(&tm));
    struct timeval now = {.tv_sec = t, .tv_usec = 0};
    settimeofday(&now, NULL);
    gotXTIME = true;
}

void vUITask(void *pvParameters) {
    if (esp_task_wdt_add(NULL) != ESP_OK) {
        ESP_LOGW(TAG_MAIN, "UITask: WDT add failed, running without watchdog");
    }

    uiHandler.splashScreen();
    vTaskDelay(pdMS_TO_TICKS(3000));
    uiHandler.showMenu(0);

    uint32_t currentTimeS  = 0;
    uint32_t RSSIlastTimeS = 0;
    uint32_t UILastAction  = 0;
    uint32_t lastBtnTimeMs = 0;
    bool RSSIdecay         = true;
    struct timeval tv;

    for (;;) {
        esp_task_wdt_reset();
        currentTimeS = esp_timer_get_time() / 1000000;

        // --- Button handling with software debounce ---
        // ISR only sets volatile flags; we process them here in task context.
        if (btnUpPending || btnOkPending || btnDownPending) {
            uint32_t nowMs = esp_timer_get_time() / 1000;
            if (nowMs - lastBtnTimeMs > DEBOUNCE_MS) {
                lastBtnTimeMs = nowMs;
                if (btnUpPending) {
                    btnUpPending = false;
                    uiHandler.upButton(NULL);
                }
                if (btnOkPending) {
                    btnOkPending = false;
                    uiHandler.okButton(NULL);
                }
                if (btnDownPending) {
                    btnDownPending = false;
                    uiHandler.downButton(NULL);
                }
                UILastAction = currentTimeS;
            } else {
                // Within debounce window: clear spurious triggers
                btnUpPending   = false;
                btnOkPending   = false;
                btnDownPending = false;
            }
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

        // --- New message ---
        if (newMessage) {
            uiHandler.displayMessage(fullMessage);
            uiHandler.setNewMessage(true);
            newMessage = false;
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

void vRadioTask(void *pvParameters) {
    bool wdtSubscribed = (esp_task_wdt_add(NULL) == ESP_OK);
    if (!wdtSubscribed) {
        ESP_LOGW(TAG_RADIO, "RadioTask: WDT add failed, running without watchdog");
    }

    ESP_LOGI(TAG_RADIO, "Radio task starting on core %d", xPortGetCoreID());

    if (sxradio.begin(FREQUENCY + OFFSET, TAG_RADIO, ESP_LOG_INFO) != 0) {
        ESP_LOGE(TAG_RADIO, "Radio init failed! Radio task halting.");
        // MUST unregister from watchdog before deleting task,
        // otherwise TWDT waits forever for a dead task and triggers.
        if (wdtSubscribed) esp_task_wdt_delete(NULL);
        vTaskDelete(NULL);
        return;
    }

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
                address      = addr;
                RSSI         = sxradio.getRSSI();
                newRSSI      = true;

                ESP_LOGI(TAG_RADIO, "Msg from %d (RSSI %d): %s", address, RSSI, message);

                if (address == XTIME_ADDRESS) {
                    setTime(message);
                }

                for (int i = 0; i < MAX_RICS; i++) {
                    if (ADDRESSES[i][0] == address && ADDRESSES[i][0] != -1) {
                        ESP_LOGI(TAG_RADIO, "Address matched slot %d (priority %d, '%s')",
                                 i, ADDRESSES[i][1], ADDRESS_COMMENTS[i]);
                        snprintf(fullMessage, sizeof(fullMessage), "%d: %.500s", address, message);
                        newMessage = true;

                        // Push message event to web tool (if connected)
                        // Format: EVT:MSG,<ric>,<rssi>,<comment>,<text>
                        {
                            char evtBuf[384];
                            int evtLen = snprintf(evtBuf, sizeof(evtBuf),
                                "EVT:MSG,%d,%d,%.31s,%.300s\n",
                                address, RSSI, ADDRESS_COMMENTS[i], message);
                            serialWrite(evtBuf, evtLen);
                        }

                        FILE *f = fopen("/spiffs/messages.csv", "a");
                        if (f != NULL) {
                            fprintf(f, "%d,%s,%d\n", address, message, RSSI);
                            fclose(f);
                        }
                        break;
                    }
                }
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

#define SERIAL_CMD_MAX 512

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
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);

    cJSON *addrs = cJSON_CreateArray();
    for (int i = 0; i < MAX_RICS; i++) {
        cJSON *entry = cJSON_CreateArray();
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(ADDRESSES[i][0]));
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(ADDRESSES[i][1]));
        cJSON_AddItemToArray(entry, cJSON_CreateString(ADDRESS_COMMENTS[i]));
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

    char *jsonStr = cJSON_PrintUnformatted(root);
    if (jsonStr != NULL) {
        FILE *f = fopen("/spiffs/config.json", "w");
        if (f != NULL) {
            fputs(jsonStr, f);
            fclose(f);
            ESP_LOGI(TAG_SPIFFS, "Config saved");
        }
        free(jsonStr);
    }
    cJSON_Delete(root);
}

static void serialSendConfig() {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "CALLSIGN", CALLSIGN);
    cJSON_AddNumberToObject(root, "XTIME_ADDRESS", XTIME_ADDRESS);
    cJSON_AddNumberToObject(root, "FREQUENCY", FREQUENCY);
    cJSON_AddNumberToObject(root, "OFFSET", OFFSET);

    cJSON *addrs = cJSON_CreateArray();
    for (int i = 0; i < MAX_RICS; i++) {
        cJSON *entry = cJSON_CreateArray();
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(ADDRESSES[i][0]));
        cJSON_AddItemToArray(entry, cJSON_CreateNumber(ADDRESSES[i][1]));
        cJSON_AddItemToArray(entry, cJSON_CreateString(ADDRESS_COMMENTS[i]));
        cJSON_AddItemToArray(addrs, entry);
    }
    cJSON_AddItemToObject(root, "ADDRESSES", addrs);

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

        cJSON *addrs = cJSON_GetObjectItem(root, "ADDRESSES");
        if (addrs != NULL && cJSON_IsArray(addrs)) {
            cJSON *addr = NULL;
            int i = 0;
            cJSON_ArrayForEach(addr, addrs) {
                if (i >= MAX_RICS) break;
                cJSON *a0 = cJSON_GetArrayItem(addr, 0);
                cJSON *a1 = cJSON_GetArrayItem(addr, 1);
                cJSON *a2 = cJSON_GetArrayItem(addr, 2); // optional comment
                if (a0 != NULL && a1 != NULL) {
                    ADDRESSES[i][0] = a0->valueint;
                    ADDRESSES[i][1] = a1->valueint;
                    if (a2 != NULL && cJSON_IsString(a2)) {
                        strncpy(ADDRESS_COMMENTS[i], a2->valuestring, RIC_COMMENT_MAX - 1);
                        ADDRESS_COMMENTS[i][RIC_COMMENT_MAX - 1] = 0;
                    } else {
                        ADDRESS_COMMENTS[i][0] = 0;
                    }
                    i++;
                }
            }
            for (; i < MAX_RICS; i++) {
                ADDRESSES[i][0] = -1;
                ADDRESSES[i][1] = -1;
                ADDRESS_COMMENTS[i][0] = 0;
            }
        }

        cJSON_Delete(root);
        saveConfig();
        serialWrite("OK:Config saved\n", 16);
    } else if (strncmp(cmd, "MSG_GET", 7) == 0) {
        FILE *f = fopen("/spiffs/messages.csv", "r");
        if (f != NULL) {
            char line[256];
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
        FILE *f = fopen("/spiffs/messages.csv", "w");
        if (f != NULL) fclose(f);
        serialWrite("OK:Messages cleared\n", 20);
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

    char cmdBuf[SERIAL_CMD_MAX];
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
                        serialHandleCommand(cmdBuf);
                        cmdLen = 0;
                    }
                } else if (cmdLen < SERIAL_CMD_MAX - 1) {
                    cmdBuf[cmdLen++] = c;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void app_main() {
    // Create serial mutex before any task can write to stdout
    serialMutex = xSemaphoreCreateMutex();

    // --- Start serial task FIRST so we always have debug connectivity,
    // even if display/radio/SPIFFS init blocks or fails ---
    xTaskCreate(vSerialTask, "SerialTask", 4096, NULL, SerialTaskPriority, NULL);
    ESP_LOGI(TAG_MAIN, "Serial task started early");

    esp_vfs_spiffs_register(&spiffsConfig);
    readConfig();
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

    // --- Log levels (per-tag, NOT global verbose) ---
    esp_log_level_set(TAG_MAIN, ESP_LOG_INFO);
    esp_log_level_set(TAG_LED, ESP_LOG_WARN);
    esp_log_level_set(TAG_SPIFFS, ESP_LOG_INFO);
    esp_log_level_set(TAG_RADIO, ESP_LOG_INFO);
    esp_log_level_set(TAG_UI, ESP_LOG_WARN);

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
    xTaskCreate(vUITask, "UITask", 8192, NULL, UITaskPriority, NULL);
    xTaskCreate(vRadioTask, "RadioTask", 8192, NULL, RadioTaskPriority, NULL);

    ESP_LOGI(TAG_MAIN, "All tasks started. app_main returning.");
    // app_main can return: FreeRTOS scheduler keeps running the tasks.
}
