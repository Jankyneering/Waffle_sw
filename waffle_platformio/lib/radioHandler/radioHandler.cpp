/*
 * radioHandler.cpp
 *
 * Lightweight SX1262 driver for POCSAG reception.
 * Self-contained: no RadioLib dependency.
 *
 * Architecture:
 *  - SX1262 in GFSK mode, 1200 baud, 4.5 kHz deviation, NRZ
 *  - Hardware sync-word detection on POCSAG batch sync (0x7CD215D8)
 *  - Fixed-length packet = 64 bytes (16 codewords = 1 batch after sync)
 *  - DIO1 interrupt on RxDone -> read FIFO -> decode -> re-enter RX
 *  - BCH(32,21) error detection with 1-bit correction
 *  - 7-bit ASCII message unpacking across codeword boundaries
 *  - Decoded messages pushed to a FreeRTOS queue
 *
 * The 576-bit POCSAG preamble (~480ms at 1200 baud) provides ample
 * time to re-enter RX between batches.
 */

#include "radioHandler.h"
#include <string.h>
#include <stdlib.h>
#include <esp_timer.h>
#include <freertos/task.h>

// === SX1262 Command Opcodes ===
#define SX126X_CMD_SET_SLEEP               0x84
#define SX126X_CMD_SET_STANDBY             0x80
#define SX126X_CMD_SET_FS                  0xC1
#define SX126X_CMD_SET_TX                  0x83
#define SX126X_CMD_SET_RX                  0x82
#define SX126X_CMD_STOP_TIMER_ON_PREAMBLE  0x9F
#define SX126X_CMD_SET_REGULATOR_MODE      0x96
#define SX126X_CMD_CALIBRATE               0x89
#define SX126X_CMD_SET_PA_CONFIG           0x95
#define SX126X_CMD_SET_RX_TX_FALLBACK_MODE 0x93
#define SX126X_CMD_WRITE_REGISTER          0x0D
#define SX126X_CMD_READ_REGISTER           0x1D
#define SX126X_CMD_WRITE_BUFFER            0x0E
#define SX126X_CMD_READ_BUFFER             0x1E
#define SX126X_CMD_SET_DIO_IRQ_PARAMS      0x08
#define SX126X_CMD_GET_IRQ_STATUS          0x12
#define SX126X_CMD_CLR_IRQ_STATUS          0x02
#define SX126X_CMD_SET_RF_FREQUENCY        0x86
#define SX126X_CMD_SET_PACKET_TYPE         0x8A
#define SX126X_CMD_SET_MODULATION_PARAMS   0x8B
#define SX126X_CMD_SET_PACKET_PARAMS       0x8C
#define SX126X_CMD_SET_BUFFER_BASE_ADDRESS 0x8F
#define SX126X_CMD_GET_STATUS              0xC0
#define SX126X_CMD_GET_RX_BUFFER_STATUS    0x13
#define SX126X_CMD_GET_PACKET_STATUS       0x14
#define SX126X_CMD_GET_RSSI_INST           0x15

// === SX1262 Register Addresses ===
#define SX126X_REG_LR_SYNCWORD 0x06C0

// === SX1262 IRQ Flags (16-bit) ===
#define SX126X_IRQ_TX_DONE           0x0001
#define SX126X_IRQ_RX_DONE           0x0002
#define SX126X_IRQ_PREAMBLE_DETECTED 0x0004
#define SX126X_IRQ_SYNCWORD_VALID    0x0008
#define SX126X_IRQ_HEADER_VALID      0x0010
#define SX126X_IRQ_HEADER_ERR        0x0020
#define SX126X_IRQ_CRC_ERR           0x0040
#define SX126X_IRQ_TIMEOUT           0x0200

// === SX1262 Constants ===
#define SX126X_PACKET_TYPE_GFSK 0x00
#define SX126X_STANDBY_RC       0x00
#define SX126X_REGULATOR_DCDC   0x01
#define SX126X_XTAL_FREQ        32000000UL
#define SX126X_FREQ_DIV         33554432.0 // 2^25

// === POCSAG RF Parameters ===
#define POCSAG_BITRATE 1200
#define POCSAG_FDEV    4500  // Hz
#define POCSAG_RX_BW   0x20  // 11.7 kHz SSB receiver bandwidth

// === BCH(32,21) generator polynomial ===
// x^10 + x^9 + x^8 + x^6 + x^5 + x^3 + 1 = binary 11101101001 = 0x769
#define BCH_GENERATOR 0x769

