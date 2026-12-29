/*
 * radioHandler_sx1278.cpp
 *
 * Lightweight SX1278 driver for POCSAG reception.
 * Self-contained: no RadioLib dependency.
 *
 * Architecture:
 *  - SX1278 in FSK packet mode, 1200 baud, 4.5 kHz deviation, NRZ
 *  - Hardware sync-word detection on the demodulated, inverted POCSAG sync
 *  - Fixed-length packet = 64 bytes (16 codewords = 1 batch after sync)
 *    The SX1278 FIFO is exactly 64 bytes — one full POCSAG batch fits.
 *  - DIO0 (PayloadReady) interrupt -> semaphore -> task-context processing
 *  - BCH(32,21) error detection with 1-bit correction
 *  - 7-bit ASCII message unpacking across codeword boundaries
 *  - Decoded messages pushed to a FreeRTOS queue
 */

#include "radioHandler.h"
#include "pocsagEncoder.h"
#include "config.h"

#ifdef SX1278

#include <string.h>
#include <stdlib.h>
#include <esp_timer.h>
#include <freertos/task.h>

// === SX1278 Register Addresses (FSK mode) ===
#define SX1278_REG_FIFO            0x00
#define SX1278_REG_OPMODE          0x01
#define SX1278_REG_PACONFIG        0x09
#define SX1278_REG_BITRATEMSB      0x02
#define SX1278_REG_BITRATELSB      0x03
#define SX1278_REG_FDEVMSB         0x04
#define SX1278_REG_FDEVLSB         0x05
#define SX1278_REG_FRFMSB          0x06
#define SX1278_REG_FRFMID          0x07
#define SX1278_REG_FRFLSB          0x08
#define SX1278_REG_PARAMP          0x0A
#define SX1278_REG_OCP             0x0B
#define SX1278_REG_LNA             0x0C
#define SX1278_REG_RXCONFIG        0x0D
#define SX1278_REG_RSSICONFIG      0x0E
#define SX1278_REG_RSSIVALUE       0x11
#define SX1278_REG_RXBW            0x12
#define SX1278_REG_PREAMBLEDETECT  0x1F
#define SX1278_REG_PREAMBLEMSB     0x25
#define SX1278_REG_PREAMBLELSB     0x26
#define SX1278_REG_SYNCCONFIG      0x27
#define SX1278_REG_SYNCVALUE1      0x28
#define SX1278_REG_PACKETCONFIG1   0x30
#define SX1278_REG_PACKETCONFIG2   0x31
#define SX1278_REG_PAYLOADLENGTH   0x32
#define SX1278_REG_FIFOTHRESH      0x35
#define SX1278_REG_IRQFLAGS1       0x3E
#define SX1278_REG_IRQFLAGS2       0x3F
#define SX1278_REG_DIOMAPPING1     0x40
#define SX1278_REG_DIOMAPPING2     0x41
#define SX1278_REG_VERSION         0x42
#define SX1278_REG_PLLHOP          0x44
#define SX1278_REG_PADAC           0x4D

// === SX1278 RegOpMode bits ===
#define SX1278_MODE_SLEEP     0x00
#define SX1278_MODE_STDBY     0x01
#define SX1278_MODE_FS        0x02
#define SX1278_MODE_RX        0x05 // FSK receive mode (0x04 is FSRx)
#define SX1278_MODE_TX        0x03
#define SX1278_OPMODE_MODE_MASK          0x07
#define SX1278_OPMODE_FSK_RX_READ_MASK   0x06 // RadioLib #276: FSK RX bit 0 can read back incorrectly
#define SX1278_LONG_RANGE_OFF 0x00
#define SX1278_LOW_FREQ_ON    0x08
#define SX1278_OPMODE_FSK_LF  (SX1278_LONG_RANGE_OFF | SX1278_LOW_FREQ_ON)

// === SX1278 RegSyncConfig bits ===
#define SX1278_PREAMBLE_POLARITY_0X55 0x20
#define SX1278_SYNC_ON      0x10
#define SX1278_SYNC_SIZE_4  0x03

// === SX1278 RegPacketConfig1 bits ===
#define SX1278_PACKET_FIXED_LEN  0x00
#define SX1278_PACKET_VARIABLE   0x80
#define SX1278_CRC_OFF           0x00
#define SX1278_ADDR_FILT_OFF     0x00

// === SX1278 RegPacketConfig2 bits ===
#define SX1278_PACKET_MODE_FSK   0x40
#define SX1278_PACKET_MODE_CONTINUOUS 0x00
#define SX1278_PA_BOOST_10DBM   0xF8
#define SX1278_OCP_100MA        0x2B
#define SX1278_PA_DAC_NORMAL    0x84 // Default upper bits with high-power DAC disabled
#define SX1278_PLLHOP_FAST      0xAD // FastHopOn with the reserved reset value 0x2D preserved

// === SX1278 RegDioMapping1: DIO0 = PayloadReady (00 in bits 7-6) ===
#define SX1278_DIO0_PAYLOADREADY  0x00

// === SX1278 RegIrqFlags2 bits ===
#define SX1278_IRQ2_PAYLOADREADY  0x04
#define SX1278_IRQ2_FIFOOVERRUN   0x10

// === SX1278 RegIrqFlags1 bits ===
#define SX1278_IRQ1_MODEREADY      0x80
#define SX1278_IRQ1_RXREADY        0x40
#define SX1278_IRQ1_RSSI           0x08
#define SX1278_IRQ1_PREAMBLEDETECT 0x02
#define SX1278_IRQ1_SYNCADDRESS    0x01

