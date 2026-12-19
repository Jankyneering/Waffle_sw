/*
 * UIHandler.cpp
 */

#include "u8g2_esp32_hal.h"
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "UIHandler.h"
#include "graphics.h"

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64

UIHandler::UIHandler(int pin_sda, int pin_scl) {
    _PIN_SDA = pin_sda;
    _PIN_SCL = pin_scl;
}

UIHandler::UIHandler(int pin_mosi, int pin_sck, int pin_cs, int pin_dc, int pin_reset, int pin_backlight) {
    _PIN_MOSI      = pin_mosi;
    _PIN_SCK       = pin_sck;
    _PIN_CS        = pin_cs;
    _PIN_DC        = pin_dc;
    _PIN_RESET     = pin_reset;
    _PIN_BACKLIGHT = pin_backlight;
}

UIHandler::~UIHandler() {
    ESP_LOGI(TAG_UI, "Destroying UIHandler");
}

int UIHandler::init(char *callsign, const char *tag, const char *code_rev, esp_log_level_t log_level) {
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

    UIHandler::wake();
    return 0;
}

int UIHandler::sleep() {
    ESP_LOGI(TAG_UI, "Putting display to sleep");
    sleepFlag = true;
    u8g2_SetPowerSave(&u8g2, 1);
#ifdef ST7567
    backlight(0);
#endif
    return 0;
}

int UIHandler::wake() {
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

int UIHandler::redraw() {
    showMenu(_menu);
    return 0;
}

int UIHandler::blankScreen() {
    u8g2_ClearBuffer(&u8g2);
    u8g2_SendBuffer(&u8g2);
    return 0;
}

int UIHandler::splashScreen() {
    ESP_LOGI(TAG_UI, "Displaying splash screen");
    u8g2_ClearBuffer(&u8g2);

#ifdef RELEASE
    u8g2_DrawBitmap(&u8g2, 0, 0, 8, 54, waffle_logo);
#elif defined(DEBUG)
    u8g2_DrawBitmap(&u8g2, 0, 0, 8, 54, wednesday_logo);
#endif

    u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(&u8g2, 0, 64, _code_rev);
    u8g2_DrawStr(&u8g2, 72, 16, "Waffle");
    u8g2_DrawStr(&u8g2, 72, 28, "POCSAG");
    u8g2_DrawStr(&u8g2, 72, 44, _callsign);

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

    u8g2_DrawStr(&u8g2, 72, 56, resetReason);
    u8g2_SendBuffer(&u8g2);
    return 0;
}

void UIHandler::setRSSI(int rssi) {
    _rssi = rssi;
    _redrawFlag++;
}

void UIHandler::setXTIME(bool xtime) {
    _gotXTIME = xtime;
    _redrawFlag++;
}

int UIHandler::displayMessage(const char *message) {
    strncpy(_message, message, UI_MESSAGE_MAX - 1);
    _message[UI_MESSAGE_MAX - 1] = '\0';
    _redrawFlag++;
    return 0;
}

void UIHandler::setNewMessage(bool newMessage) {
    _newMessage = newMessage;
    _redrawFlag++;
}

void UIHandler::drawRSSIbars(u8g2_t *u8g2, u8g2_uint_t x, u8g2_uint_t y, int rssi) {
    int bars = 0;
    if (rssi > -102) bars = 4;
    else if (rssi > -126) bars = 3;
    else if (rssi > -150) bars = 2;
    else if (rssi > -174) bars = 1;

    // Draw 4 bar segments, filled based on signal strength
    for (int i = 0; i < 4; i++) {
        int barHeight = 2 + i * 2;
        int barY      = y + 8 - barHeight;
        if (i < bars) {
            u8g2_DrawBox(u8g2, x + i * 4, barY, 3, barHeight);
        } else {
            u8g2_DrawFrame(u8g2, x + i * 4, barY, 3, barHeight);
        }
    }
}

void UIHandler::createMenuBar(u8g2_t *u8g2, const char *title) {
    u8g2_DrawLine(u8g2, 0, 12, 127, 12);
    if (_newMessage) {
        u8g2_DrawBitmap(u8g2, 94, 2, 2, 7, envelope);
    }
    drawRSSIbars(u8g2, 110, 1, _rssi);

    if (_gotXTIME) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct tm *tm = localtime(&tv.tv_sec);
        char timeString[6];
        snprintf(timeString, sizeof(timeString), "%02d:%02d", tm->tm_hour, tm->tm_min);
        u8g2_SetFont(u8g2, u8g2_font_6x13_mf);
        u8g2_DrawStr(u8g2, 50, 10, timeString);
    }
    u8g2_SetFont(u8g2, u8g2_font_6x13_mf);
    u8g2_DrawStr(u8g2, 0, 10, title);
}

int UIHandler::showMenu(int menu) {
    _menu = menu;
    u8g2_ClearBuffer(&u8g2);

    switch (_menu) {
    case 0:
        createMenuBar(&u8g2, _callsign);
        u8g2_SetFont(&u8g2, u8g2_font_6x13_mf);
        u8g2_DrawStr(&u8g2, 0, 30, _message);
        break;
    case 1:
        createMenuBar(&u8g2, "Menu 1");
        u8g2_SetFont(&u8g2, u8g2_font_inb16_mf);
        u8g2_DrawStr(&u8g2, 0, 40, "Item 1");
        break;
    case 2:
        createMenuBar(&u8g2, "Menu 2");
        u8g2_SetFont(&u8g2, u8g2_font_inb16_mf);
        u8g2_DrawStr(&u8g2, 0, 40, "Item 2");
        break;
    case 3:
        createMenuBar(&u8g2, "Menu 3");
        u8g2_SetFont(&u8g2, u8g2_font_inb16_mf);
        u8g2_DrawStr(&u8g2, 0, 40, "Item 3");
        break;
    default:
        createMenuBar(&u8g2, "?");
        break;
    }

    u8g2_SendBuffer(&u8g2);
    return 0;
}

int UIHandler::getRedrawFlag() {
    int ret = _redrawFlag;
    _redrawFlag = 0;
    return ret;
}

void UIHandler::upButton(void *arg) {
    _menu--;
    if (_menu < 0) {
        _menu = _menuAmount;
    }
    _redrawFlag++;
}

void UIHandler::okButton(void *arg) {
    sleepFlag = !sleepFlag;
    _redrawFlag++;
}

void UIHandler::downButton(void *arg) {
    _menu++;
    if (_menu > _menuAmount) {
        _menu = 0;
    }
    _redrawFlag++;
}

uint8_t *UIHandler::getFramebuffer() {
    return u8g2_GetBufferPtr(&u8g2);
}

size_t UIHandler::getFramebufferSize() {
    return (size_t)u8g2_GetBufferTileHeight(&u8g2) * u8g2_GetBufferTileWidth(&u8g2) * 8;
}