static const char *TAG = "SX1262";

radioHandler::radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                           int pin_dio1, int pin_busy, int pin_rst)
    : _pin_sck(pin_sck), _pin_miso(pin_miso), _pin_mosi(pin_mosi),
      _pin_cs(pin_cs), _pin_dio1(pin_dio1), _pin_busy(pin_busy), _pin_rst(pin_rst),
      _spi(nullptr), _spiMutex(nullptr), _irqSemaphore(nullptr),
      _tag(TAG), _frequency(0), _rxActive(false), _lastRSSI(-180),
      _msgQueue(nullptr), _currentAddress(0), _msgLen(0),
      _msgActive(false), _msgPriority(0), _bitBuffer(0), _bitCount(0) {
    memset(_msgBuffer, 0, sizeof(_msgBuffer));
}

// ============================================================
// Low-level SPI operations
// ============================================================

void radioHandler::waitBusy() {
    if (_pin_busy < 0) return;
    int timeout = 100000;
    while (gpio_get_level((gpio_num_t)_pin_busy) != 0 && timeout-- > 0) {
        ets_delay_us(1);
    }
}

void radioHandler::writeCommand(uint8_t cmd, const uint8_t *data, size_t len) {
    waitBusy();
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 8;
    t.tx_buffer = &cmd;
    spi_device_transmit(_spi, &t);

    if (data != nullptr && len > 0) {
        memset(&t, 0, sizeof(t));
        t.length    = len * 8;
        t.tx_buffer = data;
        spi_device_transmit(_spi, &t);
    }

    xSemaphoreGive(_spiMutex);
}

void radioHandler::readCommand(uint8_t cmd, uint8_t *data, size_t len) {
    waitBusy();
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 8;
    t.tx_buffer = &cmd;
    spi_device_transmit(_spi, &t);

    if (data != nullptr && len > 0) {
        memset(&t, 0, sizeof(t));
        t.length    = len * 8;
        t.rx_buffer = data;
        t.tx_buffer = nullptr;
        spi_device_transmit(_spi, &t);
    }

    xSemaphoreGive(_spiMutex);
}

void radioHandler::writeRegister(uint16_t addr, uint8_t value) {
    uint8_t buf[3] = {(uint8_t)(addr >> 8), (uint8_t)(addr & 0xFF), value};
    writeCommand(SX126X_CMD_WRITE_REGISTER, buf, 3);
}

uint8_t radioHandler::readRegister(uint16_t addr) {
    uint8_t cmdBuf[3] = {(uint8_t)(addr >> 8), (uint8_t)(addr & 0xFF), 0x00};
    uint8_t rxBuf[3]  = {0, 0, 0};

    waitBusy();
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));

    uint8_t cmd = SX126X_CMD_READ_REGISTER;
    t.length    = 8;
    t.tx_buffer = &cmd;
    spi_device_transmit(_spi, &t);

    // Send 2 addr bytes + 1 NOP, read 3 bytes (last byte is the result)
    memset(&t, 0, sizeof(t));
    t.length    = 24;
    t.tx_buffer = cmdBuf;
    t.rx_buffer = rxBuf;
    spi_device_transmit(_spi, &t);

    xSemaphoreGive(_spiMutex);
    return rxBuf[2];
}

void radioHandler::writeRegisters(uint16_t addr, const uint8_t *data, size_t len) {
    uint8_t *buf = (uint8_t *)malloc(len + 2);
    if (buf == nullptr) return;
    buf[0] = (uint8_t)(addr >> 8);
    buf[1] = (uint8_t)(addr & 0xFF);
    memcpy(&buf[2], data, len);
    writeCommand(SX126X_CMD_WRITE_REGISTER, buf, len + 2);
    free(buf);
}

// ============================================================
// SX1262 configuration
// ============================================================