// === RF parameters ===
#define SX1278_FXOSC      32000000UL
#define SX1278_FSTEP      61.03515625 // FXOSC / 2^19

#define POCSAG_BITRATE    POCSAG_TX_BITRATE
#define POCSAG_FDEV       4500  // Hz

// Bit rate register = FXOSC / bitrate = 32000000 / 1200 = 26667 = 0x682B
#define POCSAG_BITRATE_REG  26667

// Freq deviation register = FDEV / FSTEP = 4500 / 61.035 = 74 = 0x004A
#define POCSAG_FDEV_REG     74
#define POCSAG_TX_MIN_FDEV_REG ((600UL * (1UL << 19)) / SX1278_FXOSC)
#define POCSAG_TX_TIMING_TOLERANCE_US 50
#define SX1278_MODE_READY_TIMEOUT_US 5000

// RX bandwidth: ~15.6 kHz (wide enough for 1200bd + 4.5kHz deviation)
// RegRxBw = 0x05 (mantissa 16, exponent 5)
#define POCSAG_RXBW_REG     0x05

// === BCH(32,21) generator polynomial ===
#define BCH_GENERATOR 0x769

static const char *TAG = "SX1278";

radioHandler::radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                           int pin_dio0, int pin_rst)
    : _pin_sck(pin_sck), _pin_miso(pin_miso), _pin_mosi(pin_mosi),
      _pin_cs(pin_cs), _pin_rst(pin_rst), _pin_dio0(pin_dio0),
      _spi(nullptr), _spiMutex(nullptr), _irqSemaphore(nullptr),
      _tag(TAG), _frequency(0), _rxActive(false), _lastRSSI(-180),
      _msgQueue(nullptr), _currentAddress(0), _msgLen(0),
      _msgActive(false), _msgPriority(0), _bitBuffer(0), _bitCount(0) {
    memset(_msgBuffer, 0, sizeof(_msgBuffer));
}

// ============================================================
// Low-level SPI register access (SX1278: 1 addr byte + data)
// ============================================================

int radioHandler::writeRegStatus(uint8_t addr, uint8_t value) {
    uint8_t buf[2] = {(uint8_t)(addr | 0x80), value};
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 16;
    t.tx_buffer = buf;

    xSemaphoreTake(_spiMutex, portMAX_DELAY);
    esp_err_t result = spi_device_transmit(_spi, &t);
    xSemaphoreGive(_spiMutex);
    if (result != ESP_OK) {
        if (_deferTxErrors) {
            if (!_spiError.pending) {
                _spiError.pending = true;
                _spiError.read = false;
                _spiError.frequency = false;
                _spiError.reg = addr;
                _spiError.value = value;
                _spiError.frf = 0;
                _spiError.code = result;
            }
        } else {
            ESP_LOGE(_tag, "SPI write reg=0x%02X value=0x%02X failed: %d", addr, value, result);
        }
    }
    return result == ESP_OK ? 0 : -1;
}

void radioHandler::writeReg(uint8_t addr, uint8_t value) {
    (void)writeRegStatus(addr, value);
}

int radioHandler::readRegStatus(uint8_t addr, uint8_t *value) {
    if (value == nullptr) return -1;
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    uint8_t txBuf[2] = {(uint8_t)(addr & 0x7F), 0x00}; // bit 7 = 0 for read
    uint8_t rxBuf[2] = {0, 0};

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 16;
    t.tx_buffer = txBuf;
    t.rx_buffer = rxBuf;
    esp_err_t result = spi_device_transmit(_spi, &t);

    xSemaphoreGive(_spiMutex);
    if (result == ESP_OK) {
        *value = rxBuf[1];
    } else if (_deferTxErrors) {
        if (!_spiError.pending) {
            _spiError.pending = true;
            _spiError.read = true;
            _spiError.frequency = false;
            _spiError.reg = addr;
            _spiError.value = 0;
            _spiError.frf = 0;
            _spiError.code = result;
        }
    } else {
        ESP_LOGE(_tag, "SPI read reg=0x%02X failed: %d", addr, result);
    }
    return result == ESP_OK ? 0 : -1;
}

uint8_t radioHandler::readReg(uint8_t addr) {
    uint8_t value = 0;
    (void)readRegStatus(addr, &value);
    return value;
}

void radioHandler::writeRegs(uint8_t addr, const uint8_t *data, size_t len) {
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    uint8_t *buf = (uint8_t *)malloc(len + 1);
    if (buf == nullptr) {
        xSemaphoreGive(_spiMutex);
        return;
    }
    buf[0] = (uint8_t)(addr | 0x80);
    memcpy(&buf[1], data, len);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = (len + 1) * 8;
    t.tx_buffer = buf;
    spi_device_transmit(_spi, &t);

    free(buf);
    xSemaphoreGive(_spiMutex);
}

void radioHandler::readRegs(uint8_t addr, uint8_t *data, size_t len) {
    xSemaphoreTake(_spiMutex, portMAX_DELAY);

    uint8_t *txBuf = (uint8_t *)calloc(len + 1, 1);
    uint8_t *rxBuf = (uint8_t *)calloc(len + 1, 1);
    if (txBuf == nullptr || rxBuf == nullptr) {
        free(txBuf); free(rxBuf);
        xSemaphoreGive(_spiMutex);
        return;
    }
    txBuf[0] = (uint8_t)(addr & 0x7F);

    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = (len + 1) * 8;
    t.tx_buffer = txBuf;
    t.rx_buffer = rxBuf;
    spi_device_transmit(_spi, &t);

    memcpy(data, &rxBuf[1], len);

    free(txBuf);
    free(rxBuf);
    xSemaphoreGive(_spiMutex);
}

