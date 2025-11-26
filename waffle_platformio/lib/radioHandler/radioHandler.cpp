// #include "RadioLib.h"
#include "radioHandler.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include <esp_log.h>

radioHandler::radioHandler(int radio_sck, int radio_miso, int radio_mosi, int radio_ss, int radio_dio0, int radio_dio1, int radio_dio2, int radio_rst) {

}

void radioHandler::pocsagInit(float frequency, float offset, const char *TAG, esp_log_level_t LOG_LEVEL) {
    TAG_RADIO  = TAG;
    _frequency = frequency;
    _offset    = offset;
    _LOG_LEVEL = LOG_LEVEL;
    esp_log_level_set(TAG_RADIO, LOG_LEVEL);

#ifdef SX127X
    // initialize SX1278 with default settings
    ESP_LOGI(TAG_RADIO, "[SX1278] Initializing ... "); // Print a message to the console
    ESP_ERROR_CHECK(gpio_set_direction((gpio_num_t)_radio_rst, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_level((gpio_num_t)_radio_rst, 0));
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_ERROR_CHECK(gpio_set_level((gpio_num_t)_radio_rst, 1));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG_RADIO, "sx127x was reset");

    spi_device_handle_t spi_device;
    spi_bus_config_t config = {
        .mosi_io_num     = _radio_mosi,
        .miso_io_num     = _radio_miso,
        .sclk_io_num     = _radio_sck,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 0,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &config, 1));
    spi_device_interface_config_t dev_cfg = {};
    dev_cfg.clock_speed_hz = 4000000;   // Clock out at 4 MHz
    dev_cfg.spics_io_num   = _radio_ss;
    dev_cfg.queue_size     = 16;
    dev_cfg.command_bits   = 0;
    dev_cfg.address_bits   = 8;
    dev_cfg.dummy_bits     = 0;
    dev_cfg.mode           = 0;

    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev_cfg, &spi_device));

    ESP_ERROR_CHECK(sx127x_create(spi_device, &_sx1278));
    ESP_ERROR_CHECK(sx127x_set_opmod(SX127X_MODE_STANDBY, SX127X_MODULATION_FSK, &_sx1278));
    ESP_ERROR_CHECK(sx127x_set_frequency(_frequency, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_bitrate(1200.0, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_set_fdev(4500.0, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_afc_auto(true, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_afc_bandwidth(20000.0, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_bandwidth(5000.0, &_sx1278));
    uint8_t syncWord[] = {0x12, 0xAD};
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_syncword(syncWord, 2, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_address_filtering(SX127X_FILTER_NONE, 0, 0, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_packet_encoding(SX127X_SCRAMBLED, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_packet_format(SX127X_FIXED, 2047, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_set_data_shaping(SX127X_BT_0_5, SX127X_PA_RAMP_10, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_set_crc(SX127X_CRC_CCITT, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_trigger(SX127X_RX_TRIGGER_RSSI_PREAMBLE, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_rssi_config(SX127X_8, 0, &_sx1278));
    ESP_ERROR_CHECK(sx127x_fsk_ook_rx_set_preamble_detector(true, 2, 0x0A, &_sx1278));

    sx127x_rx_set_callback(rx_callback, &_sx1278, &_sx1278);

    ESP_ERROR_CHECK(setup_task(&_sx1278));

    gpio_install_isr_service(0);
    setup_gpio_interrupts((gpio_num_t)_radio_dio0, &_sx1278, GPIO_INTR_POSEDGE);
    setup_gpio_interrupts((gpio_num_t)_radio_dio1, &_sx1278, GPIO_INTR_POSEDGE);
    setup_gpio_interrupts((gpio_num_t)_radio_dio2, &_sx1278, GPIO_INTR_POSEDGE);

    ESP_ERROR_CHECK(sx127x_set_opmod(SX127X_MODE_RX_CONT, SX127X_MODULATION_FSK, &_sx1278));
#endif
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "SX1278 initsuccess!"); // Report success
    // } else {
    //     ESP_LOGE(TAG_RADIO, "SX1278 init failed");
    //     while (true)
    //         ; // Halt
    // }

    // // initialize Pager client
    // ESP_LOGI(TAG_RADIO, "[Pager] Initializing ... ");  // Print a message to the console
    // state = _pager->begin(_frequency + _offset, 1200); // Initialize the pager client
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "Pager init success!"); // Report success
    // } else {
    //     ESP_LOGE(TAG_RADIO, "Pager init failed"); // Report error
    //     while (true)
    //         ; // Halt
    // }
}

int total_packets_received = 0;

void radioHandler::rx_callback(void *ctx, uint8_t *data, uint16_t data_length) {
    sx127x *device = (sx127x *)ctx;
    uint8_t payload[2090 * 2];
    const char SYMBOLS[] = "0123456789ABCDEF";
    for (size_t i = 0; i < data_length; i++) {
        uint8_t cur        = data[i];
        payload[2 * i]     = SYMBOLS[cur >> 4];
        payload[2 * i + 1] = SYMBOLS[cur & 0x0F];
    }
    payload[data_length * 2] = '\0';

    int32_t frequency_error;
    ESP_ERROR_CHECK(sx127x_rx_get_frequency_error(device, &frequency_error));
    int16_t rssi;
    int code = sx127x_rx_get_packet_rssi(device, &rssi);
    if (code == SX127X_ERR_NOT_FOUND) {
        ESP_LOGI("RX CALLBACK", "received: %d %s freq_error: %" PRId32, data_length, payload, frequency_error);
    } else {
        ESP_LOGI("RX_CALLBACK", "received: %d %s rssi: %d freq_error: %" PRId32, data_length, payload, rssi, frequency_error);
    }
    total_packets_received++;
}

void radioHandler::setup_gpio_interrupts(gpio_num_t gpio, sx127x *device, gpio_int_type_t type) {
    ESP_ERROR_CHECK(gpio_set_direction(gpio, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_pulldown_en(gpio));
    ESP_ERROR_CHECK(gpio_pullup_dis(gpio));
    ESP_ERROR_CHECK(gpio_set_intr_type(gpio, type));
    ESP_ERROR_CHECK(gpio_isr_handler_add(gpio, handle_interrupt_fromisr, (void *)device));
}

TaskHandle_t handle_interrupt;
const UBaseType_t xArrayIndex = 0;

void IRAM_ATTR radioHandler::handle_interrupt_fromisr(void *arg) {
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    vTaskNotifyGiveIndexedFromISR(handle_interrupt, xArrayIndex, &xHigherPriorityTaskWoken);
    portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

esp_err_t radioHandler::setup_task(sx127x *device) {
    BaseType_t task_code = xTaskCreatePinnedToCore(handle_interrupt_task, "handle interrupt", 8196, device, 2, &handle_interrupt, xPortGetCoreID());
    if (task_code != pdPASS) {
        ESP_LOGE("RX_CALLBACK", "can't create task %d", task_code);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void radioHandler::handle_interrupt_task(void *arg) {
    while (1) {
        if (ulTaskNotifyTakeIndexed(xArrayIndex, pdTRUE, portMAX_DELAY) > 0) {
            sx127x_handle_interrupt((sx127x *)arg);
        }
    }
}

int radioHandler::pocsagStartRx() {
    // // start receiving POCSAG messages
    // ESP_LOGI(TAG_RADIO, "[Pager] Starting to listen ... "); // Print a message to the console
    // // address of this "pager":     1234567
    // int state = _pager->startReceive(_LORA_DIO2, 200, 0); // Start receiving messages
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "Pager RX start success!"); // Report success
    //     return 0;
    // } else {
    //     ESP_LOGE(TAG_RADIO, "Pager RX start failed "); // Report error
    //     return -1;
    // }
    return -1;
}

int radioHandler::getRSSI() {
    // int RSSI = _radio.getRSSI();
    // // pocsagStartRx();
    return -180;
}

int radioHandler::pocsagAvailable() {
    // ESP_LOGV(TAG_RADIO, "POCSAG Available: %d", _pager->available());
    // return _pager->available();
    return -1;
}

int radioHandler::pocsagGetMessage(int *address, char *message) {
    // ESP_LOGI(TAG_RADIO, "Reading POCSAG data");
    // size_t len = 256;
    // uint8_t str[len]; // Adjust size as needed
    // uint32_t addr = 0;
    // int state     = _pager->readData(str, &len, &addr);
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "Pocsag RX success!");
    //     ESP_LOGI(TAG_RADIO, "Message: %s", str);
    //     ESP_LOGI(TAG_RADIO, "Address: %d", (int)addr);
    //     *address = (int)addr;
    //     ESP_LOGW(TAG_RADIO, "Strncpy operation");
    //     ESP_LOGI(TAG_RADIO, "Str: %s", str);
    //     strncpy(message, (char *)str, len);
    //     return 0;
    // } else {
    //     ESP_LOGE(TAG_RADIO, "Pocsag RX failed");
    //     return -1;
    // }

    return -1;
}

void radioHandler::pocsagSendText(int txRic, char *txText) {
    // int state = _pager->transmit(txText, txRic, RADIOLIB_PAGER_ASCII);
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "Pocsag TX success!");
    // } else {
    //     ESP_LOGE(TAG_RADIO, "Pocsag TX failed");
    // }
}

void radioHandler::pocsagSendNum(int txRic, char *txNum) {
    // int state = _pager->transmit(txNum, txRic);
    // if (state == RADIOLIB_ERR_NONE) {
    //     ESP_LOGI(TAG_RADIO, "Pocsag TX num success!");
    // } else {
    //     ESP_LOGE(TAG_RADIO, "Pocsag TX num failed");
    // }
}