int radioHandler::reset() {
    if (_pin_rst >= 0) {
        gpio_set_direction((gpio_num_t)_pin_rst, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)_pin_rst, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level((gpio_num_t)_pin_rst, 1);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    waitBusy();
    return 0;
}

int radioHandler::setFrequency(float mhz) {
    uint32_t freqReg = (uint32_t)((double)mhz * 1000000.0 * SX126X_FREQ_DIV / (double)SX126X_XTAL_FREQ);
    uint8_t buf[3] = {
        (uint8_t)(freqReg >> 16),
        (uint8_t)(freqReg >> 8),
        (uint8_t)(freqReg)
    };
    writeCommand(SX126X_CMD_SET_RF_FREQUENCY, buf, 3);
    _frequency = mhz;
    ESP_LOGI(_tag, "Freq: %.4f MHz (reg=0x%06X)", mhz, freqReg);
    return 0;
}

int radioHandler::setSyncWord(uint32_t syncWord) {
    // SX1262 sync word register is 8 bytes; we use the first 4
    uint8_t syncBytes[8] = {
        (uint8_t)(syncWord >> 24),
        (uint8_t)(syncWord >> 16),
        (uint8_t)(syncWord >> 8),
        (uint8_t)(syncWord),
        0x00, 0x00, 0x00, 0x00
    };
    writeRegisters(SX126X_REG_LR_SYNCWORD, syncBytes, 8);
    return 0;
}

uint16_t radioHandler::getIrqStatus() {
    uint8_t status[2] = {0, 0};
    readCommand(SX126X_CMD_GET_IRQ_STATUS, status, 2);
    return (uint16_t)((status[0] << 8) | status[1]);
}

void radioHandler::clearIrqStatus() {
    uint8_t clearAll[2] = {0xFF, 0xFF};
    writeCommand(SX126X_CMD_CLR_IRQ_STATUS, clearAll, 2);
}

int radioHandler::configGFSK() {
    ESP_LOGI(_tag, "Configuring GFSK for POCSAG...");

    // Packet type: GFSK
    uint8_t packetType = SX126X_PACKET_TYPE_GFSK;
    writeCommand(SX126X_CMD_SET_PACKET_TYPE, &packetType, 1);

    // Regulator: DC-DC
    uint8_t regMode = SX126X_REGULATOR_DCDC;
    writeCommand(SX126X_CMD_SET_REGULATOR_MODE, &regMode, 1);

    // Standby: RC oscillator
    uint8_t standbyMode = SX126X_STANDBY_RC;
    writeCommand(SX126X_CMD_SET_STANDBY, &standbyMode, 1);

    // Calibrate all blocks
    uint8_t calibParam = 0x7F;
    writeCommand(SX126X_CMD_CALIBRATE, &calibParam, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    // --- Modulation parameters ---
    // bitrate_reg = 32 * f_xtal / bitrate = 32 * 32e6 / 1200 = 853333 = 0x0D0555
    uint32_t bitrateReg = (uint32_t)(32.0 * (double)SX126X_XTAL_FREQ / (double)POCSAG_BITRATE);

    // fdev_reg = fdev * 2^25 / f_xtal = 4500 * 33554432 / 32e6 = 4719 = 0x001267
    uint32_t fdevReg = (uint32_t)((double)POCSAG_FDEV * SX126X_FREQ_DIV / (double)SX126X_XTAL_FREQ);

    uint8_t modParams[8] = {
        (uint8_t)(bitrateReg >> 16),
        (uint8_t)(bitrateReg >> 8),
        (uint8_t)(bitrateReg),
        0x00,          // Pulse shape: none (NRZ)
        POCSAG_RX_BW,  // RX bandwidth: 11.7 kHz
        (uint8_t)(fdevReg >> 16),
        (uint8_t)(fdevReg >> 8),
        (uint8_t)(fdevReg)
    };
    writeCommand(SX126X_CMD_SET_MODULATION_PARAMS, modParams, 8);
    ESP_LOGI(_tag, "Bitrate=0x%06X FDEV=0x%06X", bitrateReg, fdevReg);

    // --- Packet parameters ---
    uint8_t pktParams[9] = {
        0x02, 0x40,          // Preamble length: 576 bits
        0x04,                // Preamble detector: 16 bits
        0x04,                // Sync word length: 4 bytes (32 bits)
        0x00,                // Address comparison: disabled
        0x01,                // Packet type: fixed length
        POCSAG_BATCH_BYTES,  // Payload: 64 bytes (16 codewords = 1 batch)
        0x00,                // CRC: disabled (POCSAG uses BCH)
        0x00                 // Whitening: disabled
    };
    writeCommand(SX126X_CMD_SET_PACKET_PARAMS, pktParams, 9);

    // Sync word = POCSAG batch sync
    setSyncWord(POCSAG_BATCH_SYNC);

    // Buffer base: TX=0x00, RX=0x00
    uint8_t bufBase[2] = {0x00, 0x00};
    writeCommand(SX126X_CMD_SET_BUFFER_BASE_ADDRESS, bufBase, 2);

    // DIO1 IRQ: RX_DONE | SYNCWORD_VALID
    uint16_t irqMask = SX126X_IRQ_RX_DONE | SX126X_IRQ_SYNCWORD_VALID;
    uint8_t irqParams[8] = {
        (uint8_t)(irqMask >> 8), (uint8_t)(irqMask),  // IRQ enable
        (uint8_t)(irqMask >> 8), (uint8_t)(irqMask),  // DIO1 mask
        0x00, 0x00,                                    // DIO2
        0x00, 0x00                                     // DIO3
    };
    writeCommand(SX126X_CMD_SET_DIO_IRQ_PARAMS, irqParams, 8);

    // Don't stop timer on preamble
    uint8_t stopTimer = 0x00;
    writeCommand(SX126X_CMD_STOP_TIMER_ON_PREAMBLE, &stopTimer, 1);

    clearIrqStatus();
    ESP_LOGI(_tag, "GFSK config done");
    return 0;
}

int radioHandler::begin(float frequencyMHz, const char *tag, esp_log_level_t level) {
    _tag = tag;
    esp_log_level_set(_tag, level);

    ESP_LOGI(_tag, "Init lightweight SX1262 driver...");

    _spiMutex = xSemaphoreCreateMutex();
    if (_spiMutex == nullptr) {
        ESP_LOGE(_tag, "SPI mutex creation failed");
        return -1;
    }

    _irqSemaphore = xSemaphoreCreateBinary();
    if (_irqSemaphore == nullptr) {
        ESP_LOGE(_tag, "IRQ semaphore creation failed");
        return -1;
    }

    _msgQueue = xQueueCreate(8, sizeof(pocsagMessage_t));
    if (_msgQueue == nullptr) {
        ESP_LOGE(_tag, "Message queue creation failed");
        return -1;
    }

    // SPI bus
    spi_bus_config_t busConfig = {};
    busConfig.sclk_io_num     = _pin_sck;
    busConfig.mosi_io_num     = _pin_mosi;
    busConfig.miso_io_num     = _pin_miso;
    busConfig.quadwp_io_num   = -1;
    busConfig.quadhd_io_num   = -1;
    busConfig.max_transfer_sz = 512;

    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &busConfig, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(_tag, "SPI bus init failed: %d", ret);
        return -1;
    }

    spi_device_interface_config_t devConfig = {};
    devConfig.clock_speed_hz = 8000000; // 8 MHz
    devConfig.mode           = 0;
    devConfig.spics_io_num   = _pin_cs;
    devConfig.queue_size     = 7;

    ret = spi_bus_add_device(SPI2_HOST, &devConfig, &_spi);
    if (ret != ESP_OK) {
        ESP_LOGE(_tag, "SPI device add failed: %d", ret);
        return -1;
    }

    // BUSY pin
    if (_pin_busy >= 0) {
        gpio_set_direction((gpio_num_t)_pin_busy, GPIO_MODE_INPUT);
    }

    // DIO1: input, rising edge interrupt
    if (_pin_dio1 >= 0) {
        gpio_set_direction((gpio_num_t)_pin_dio1, GPIO_MODE_INPUT);
        gpio_set_intr_type((gpio_num_t)_pin_dio1, GPIO_INTR_POSEDGE);
    }

    reset();

    // Verify chip is alive
    uint8_t status = 0;
    readCommand(SX126X_CMD_GET_STATUS, &status, 1);
    ESP_LOGI(_tag, "Status: 0x%02X", status);

    if (status == 0x00 || status == 0xFF) {
        ESP_LOGE(_tag, "SX1262 not responding (0x%02X). Check wiring.", status);
        return -1;
    }

    configGFSK();
    setFrequency(frequencyMHz);

    if (_pin_dio1 >= 0) {
        gpio_isr_handler_add((gpio_num_t)_pin_dio1, dio1IsrHandler, this);
    }

    ESP_LOGI(_tag, "SX1262 ready at %.4f MHz", frequencyMHz);
    return 0;
}

int radioHandler::startRx() {
    clearIrqStatus();

    // RX continuous (timeout = 0xFFFFFF)
    uint8_t rxParams[3] = {0xFF, 0xFF, 0xFF};
    writeCommand(SX126X_CMD_SET_RX, rxParams, 3);

    _rxActive = true;
    ESP_LOGI(_tag, "RX started");
    return 0;
}

// ============================================================
// IRQ handler (ISR context - minimal work only)
// ============================================================

void IRAM_ATTR radioHandler::dio1IsrHandler(void *arg) {
    radioHandler *self = (radioHandler *)arg;
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR(self->_irqSemaphore, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}

// ============================================================
// FIFO reading
// ============================================================

int radioHandler::readFifo(uint8_t *buffer, size_t maxLen) {
    uint8_t rxStatus[2] = {0, 0};
    readCommand(SX126X_CMD_GET_RX_BUFFER_STATUS, rxStatus, 2);

    uint8_t payloadLen = rxStatus[0];
    uint8_t rxStart    = rxStatus[1];

    if (payloadLen == 0) {
        return 0;
    }

    size_t readLen = payloadLen < maxLen ? payloadLen : maxLen;

    waitBusy();
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));

    uint8_t cmd = SX126X_CMD_READ_BUFFER;
    t.length    = 8;
    t.tx_buffer = &cmd;
    spi_device_transmit(_spi, &t);

    uint8_t offset = rxStart;
    memset(&t, 0, sizeof(t));
    t.length    = 8;
    t.tx_buffer = &offset;
    spi_device_transmit(_spi, &t);

    // ReadBuffer: 1 NOP byte, then payload data
    uint8_t *tmpBuf = (uint8_t *)calloc(readLen + 1, 1);
    if (tmpBuf == nullptr) {
        xSemaphoreGive(_spiMutex);
        return -1;
    }

    memset(&t, 0, sizeof(t));
    t.length    = (readLen + 1) * 8;
    t.rx_buffer = tmpBuf;
    uint8_t nop = 0x00;
    t.tx_buffer = &nop;
    spi_device_transmit(_spi, &t);

    memcpy(buffer, &tmpBuf[1], readLen);
    free(tmpBuf);

    xSemaphoreGive(_spiMutex);
    return (int)readLen;
}