void radioHandler::readFifo(uint8_t *data, size_t len) {
    readRegs(SX1278_REG_FIFO, data, len);
}

// ============================================================
// SX1278 configuration
// ============================================================

int radioHandler::reset() {
    if (_pin_rst >= 0) {
        gpio_set_direction((gpio_num_t)_pin_rst, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)_pin_rst, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level((gpio_num_t)_pin_rst, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return 0;
}

int radioHandler::writeFrequencyRaw(uint32_t frf) {
    uint8_t buffer[4] = {
        (uint8_t)(SX1278_REG_FRFMSB | 0x80),
        (uint8_t)(frf >> 16),
        (uint8_t)(frf >> 8),
        (uint8_t)frf
    };
    spi_transaction_t transaction;
    memset(&transaction, 0, sizeof(transaction));
    transaction.length = sizeof(buffer) * 8;
    transaction.tx_buffer = buffer;

    xSemaphoreTake(_spiMutex, portMAX_DELAY);
    esp_err_t result = spi_device_transmit(_spi, &transaction);
    xSemaphoreGive(_spiMutex);
    if (result != ESP_OK) {
        if (_deferTxErrors) {
            if (!_spiError.pending) {
                _spiError.pending = true;
                _spiError.read = false;
                _spiError.frequency = true;
                _spiError.reg = SX1278_REG_FRFMSB;
                _spiError.value = 0;
                _spiError.frf = frf;
                _spiError.code = result;
            }
        } else {
            ESP_LOGE(_tag, "SPI frequency write frf=0x%06X failed: %d", frf, result);
        }
    }
    return result == ESP_OK ? 0 : -1;
}

int radioHandler::setFrequency(float mhz) {
    uint32_t frf = (uint32_t)((double)mhz * 1000000.0 / SX1278_FSTEP);
    int result = writeFrequencyRaw(frf);
    if (result != 0) return result;
    _frequency = mhz;
    ESP_LOGI(_tag, "Freq: %.4f MHz (reg=0x%06X)", mhz, frf);
    return 0;
}

int radioHandler::setSyncWord(uint32_t syncWord) {
    uint8_t syncBytes[4] = {
        (uint8_t)(syncWord >> 24),
        (uint8_t)(syncWord >> 16),
        (uint8_t)(syncWord >> 8),
        (uint8_t)(syncWord)
    };
    writeRegs(SX1278_REG_SYNCVALUE1, syncBytes, 4);
    return 0;
}

int radioHandler::configFSK() {
    ESP_LOGI(_tag, "Configuring FSK packet mode for POCSAG...");

    // Sleep mode first
    writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_SLEEP);
    vTaskDelay(pdMS_TO_TICKS(10));

    // No modulation shaping, default PA ramp
    writeReg(SX1278_REG_PARAMP, 0x09);

    // Bit rate: 1200 bps
    writeReg(SX1278_REG_BITRATEMSB, (uint8_t)(POCSAG_BITRATE_REG >> 8));
    writeReg(SX1278_REG_BITRATELSB, (uint8_t)(POCSAG_BITRATE_REG));

    // Frequency deviation: 4.5 kHz
    writeReg(SX1278_REG_FDEVMSB, (uint8_t)(POCSAG_FDEV_REG >> 8));
    writeReg(SX1278_REG_FDEVLSB, (uint8_t)(POCSAG_FDEV_REG));

    // RX bandwidth
    writeReg(SX1278_REG_RXBW, POCSAG_RXBW_REG);

    // LNA: max gain, boost on
    writeReg(SX1278_REG_LNA, 0x23);

    // AGC auto, triggered by preamble detect; AFC off
    writeReg(SX1278_REG_RXCONFIG, 0x0E);
    writeReg(SX1278_REG_RSSICONFIG, 0x02);
    writeReg(SX1278_REG_PREAMBLEDETECT, 0xAA);

    // Preamble length: 576 bits = 72 bytes
    writeReg(SX1278_REG_PREAMBLEMSB, 0x00);
    writeReg(SX1278_REG_PREAMBLELSB, 0x48);

    // Sync word: enabled, 4 bytes, automatic RX restart off
    writeReg(SX1278_REG_SYNCCONFIG,
             SX1278_PREAMBLE_POLARITY_0X55 | SX1278_SYNC_ON | SX1278_SYNC_SIZE_4);
    setSyncWord(POCSAG_BATCH_SYNC_INVERTED);

    // Packet config 1: fixed length, no CRC, no address filtering
    writeReg(SX1278_REG_PACKETCONFIG1,
             SX1278_PACKET_FIXED_LEN | SX1278_CRC_OFF | SX1278_ADDR_FILT_OFF);

    // Packet config 2: packet mode
    writeReg(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_FSK);

    // Payload length: 64 bytes (16 codewords = 1 POCSAG batch after sync)
    writeReg(SX1278_REG_PAYLOADLENGTH, POCSAG_BATCH_BYTES);

    // FIFO threshold: interrupt when at least 1 byte in FIFO
    writeReg(SX1278_REG_FIFOTHRESH, 0x00);

    // DIO mapping: DIO0 = PayloadReady (bits 7-6 = 00)
    writeReg(SX1278_REG_DIOMAPPING1, SX1278_DIO0_PAYLOADREADY);
    writeReg(SX1278_REG_DIOMAPPING2, 0x00);

    // Clear any pending IRQs
    readReg(SX1278_REG_IRQFLAGS1);
    readReg(SX1278_REG_IRQFLAGS2);

    // Standby
    writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY);
    vTaskDelay(pdMS_TO_TICKS(5));

    ESP_LOGI(_tag, "FSK config done");
    return 0;
}

