/*
 * radioHandler.h
 *
 * Lightweight POCSAG receiver driver for SX1262 and SX1278.
 * Self-contained: no RadioLib dependency.
 *
 * Select the driver via build flag:
 *   -D SX1278        → SX1278 FSK packet mode (FIFO + DIO0 PayloadReady)
 *   -D SX1278_DIRECT → SX1278 FSK direct mode (DIO1 clock + DIO2 data, SW decoder)
 *   -D SX1262        → SX1262 GFSK packet mode (command-based SPI + DIO1)
 *
 * All drivers share the same public API. Direct mode gives the lowest
 * packet drops for POCSAG because the raw demodulated bitstream is
 * sampled on every clock edge — no packet framing overhead.
 */

#ifndef RADIOHANDLER_H
#define RADIOHANDLER_H

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <stdint.h>

#if !defined(SX1262) && !defined(SX1278) && !defined(SX1278_DIRECT)
#error "Define SX1262, SX1278, or SX1278_DIRECT in build flags"
#endif

// === Shared POCSAG constants ===
#define POCSAG_BATCH_SYNC          0x7CD215D8
#define POCSAG_BATCH_SYNC_INVERTED (~(uint32_t)POCSAG_BATCH_SYNC)
#define POCSAG_IDLE_CODEWORD       0x7A89C197
#define POCSAG_CODEWORDS_PER_BATCH 16
#define POCSAG_BATCH_BYTES         (POCSAG_CODEWORDS_PER_BATCH * 4) // 64

typedef enum {
    RADIO_VERBOSE_OFF = 0,
    RADIO_VERBOSE_RIC = 1,
    RADIO_VERBOSE_MESSAGE = 2,
} RadioVerboseMode;

// Direct mode: bit buffer size (must be power of 2)
#define DIRECT_BITBUF_SIZE  512  // bits (64 bytes)
#define DIRECT_BITBUF_MASK  (DIRECT_BITBUF_SIZE - 1)

// Decoded message queue item
typedef struct {
    uint32_t address;
    int rssi;
    uint16_t length;
    char text[256];
} pocsagMessage_t;

class radioHandler {
public:
#if defined(SX1262)
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio1, int pin_busy, int pin_rst);
#elif defined(SX1278_DIRECT)
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio1_clk, int pin_dio2_data, int pin_rst);
#else // SX1278 packet mode
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio0, int pin_rst);
#endif

    // Initialize radio for POCSAG at the given frequency (MHz).
    // Returns 0 on success, -1 on failure.
    int begin(float frequencyMHz, const char *tag = "RADIO",
              esp_log_level_t level = ESP_LOG_INFO);

    // Enter continuous RX mode.
    int startRx();

    // Retune subsequent RX and TX operations to the given frequency (MHz).
    int setFrequency(float mhz);

#if defined(SX1278)
    int stopRx();
    int transmitMessage(uint32_t ric, const char *text, size_t length);
    int transmitCarrier(uint32_t durationMs);
#endif

    // Poll radio hardware and process any pending data.
    // Returns number of decoded messages waiting.
    int available();

    // Read a decoded message. Returns length, or -1 if none available.
    int readMessage(uint8_t *buffer, size_t maxLen, int *addr);

    // Last measured RSSI in dBm.
    int getRSSI();

    void setVerboseMode(int mode) {
        if (mode < RADIO_VERBOSE_OFF || mode > RADIO_VERBOSE_MESSAGE) {
            mode = RADIO_VERBOSE_RIC;
        }
        _verboseMode = mode;
    }

private:
    // --- Hardware pins (shared) ---
    int _pin_sck, _pin_miso, _pin_mosi, _pin_cs, _pin_rst;
#if defined(SX1262)
    int _pin_dio1, _pin_busy;
#elif defined(SX1278_DIRECT)
    int _pin_dio1_clk, _pin_dio2_data;
#else
    int _pin_dio0;
#endif

    // --- SPI ---
    spi_device_handle_t _spi;
    SemaphoreHandle_t _spiMutex;
    SemaphoreHandle_t _irqSemaphore;

    // --- State ---
    const char *_tag;
    float _frequency;
    volatile bool _rxActive;
    volatile int _lastRSSI;

    // --- Message queue ---
    QueueHandle_t _msgQueue;

    // --- POCSAG decoder state (shared) ---
    uint32_t _currentAddress;
    char _msgBuffer[256];
    uint16_t _msgLen;
    bool _msgActive;
    int _msgPriority;
    int _verboseMode = RADIO_VERBOSE_RIC;
    uint64_t _bitBuffer;
    int _bitCount;