// ============================================================
// BCH(32,21) decoding
// ============================================================

uint32_t radioHandler::bchDecode(uint32_t cw, bool *ok) {
    // Codeword layout: [31:11]=data(21b) [10:1]=BCH(10b) [0]=even parity
    uint32_t dataBits = (cw >> 11) & 0x1FFFFF;
    uint32_t bchBits  = (cw >> 1) & 0x3FF;

    // Compute BCH remainder via polynomial division
    uint32_t shifted = dataBits << 10;
    for (int i = 31; i >= 10; i--) {
        if (shifted & (1UL << i)) {
            shifted ^= ((uint32_t)BCH_GENERATOR << (i - 10));
        }
    }
    uint32_t calcBch = shifted & 0x3FF;

    if (calcBch == bchBits) {
        // Verify even parity
        uint32_t p = cw;
        p ^= p >> 16; p ^= p >> 8; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
        *ok = ((p & 1) == 0);
        return cw;
    }

    // Single-bit error correction
    for (int bit = 0; bit < 32; bit++) {
        uint32_t corrected = cw ^ (1UL << bit);
        uint32_t cData = (corrected >> 11) & 0x1FFFFF;
        uint32_t cBch  = (corrected >> 1) & 0x3FF;

        uint32_t cShifted = cData << 10;
        for (int i = 31; i >= 10; i--) {
            if (cShifted & (1UL << i)) {
                cShifted ^= ((uint32_t)BCH_GENERATOR << (i - 10));
            }
        }

        if ((cShifted & 0x3FF) == cBch) {
            uint32_t p = corrected;
            p ^= p >> 16; p ^= p >> 8; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
            if ((p & 1) == 0) {
                *ok = true;
                return corrected;
            }
        }
    }

    *ok = false;
    return cw;
}