int radioHandler::begin(float frequencyMHz, const char *tag, esp_log_level_t level) {
    _tag = tag;
    esp_log_level_set(_tag, level);

    ESP_LOGI(_tag, "Init lightweight SX1278 driver...");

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
    busConfig.max_transfer_sz = 128;

    esp_err_t ret = spi_bus_initialize(LORA_SPI_HOST, &busConfig, SPI_DMA_CH_AUTO);
    if (ret == ESP_ERR_INVALID_STATE) {
        // Bus already initialized (e.g. shared with display) — just add our device
        ESP_LOGI(_tag, "SPI bus already initialized, using existing bus");
        ret = ESP_OK;
    } else if (ret != ESP_OK) {
        ESP_LOGE(_tag, "SPI bus init failed: %d", ret);
        return -1;
    }

    spi_device_interface_config_t devConfig = {};
    devConfig.clock_speed_hz = 2000000; // 2 MHz (conservative for breadboard wiring)
    devConfig.mode           = 0;
    devConfig.spics_io_num   = _pin_cs;
    devConfig.queue_size     = 7;

    ret = spi_bus_add_device(LORA_SPI_HOST, &devConfig, &_spi);
    if (ret != ESP_OK) {
        ESP_LOGE(_tag, "SPI device add failed: %d", ret);
        return -1;
    }

    // DIO0: input, rising edge interrupt (PayloadReady)
    if (_pin_dio0 >= 0) {
        gpio_set_direction((gpio_num_t)_pin_dio0, GPIO_MODE_INPUT);
        gpio_set_intr_type((gpio_num_t)_pin_dio0, GPIO_INTR_POSEDGE);
    }

    reset();

    // Verify chip is alive: read version register
    uint8_t version = readReg(SX1278_REG_VERSION);
    ESP_LOGI(_tag, "SX1278 version: 0x%02X (expected 0x12)", version);

    if (version == 0x00 || version == 0xFF) {
        ESP_LOGE(_tag, "SX1278 not responding (version=0x%02X). Check wiring.", version);
        // Diagnostic: read several registers to help identify the issue
        ESP_LOGI(_tag, "Diagnostic register dump:");
        ESP_LOGI(_tag, "  REG_OPMODE(0x01)      = 0x%02X", readReg(0x01));
        ESP_LOGI(_tag, "  REG_FRFMSB(0x06)      = 0x%02X", readReg(0x06));
        ESP_LOGI(_tag, "  REG_FRFMID(0x07)      = 0x%02X", readReg(0x07));
        ESP_LOGI(_tag, "  REG_FRFLSB(0x08)      = 0x%02X", readReg(0x08));
        ESP_LOGI(_tag, "  REG_VERSION(0x42)     = 0x%02X", readReg(0x42));
        ESP_LOGI(_tag, "  Check: SCK=%d MISO=%d MOSI=%d CS=%d RST=%d",
                 _pin_sck, _pin_miso, _pin_mosi, _pin_cs, _pin_rst);
        ESP_LOGI(_tag, "  If all reads are 0x00: MISO floating or CS wrong");
        ESP_LOGI(_tag, "  If all reads are 0xFF: MISO pulled high or no chip");
        return -1;
    }

    if (configFSK() != 0 || setFrequency(frequencyMHz) != 0) {
        ESP_LOGE(_tag, "Failed to configure SX1278 frequency");
        return -1;
    }

    ESP_LOGI(_tag, "FSK readback: bitrate=%02X%02X fdev=%02X%02X frf=%02X%02X%02X",
             readReg(SX1278_REG_BITRATEMSB), readReg(SX1278_REG_BITRATELSB),
             readReg(SX1278_REG_FDEVMSB), readReg(SX1278_REG_FDEVLSB),
             readReg(SX1278_REG_FRFMSB), readReg(SX1278_REG_FRFMID),
             readReg(SX1278_REG_FRFLSB));
    ESP_LOGI(_tag, "FSK readback: lna=%02X rxconfig=%02X rxbw=%02X preamble=%02X sync=%02X packet2=%02X",
             readReg(SX1278_REG_LNA), readReg(SX1278_REG_RXCONFIG),
             readReg(SX1278_REG_RXBW), readReg(SX1278_REG_PREAMBLEDETECT),
             readReg(SX1278_REG_SYNCCONFIG), readReg(SX1278_REG_PACKETCONFIG2));

    if (_pin_dio0 >= 0) {
        gpio_isr_handler_add((gpio_num_t)_pin_dio0, dio0IsrHandler, this);
    }

    ESP_LOGI(_tag, "SX1278 ready at %.4f MHz", frequencyMHz);
    return 0;
}

int radioHandler::waitForMode(uint8_t expectedMode, uint8_t *lastMode, uint8_t *lastIrqFlags) {
    if (lastMode == nullptr || lastIrqFlags == nullptr) return -1;
    *lastMode = 0xFF;
    *lastIrqFlags = 0xFF;
    // The SX1278 can report FSRx (0x04) after an FSK RX (0x05) write even
    // though reception starts. Match RadioLib's workaround and ignore only
    // bit 0 for RX; TX, standby and ModeReady retain their exact checks.
    uint8_t modeMask = (expectedMode & SX1278_OPMODE_MODE_MASK) == SX1278_MODE_RX
                           ? SX1278_OPMODE_FSK_RX_READ_MASK
                           : SX1278_OPMODE_MODE_MASK;
    int64_t deadline = esp_timer_get_time() + SX1278_MODE_READY_TIMEOUT_US;
    do {
        uint8_t mode = 0;
        uint8_t irqFlags = 0;
        if (readRegStatus(SX1278_REG_OPMODE, &mode) != 0) return -1;
        *lastMode = mode;
        if (readRegStatus(SX1278_REG_IRQFLAGS1, &irqFlags) != 0) return -1;
        *lastIrqFlags = irqFlags;
        if ((mode & modeMask) == (expectedMode & modeMask) &&
            (irqFlags & SX1278_IRQ1_MODEREADY) != 0) {
            return 0;
        }
    } while (esp_timer_get_time() < deadline);
    return -1;
}

