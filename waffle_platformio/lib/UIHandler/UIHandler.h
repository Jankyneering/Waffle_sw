/*
 * UIHandler.h
 */

#ifndef UIHANDLER_H
#define UIHANDLER_H

#include "esp_log.h"
#include "u8g2.h"
#include <stdio.h>
#include <string.h>

#include "config.h"

#define UI_MESSAGE_MAX 128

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
    int blankScreen();
    int splashScreen();
    int showMenu(int menu);
    int getRedrawFlag();
    void setRSSI(int rssi);
    void setXTIME(bool xtime);
    int displayMessage(const char *message);
    void setNewMessage(bool newMessage);
    void upButton(void *arg);
    void okButton(void *arg);
    void downButton(void *arg);

    // Framebuffer access for screen mirroring (WebSerial)
    uint8_t *getFramebuffer();
    size_t getFramebufferSize();

    bool sleepFlag = false;

private:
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
    int _menu                = 0;
    int _menuAmount          = 3;
    int _redrawFlag = 0;
    bool _gotXTIME           = false;
    bool _BACKLIGHT_STATE    = true;
    void drawRSSIbars(u8g2_t *_u8g2, u8g2_uint_t x, u8g2_uint_t y, int rssi);
    void createMenuBar(u8g2_t *_u8g2, const char *title);
    int _rssi                              = -180;
    char _message[UI_MESSAGE_MAX]          = "No message";
    bool _newMessage                       = false;
};

#endif