#if defined(SX1262)
    // --- SX1262: command-based SPI ---
    void waitBusy();
    void writeCommand(uint8_t cmd, const uint8_t *data, size_t len);
    void readCommand(uint8_t cmd, uint8_t *data, size_t len);
    void writeRegister(uint16_t addr, uint8_t value);
    uint8_t readRegister(uint16_t addr);
    void writeRegisters(uint16_t addr, const uint8_t *data, size_t len);
    int configGFSK();
    int setSyncWord(uint32_t syncWord);
    uint16_t getIrqStatus();
    void clearIrqStatus();
    int readFifo(uint8_t *buffer, size_t maxLen);
    static void IRAM_ATTR dio1IsrHandler(void *arg);

#elif defined(SX1278_DIRECT)
    // --- SX1278 direct mode: continuous FSK, SW bit recovery ---
    void writeReg(uint8_t addr, uint8_t value);
    uint8_t readReg(uint8_t addr);
    void writeRegs(uint8_t addr, const uint8_t *data, size_t len);
    int configDirectMode();

    // Bit-level circular buffer (written by ISR, read by task)
    volatile uint8_t _bitBuf[DIRECT_BITBUF_SIZE / 8];
    volatile uint16_t _bitWritePos;  // bit position (0 to DIRECT_BITBUF_SIZE-1)
    volatile uint16_t _bitReadPos;
    volatile uint32_t _bitsAvailable;

    // Direct-mode receiver state machine
    typedef enum {
        DIRECT_STATE_HUNT_PREAMBLE,
        DIRECT_STATE_HUNT_SYNC,
        DIRECT_STATE_READ_CODEWORDS,
    } directState_t;
    directState_t _directState;
    uint32_t _directShiftReg;
    int _directBitCount;
    int _directCodewordCount;
    bool _directInvert;
    uint8_t _directSyncCandidates;
    uint32_t _directCodewords[POCSAG_CODEWORDS_PER_BATCH];

    static void IRAM_ATTR dio1ClockIsr(void *arg);
    void processDirectBits();
    bool directFindSync();

#else
    // --- SX1278 packet mode: direct register access ---
    int writeRegStatus(uint8_t addr, uint8_t value);
    int readRegStatus(uint8_t addr, uint8_t *value);
    int waitForMode(uint8_t expectedMode, uint8_t *lastMode, uint8_t *lastIrqFlags);
    int enterStandby(int64_t *nextBitDeadlineUs = nullptr);
    void writeReg(uint8_t addr, uint8_t value);
    uint8_t readReg(uint8_t addr);
    void writeRegs(uint8_t addr, const uint8_t *data, size_t len);
    void readRegs(uint8_t addr, uint8_t *data, size_t len);
    void readFifo(uint8_t *data, size_t len);
    int configFSK();
    int setSyncWord(uint32_t syncWord);
    int writeFrequencyRaw(uint32_t frf);
    int configureTxPa();
    typedef struct {
        int64_t startUs;
        int64_t nextDeadlineUs;
        uint32_t bitIndex;
        bool errorPending;
        bool errorStartLate;
        uint32_t errorBit;
        int errorCodewordBit;
        int64_t errorOffsetUs;
    } PocsagTxTiming;
    typedef struct {
        bool pending;
        bool read;
        bool frequency;
        uint8_t reg;
        uint8_t value;
        uint32_t frf;
        int code;
    } PocsagSpiError;
    typedef struct {
        bool pending;
        bool timing;
        int64_t offsetUs;
        uint8_t mode;
        uint8_t irqFlags;
    } PocsagModeError;

    bool _deferTxErrors = false;
    PocsagSpiError _spiError = {};
    PocsagModeError _standbyError = {};
    PocsagModeError _txEntryError = {};

    int transmitCodeword(uint32_t codeword, uint32_t baseFrf, PocsagTxTiming *timing);
    static void IRAM_ATTR dio0IsrHandler(void *arg);
#endif

    // --- Shared methods ---
    int reset();
    void processRadio();
    void processCodeword(uint32_t cw, int codewordIndex);
    uint32_t bchDecode(uint32_t cw, bool *ok);
    void flushMessage();

    static uint8_t reverse7Bits(uint8_t value) {
        uint8_t reversed = 0;
        for (int i = 0; i < 7; i++) {
            reversed |= ((value >> i) & 1) << (6 - i);
        }
        return reversed;
    }
};

#endif // RADIOHANDLER_H