int radioHandler::enterStandby(int64_t *nextBitDeadlineUs) {
    PocsagTxStandbyTiming timing;
    pocsagTxStandbyTimingInit(&timing, nextBitDeadlineUs != nullptr);
    bool transitionFailed = false;
    uint8_t mode = 0xFF;
    uint8_t irqFlags = 0xFF;
    auto recordError = [this](bool timingError, int64_t offsetUs,
                              uint8_t lastMode, uint8_t lastIrqFlags) {
        if (_deferTxErrors) {
            if (!_standbyError.pending) {
                _standbyError.pending = true;
                _standbyError.timing = timingError;
                _standbyError.offsetUs = offsetUs;
                _standbyError.mode = lastMode;
                _standbyError.irqFlags = lastIrqFlags;
            }
            return;
        }
        if (timingError) {
            ESP_LOGE(_tag, "Standby missed final TX deadline by %lld us (opmode=0x%02X irq1=0x%02X)",
                     (long long)offsetUs, (unsigned)lastMode, (unsigned)lastIrqFlags);
        } else {
            ESP_LOGE(_tag, "Could not verify SX1278 standby mode after three attempts (opmode=0x%02X irq1=0x%02X)",
                     (unsigned)lastMode, (unsigned)lastIrqFlags);
        }
    };

    for (int attempt = 0; attempt < 3; attempt++) {
        // The RF deadline applies to issuing the stop command, not to the
        // radio's subsequent hardware mode-transition time.
        int64_t writeStarted = esp_timer_get_time();
        if (writeRegStatus(SX1278_REG_OPMODE,
                           SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY) != 0) {
            continue;
        }
        bool wasPending = timing.pending;
        bool timingOk = pocsagTxStandbyTimingCheck(
            &timing, writeStarted,
            nextBitDeadlineUs != nullptr ? *nextBitDeadlineUs : 0,
            POCSAG_TX_TIMING_TOLERANCE_US);
        int waitResult = waitForMode(SX1278_MODE_STDBY, &mode, &irqFlags);
        if (wasPending && !timingOk) {
            recordError(true, writeStarted - *nextBitDeadlineUs, mode, irqFlags);
        }
        if (waitResult == 0) {
            if (transitionFailed) recordError(false, 0, mode, irqFlags);
            return timing.ok && !transitionFailed ? 0 : -1;
        }
        transitionFailed = true;
    }
    recordError(false, 0, mode, irqFlags);
    return -1;
}

int radioHandler::startRx() {
    _rxActive = false;
    int result = enterStandby();
    vTaskDelay(pdMS_TO_TICKS(5));

    _msgActive = false;
    _msgLen = 0;
    _bitBuffer = 0;
    _bitCount = 0;
    if (_irqSemaphore != nullptr) {
        while (xSemaphoreTake(_irqSemaphore, 0) == pdTRUE) {}
    }
    readReg(SX1278_REG_IRQFLAGS1);
    readReg(SX1278_REG_IRQFLAGS2);
    if (writeRegStatus(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_FSK) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FIFOTHRESH, 0x00) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_DIOMAPPING1, SX1278_DIO0_PAYLOADREADY) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_DIOMAPPING2, 0x00) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVMSB, (uint8_t)(POCSAG_FDEV_REG >> 8)) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVLSB, (uint8_t)POCSAG_FDEV_REG) != 0) result = -1;
    uint32_t baseFrf = (uint32_t)((double)_frequency * 1000000.0 / SX1278_FSTEP);
    if (writeFrequencyRaw(baseFrf) != 0) result = -1;
    if (result != 0) {
        writeRegStatus(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY);
        return result;
    }

    result = writeRegStatus(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_RX);
    if (result != 0) return result;
    uint8_t mode = 0xFF;
    uint8_t irqFlags = 0xFF;
    if (waitForMode(SX1278_MODE_RX, &mode, &irqFlags) != 0) {
        ESP_LOGE(_tag, "Could not verify RX mode (opmode=0x%02X irq1=0x%02X)",
                 (unsigned)mode, (unsigned)irqFlags);
        return -1;
    }
    _rxActive = true;
    ESP_LOGI(_tag, "RX started (opmode=0x%02X irq1=0x%02X)",
             (unsigned)mode, (unsigned)irqFlags);
    return 0;
}

int radioHandler::stopRx() {
    _rxActive = false;
    int result = enterStandby();
    vTaskDelay(pdMS_TO_TICKS(5));
    if (_irqSemaphore != nullptr) {
        while (xSemaphoreTake(_irqSemaphore, 0) == pdTRUE) {}
    }
    _msgActive = false;
    _msgLen = 0;
    _bitBuffer = 0;
    _bitCount = 0;
    return result;
}

static uint32_t pocsagTxFrequency(uint32_t codeword, int bit, uint32_t baseFrf) {
    return (codeword & (1UL << bit)) != 0
               ? baseFrf - POCSAG_FDEV_REG
               : baseFrf + POCSAG_FDEV_REG;
}

