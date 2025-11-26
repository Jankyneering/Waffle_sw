/*
 * radioHandler.h
 * Takes care of all radiocomm aspects (for now, only via an SX1278 via Radiolib)
 */

#ifndef RADIOHANDLER_H
#define RADIOHANDLER_H

#include <driver/gpio.h>
#include <driver/spi_common.h>
#include <driver/spi_master.h>
#include <esp_err.h>
#include <esp_intr_alloc.h>
#include <esp_log.h>
#include <stdint.h>
#include <sx127x.h>
// #include <esp_utils.h>

// create a new instance of the HAL class
// EspHal *hal = new EspHal(LORA_SCK, LORA_MISO, LORA_MOSI);
// create radio module instance
// SX1278 radio = new Module(hal, LORA_SS, LORA_DIO0, LORA_RST, LORA_DIO1); // Radio module instance
// create Pager client instance using the FSK module
// PagerClient pager(&radio); // Pager client instance

class radioHandler {
public:
    radioHandler(int radio_sck, int radio_miso, int radio_mosi, int radio_ss, int radio_dio0, int radio_dio1, int radio_dio2, int radio_rst);
    void pocsagInit(float frequency, float offset, const char *TAG = "RADIO", esp_log_level_t LOG_LEVEL = ESP_LOG_VERBOSE);
    int pocsagStartRx();
    int pocsagAvailable();
    int pocsagGetMessage(int *address, char *message);
    int getRSSI();
    void pocsagSendText(int txRic, char *txText);
    void pocsagSendNum(int txRic, char *txNum);

private:
    int _radio_sck;
    int _radio_miso;
    int _radio_mosi;
    int _radio_ss;
    int _radio_dio0;
    int _radio_dio1;
    int _radio_dio2;
    int _radio_rst;
    sx127x _sx1278;
    static void rx_callback(void *ctx, uint8_t *data, uint16_t data_length);
    static void setup_gpio_interrupts(gpio_num_t gpio, sx127x *device, gpio_int_type_t type);
    static void IRAM_ATTR handle_interrupt_fromisr(void *arg);
    static esp_err_t setup_task(sx127x *device);
    static void handle_interrupt_task(void *arg);
    const char *TAG_RADIO;
    esp_log_level_t _LOG_LEVEL;
    float _frequency;
    float _offset;
    int _txRic;
    char *_txText;
    char *_txNum;
};

#endif