// ============================================================
// POCSAG message assembly
// ============================================================

void radioHandler::processCodeword(uint32_t cw) {
    bool bchOk = false;
    uint32_t decoded = bchDecode(cw, &bchOk);

    if (!bchOk) {
        ESP_LOGW(_tag, "BCH fail: 0x%08X", cw);
        return;
    }

    if (decoded == POCSAG_IDLE_CODEWORD) {
        if (_msgActive) flushMessage();
        return;
    }

    uint8_t msgType = (decoded >> 31) & 1;

    if (msgType == 0) {
        // Address codeword: [30:13]=RIC(18b) [12:11]=function(2b)
        if (_msgActive) flushMessage();

        _currentAddress = (decoded >> 13) & 0x3FFFF;
        _msgActive  = true;
        _msgLen     = 0;
        _bitBuffer  = 0;
        _bitCount   = 0;
        memset(_msgBuffer, 0, sizeof(_msgBuffer));

        ESP_LOGI(_tag, "Addr RIC=%lu func=%d",
                 (unsigned long)_currentAddress, (int)((decoded >> 11) & 3));
    } else {
        // Message codeword: [30:11]=20 bits of packed 7-bit ASCII
        if (!_msgActive) return;

        uint32_t msgData = (decoded >> 11) & 0xFFFFF;

        // Accumulate bits and extract 7-bit characters.
        // Characters can span codeword boundaries.
        _bitBuffer = (_bitBuffer << 20) | msgData;
        _bitCount += 20;

        while (_bitCount >= 7 && _msgLen < sizeof(_msgBuffer) - 1) {
            int shift = _bitCount - 7;
            char c = (char)((_bitBuffer >> shift) & 0x7F);
            _bitCount -= 7;
            if (_bitCount > 0) {
                _bitBuffer &= (1ULL << _bitCount) - 1;
            } else {
                _bitBuffer = 0;
            }

            if (c == 0x04) {
                // EOT - end of message
                flushMessage();
                return;
            }
            if (c >= 0x20 || c == 0x0D || c == 0x0A) {
                _msgBuffer[_msgLen++] = c;
            }
        }
    }
}