int radioHandler::transmitCodeword(uint32_t codeword, uint32_t baseFrf, PocsagTxTiming *timing) {
    if (timing == nullptr) return -1;
    for (int bit = 31; bit >= 0; bit--) {
        // The first frequency is preloaded before TX starts. Later bits need
        // only one FRF write; rewriting OPMODE every bit adds jitter.
        uint32_t streamBit = timing->bitIndex;
        int64_t writeStarted = esp_timer_get_time();
        if (writeStarted > timing->nextDeadlineUs + POCSAG_TX_TIMING_TOLERANCE_US) {
            timing->errorPending = true;
            timing->errorStartLate = true;
            timing->errorBit = streamBit;
            timing->errorCodewordBit = bit;
            timing->errorOffsetUs = writeStarted - timing->nextDeadlineUs;
            return -1;
        }
        if (streamBit != 0 &&
            writeFrequencyRaw(pocsagTxFrequency(codeword, bit, baseFrf)) != 0) {
            return -1;
        }
        timing->bitIndex++;
        timing->nextDeadlineUs = timing->startUs + pocsagTxBitOffsetUs(timing->bitIndex);
        while (esp_timer_get_time() < timing->nextDeadlineUs) {}
        int64_t completed = esp_timer_get_time();
        if (completed > timing->nextDeadlineUs + POCSAG_TX_TIMING_TOLERANCE_US) {
            timing->errorPending = true;
            timing->errorStartLate = false;
            timing->errorBit = streamBit;
            timing->errorCodewordBit = bit;
            timing->errorOffsetUs = completed - timing->nextDeadlineUs;
            return -1;
        }
    }
    return 0;
}

int radioHandler::configureTxPa() {
    int result = 0;
    if (writeRegStatus(SX1278_REG_PACONFIG, SX1278_PA_BOOST_10DBM) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_OCP, SX1278_OCP_100MA) != 0) result = -1;
    // Restore the complete reset value, not just the low power-mode bits.
    // A previous 0x04 write leaves bit 7 cleared until the radio is reset.
    if (writeRegStatus(SX1278_REG_PADAC, SX1278_PA_DAC_NORMAL) != 0) {
        result = -1;
    } else {
        uint8_t paDac = 0;
        if (readRegStatus(SX1278_REG_PADAC, &paDac) != 0) {
            result = -1;
        } else if (paDac != SX1278_PA_DAC_NORMAL) {
            ESP_LOGW(_tag, "PA_DAC readback 0x%02X, expected 0x%02X",
                     (unsigned)paDac, (unsigned)SX1278_PA_DAC_NORMAL);
            result = -1;
        }
    }
    if (writeRegStatus(SX1278_REG_PARAMP, 0x09) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PLLHOP, SX1278_PLLHOP_FAST) != 0) {
        result = -1;
    } else {
        uint8_t pllHop = 0;
        if (readRegStatus(SX1278_REG_PLLHOP, &pllHop) != 0) {
            result = -1;
        } else if (pllHop != SX1278_PLLHOP_FAST) {
            ESP_LOGW(_tag, "PLL_HOP readback 0x%02X, expected 0x%02X",
                     (unsigned)pllHop, (unsigned)SX1278_PLLHOP_FAST);
            result = -1;
        }
    }
    return result;
}

int radioHandler::transmitMessage(uint32_t ric, const char *text, size_t length) {
    PocsagTxMessage encoded;
    uint32_t stream[POCSAG_TX_MAX_STREAM_CODEWORDS];
    if (!pocsagEncodeMessage(ric, text, length, &encoded)) return -1;
    size_t streamLength = pocsagSerializeMessage(&encoded, stream, POCSAG_TX_MAX_STREAM_CODEWORDS);
    if (streamLength == 0) return -1;

    // The S3 Mini shares this bus with the ST7567. Exclude display transactions
    // for the complete timing-critical TX and register-restoration sequence.
    esp_err_t busResult = spi_device_acquire_bus(_spi, portMAX_DELAY);
    if (busResult != ESP_OK) {
        ESP_LOGE(_tag, "Could not acquire SPI bus for POCSAG TX: %d", busResult);
        return -1;
    }
    // Do not let serial logging extend a timing-critical transmission.
    // Record diagnostics and emit them after standby and bus release.
    memset(&_spiError, 0, sizeof(_spiError));
    memset(&_standbyError, 0, sizeof(_standbyError));
    memset(&_txEntryError, 0, sizeof(_txEntryError));
    _deferTxErrors = true;

    const uint32_t baseFrf = (uint32_t)((double)_frequency * 1000000.0 / SX1278_FSTEP);
    int result = stopRx();
    if (configureTxPa() != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVMSB, 0x00) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVLSB, POCSAG_TX_MIN_FDEV_REG) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG1,
                       SX1278_PACKET_FIXED_LEN | SX1278_CRC_OFF | SX1278_ADDR_FILT_OFF) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_CONTINUOUS) != 0) result = -1;

    PocsagTxTiming timing = {};
    if (result == 0 &&
        writeFrequencyRaw(pocsagTxFrequency(stream[0], 31, baseFrf)) != 0) {
        result = -1;
    }
    // The first frequency is loaded while in standby. Start bit 0 only after
    // the hardware reports TX ready, excluding mode-transition latency from
    // the data-bit schedule without hiding a failed TX entry.
    if (result == 0) {
        if (writeRegStatus(SX1278_REG_OPMODE,
                           SX1278_OPMODE_FSK_LF | SX1278_MODE_TX) != 0) {
            result = -1;
        } else {
            uint8_t mode = 0xFF;
            uint8_t irqFlags = 0xFF;
            if (waitForMode(SX1278_MODE_TX, &mode, &irqFlags) != 0) {
                result = -1;
                _txEntryError.pending = true;
                _txEntryError.mode = mode;
                _txEntryError.irqFlags = irqFlags;
            } else {
                timing.startUs = esp_timer_get_time();
                timing.nextDeadlineUs = timing.startUs;
            }
        }
    }

    // Only a fully transmitted stream has a final deadline.
    bool streamCompleted = false;
    if (result == 0) {
        for (size_t i = 0; i < streamLength; i++) {
            if (transmitCodeword(stream[i], baseFrf, &timing) != 0) {
                result = -1;
                break;
            }
        }
        streamCompleted = result == 0 && timing.bitIndex == streamLength * 32;
    }

    if (enterStandby(streamCompleted ? &timing.nextDeadlineUs : nullptr) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_FSK) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVMSB, (uint8_t)(POCSAG_FDEV_REG >> 8)) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVLSB, (uint8_t)POCSAG_FDEV_REG) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FIFOTHRESH, 0x00) != 0) result = -1;
    if (writeFrequencyRaw(baseFrf) != 0) result = -1;
    spi_device_release_bus(_spi);
    _deferTxErrors = false;
    if (_spiError.pending || _standbyError.pending || _txEntryError.pending) result = -1;

    if (timing.errorPending) {
        if (timing.errorStartLate) {
            ESP_LOGE(_tag, "TX stream bit %lu (codeword bit %d) started %lld us late",
                     (unsigned long)timing.errorBit, timing.errorCodewordBit,
                     (long long)timing.errorOffsetUs);
        } else {
            ESP_LOGE(_tag, "TX stream bit %lu (codeword bit %d) overran deadline by %lld us",
                     (unsigned long)timing.errorBit, timing.errorCodewordBit,
                     (long long)timing.errorOffsetUs);
        }
    }
    if (_txEntryError.pending) {
        ESP_LOGE(_tag, "Could not verify TX mode (opmode=0x%02X irq1=0x%02X)",
                 (unsigned)_txEntryError.mode, (unsigned)_txEntryError.irqFlags);
    }
    if (_standbyError.pending) {
        if (_standbyError.timing) {
            ESP_LOGE(_tag, "Standby missed final TX deadline by %lld us (opmode=0x%02X irq1=0x%02X)",
                     (long long)_standbyError.offsetUs,
                     (unsigned)_standbyError.mode, (unsigned)_standbyError.irqFlags);
        } else {
            ESP_LOGE(_tag, "Could not verify SX1278 standby mode after three attempts (opmode=0x%02X irq1=0x%02X)",
                     (unsigned)_standbyError.mode, (unsigned)_standbyError.irqFlags);
        }
    }
    if (_spiError.pending) {
        if (_spiError.frequency) {
            ESP_LOGE(_tag, "SPI frequency write frf=0x%06X failed: %d",
                     (unsigned)_spiError.frf, _spiError.code);
        } else if (_spiError.read) {
            ESP_LOGE(_tag, "SPI read reg=0x%02X failed: %d",
                     (unsigned)_spiError.reg, _spiError.code);
        } else {
            ESP_LOGE(_tag, "SPI write reg=0x%02X value=0x%02X failed: %d",
                     (unsigned)_spiError.reg, (unsigned)_spiError.value, _spiError.code);
        }
    }

    if (result != 0) {
        ESP_LOGE(_tag, "POCSAG TX failed for RIC=%lu", (unsigned long)ric);
        return -1;
    }
    ESP_LOGI(_tag, "POCSAG TX complete: RIC=%lu batches=%u codewords=%u",
             (unsigned long)ric, (unsigned)encoded.batchCount, (unsigned)streamLength);
    return 0;
}

int radioHandler::transmitCarrier(uint32_t durationMs) {
    if (durationMs == 0) return -1;
    esp_err_t busResult = spi_device_acquire_bus(_spi, portMAX_DELAY);
    if (busResult != ESP_OK) {
        ESP_LOGE(_tag, "Could not acquire SPI bus for carrier test: %d", busResult);
        return -1;
    }

    const uint32_t baseFrf = (uint32_t)((double)_frequency * 1000000.0 / SX1278_FSTEP);
    int result = stopRx();
    if (configureTxPa() != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVMSB, 0x00) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVLSB, 0x00) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG1,
                       SX1278_PACKET_FIXED_LEN | SX1278_CRC_OFF | SX1278_ADDR_FILT_OFF) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_CONTINUOUS) != 0) result = -1;
    if (writeFrequencyRaw(baseFrf) != 0) result = -1;

    uint8_t mode = 0xFF;
    uint8_t irqFlags = 0xFF;
    if (result == 0) {
        if (writeRegStatus(SX1278_REG_OPMODE,
                           SX1278_OPMODE_FSK_LF | SX1278_MODE_TX) != 0) {
            result = -1;
        } else if (waitForMode(SX1278_MODE_TX, &mode, &irqFlags) != 0) {
            ESP_LOGE(_tag, "Could not verify carrier TX mode (opmode=0x%02X irq1=0x%02X)",
                     (unsigned)mode, (unsigned)irqFlags);
            result = -1;
        }
    }

    if (result == 0) {
        ESP_LOGI(_tag,
                 "CW TX active for %lu ms: freq=%.4f MHz opmode=0x%02X pa=0x%02X padac=0x%02X ocp=0x%02X pllhop=0x%02X frf=0x%02X%02X%02X fdev=0x%02X%02X",
                 (unsigned long)durationMs, _frequency,
                 readReg(SX1278_REG_OPMODE), readReg(SX1278_REG_PACONFIG),
                 readReg(SX1278_REG_PADAC), readReg(SX1278_REG_OCP),
                 readReg(SX1278_REG_PLLHOP),
                 readReg(SX1278_REG_FRFMSB), readReg(SX1278_REG_FRFMID),
                 readReg(SX1278_REG_FRFLSB), readReg(SX1278_REG_FDEVMSB),
                 readReg(SX1278_REG_FDEVLSB));
        vTaskDelay(pdMS_TO_TICKS(durationMs));
    }

    if (enterStandby() != 0) result = -1;
    if (writeRegStatus(SX1278_REG_PACKETCONFIG2, SX1278_PACKET_MODE_FSK) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVMSB, (uint8_t)(POCSAG_FDEV_REG >> 8)) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FDEVLSB, (uint8_t)POCSAG_FDEV_REG) != 0) result = -1;
    if (writeRegStatus(SX1278_REG_FIFOTHRESH, 0x00) != 0) result = -1;
    if (writeFrequencyRaw(baseFrf) != 0) result = -1;
    spi_device_release_bus(_spi);

    if (result != 0) {
        ESP_LOGE(_tag, "Carrier test failed");
        return -1;
    }
    ESP_LOGI(_tag, "Carrier test complete");
    return 0;
}