void radioHandler::flushMessage() {
    if (!_msgActive) return;

    if (_msgLen > 0) {
        _msgBuffer[_msgLen] = 0;

        pocsagMessage_t msg;
        msg.address = _currentAddress;
        msg.rssi    = _lastRSSI;
        msg.length  = _msgLen;
        strncpy(msg.text, _msgBuffer, sizeof(msg.text) - 1);
        msg.text[sizeof(msg.text) - 1] = 0;

        if (xQueueSend(_msgQueue, &msg, 0) != pdTRUE) {
            ESP_LOGW(_tag, "Message queue full, dropping msg");
        }

        ESP_LOGI(_tag, "MSG RIC=%lu len=%u: %s",
                 (unsigned long)_currentAddress, _msgLen, _msgBuffer);
    }

    _msgActive = false;
    _msgLen    = 0;
    _bitBuffer = 0;
    _bitCount  = 0;
}

// ============================================================
// Radio processing (called from task context via available())
// ============================================================

void radioHandler::processRadio() {
    if (!_rxActive) return;
    if (xSemaphoreTake(_irqSemaphore, 0) != pdTRUE) return;

    uint16_t irq = getIrqStatus();

    if (irq & SX126X_IRQ_SYNCWORD_VALID) {
        _lastRSSI = getRSSI();
        ESP_LOGI(_tag, "Sync detected, RSSI=%d", _lastRSSI);
    }

    if (irq & SX126X_IRQ_RX_DONE) {
        uint8_t fifoData[POCSAG_BATCH_BYTES];
        int len = readFifo(fifoData, sizeof(fifoData));

        if (len >= 4) {
            int numCodewords = len / 4;
            ESP_LOGI(_tag, "Batch: %d codewords", numCodewords);

            for (int i = 0; i < numCodewords; i++) {
                uint32_t cw = ((uint32_t)fifoData[i * 4] << 24) |
                              ((uint32_t)fifoData[i * 4 + 1] << 16) |
                              ((uint32_t)fifoData[i * 4 + 2] << 8) |
                              ((uint32_t)fifoData[i * 4 + 3]);
                processCodeword(cw);
            }
        }

        // Re-enter RX for the next batch (startRx clears IRQs)
        startRx();
    } else {
        clearIrqStatus();
    }
}

// ============================================================
// Public API
// ============================================================

int radioHandler::available() {
    processRadio();
    return (int)uxQueueMessagesWaiting(_msgQueue);
}

int radioHandler::readMessage(uint8_t *buffer, size_t maxLen, int *addr) {
    processRadio();

    pocsagMessage_t msg;
    if (xQueueReceive(_msgQueue, &msg, 0) == pdTRUE) {
        size_t copyLen = msg.length < maxLen ? msg.length : maxLen;
        memcpy(buffer, msg.text, copyLen);
        *addr = (int)msg.address;
        _lastRSSI = msg.rssi;
        return (int)copyLen;
    }
    return -1;
}

int radioHandler::getRSSI() {
    uint8_t rssiReg[3] = {0, 0, 0};
    readCommand(SX126X_CMD_GET_RSSI_INST, rssiReg, 3);

    // rssiReg[0]=status, [1..2]=RSSI raw; RSSI(dBm) = -raw/2
    uint16_t rssiRaw = (rssiReg[1] << 8) | rssiReg[2];
    int rssi = -(int)(rssiRaw / 2);
    _lastRSSI = rssi;
    return rssi;
}