// ============================================================
// IRQ handler (ISR context - minimal work only)
// ============================================================

void IRAM_ATTR radioHandler::dio0IsrHandler(void *arg) {
    radioHandler *self = (radioHandler *)arg;
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR(self->_irqSemaphore, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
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

void radioHandler::processCodeword(uint32_t cw, int codewordIndex) {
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
        if (_msgActive) flushMessage();

        uint8_t frame = (codewordIndex >> 1) & 0x07;
        _currentAddress = (((decoded >> 13) & 0x3FFFF) << 3) | frame;
        _msgActive  = true;
        _msgLen     = 0;
        _bitBuffer  = 0;
        _bitCount   = 0;
        memset(_msgBuffer, 0, sizeof(_msgBuffer));

        if (_verboseMode == RADIO_VERBOSE_RIC) {
            ESP_LOGI(_tag, "RIC %lu", (unsigned long)_currentAddress);
        } else if (_verboseMode == RADIO_VERBOSE_MESSAGE) {
            ESP_LOGI(_tag, "Addr RIC=%lu func=%d frame=%d cw=0x%08X",
                     (unsigned long)_currentAddress, (int)((decoded >> 11) & 3),
                     (int)frame, (unsigned)cw);
        }
    } else {
        if (!_msgActive) return;

        uint32_t msgData = (decoded >> 11) & 0xFFFFF;

        _bitBuffer = (_bitBuffer << 20) | msgData;
        _bitCount += 20;

        while (_bitCount >= 7) {
            int shift = _bitCount - 7;
            uint8_t packed = (uint8_t)((_bitBuffer >> shift) & 0x7F);
            char c = (char)reverse7Bits(packed);
            _bitCount -= 7;
            if (_bitCount > 0) {
                _bitBuffer &= (1ULL << _bitCount) - 1;
            } else {
                _bitBuffer = 0;
            }

            if (c == 0x04) {
                flushMessage();
                return;
            }
            if ((c >= 0x20 || c == 0x0D || c == 0x0A) &&
                _msgLen < sizeof(_msgBuffer) - 1) {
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

        if (_verboseMode == RADIO_VERBOSE_RIC) {
            ESP_LOGI(_tag, "MSG RIC=%lu len=%u", (unsigned long)_currentAddress, _msgLen);
        } else if (_verboseMode == RADIO_VERBOSE_MESSAGE) {
            ESP_LOGI(_tag, "MSG RIC=%lu len=%u: %s",
                     (unsigned long)_currentAddress, _msgLen, _msgBuffer);
        }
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

    // Read IRQ flags to confirm PayloadReady
    uint8_t irqFlags2 = readReg(SX1278_REG_IRQFLAGS2);

    if (irqFlags2 & SX1278_IRQ2_FIFOOVERRUN) {
        ESP_LOGW(_tag, "FIFO overrun, dropping partial message and restarting RX");
        _msgActive = false;
        _msgLen = 0;
        _bitBuffer = 0;
        _bitCount = 0;
        readReg(SX1278_REG_IRQFLAGS1);
        readReg(SX1278_REG_IRQFLAGS2);
        startRx();
        return;
    }

    if (irqFlags2 & SX1278_IRQ2_PAYLOADREADY) {
        // Read RSSI
        uint8_t rssiRaw = readReg(SX1278_REG_RSSIVALUE);
        _lastRSSI = -(int)(rssiRaw / 2);

        // Read the 64-byte FIFO (one POCSAG batch)
        uint8_t fifoData[POCSAG_BATCH_BYTES];
        readFifo(fifoData, POCSAG_BATCH_BYTES);

        ESP_LOGI(_tag, "Batch received, RSSI=%d", _lastRSSI);

        // Process 16 codewords
        for (int i = 0; i < POCSAG_CODEWORDS_PER_BATCH; i++) {
            uint32_t cw = ((uint32_t)fifoData[i * 4] << 24) |
                          ((uint32_t)fifoData[i * 4 + 1] << 16) |
                          ((uint32_t)fifoData[i * 4 + 2] << 8) |
                          ((uint32_t)fifoData[i * 4 + 3]);
            processCodeword(~cw, i);
        }

        readReg(SX1278_REG_IRQFLAGS1);
        readReg(SX1278_REG_IRQFLAGS2);
    } else {
        // Spurious interrupt or other flag - clear and continue
        readReg(SX1278_REG_IRQFLAGS1);
        readReg(SX1278_REG_IRQFLAGS2);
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
    return _lastRSSI;
}

#endif // SX1278
