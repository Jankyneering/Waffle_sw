/*
 * radioHandler.h
 *
 * Lightweight POCSAG receiver driver for SX1262 and SX1278.
 * Self-contained: no RadioLib dependency.
 *
 * Select the chip via build flag: -D SX1262 or -D SX1278
 *
 * Both drivers share the same public API. The SX1262 uses a
 * command-based SPI interface with GFSK modulation; the SX1278
 * uses direct register access with FSK packet mode. Both perform
 * hardware sync-word detection on the POCSAG batch sync codeword
 * (0x7CD215D8) and decode BCH(32,21) codewords in software.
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

#if !defined(SX1262) && !defined(SX1278)
#error "Define either SX1262 or SX1278 in build flags"
#endif

// === Shared POCSAG constants ===
#define POCSAG_BATCH_SYNC          0x7CD215D8
#define POCSAG_IDLE_CODEWORD       0x7A89C197
#define POCSAG_CODEWORDS_PER_BATCH 16
#define POCSAG_BATCH_BYTES         (POCSAG_CODEWORDS_PER_BATCH * 4) // 64

// Decoded message queue item
typedef struct {
    uint32_t address;
    int rssi;
    uint16_t length;
    char text[256];
} pocsagMessage_t;

class radioHandler {
public:
#ifdef SX1262
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio1, int pin_busy, int pin_rst);
#else // SX1278
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio0, int pin_rst);
#endif

    // Initialize radio for POCSAG at the given frequency (MHz).
    // Returns 0 on success, -1 on failure.
    int begin(float frequencyMHz, const char *tag = "RADIO",
              esp_log_level_t level = ESP_LOG_INFO);

    // Enter continuous RX mode.
    int startRx();

    // Poll radio hardware and process any pending FIFO data.
    // Returns number of decoded messages waiting.
    int available();

    // Read a decoded message. Returns length, or -1 if none available.
    int readMessage(uint8_t *buffer, size_t maxLen, int *addr);

    // Last measured RSSI in dBm.
    int getRSSI();

private:
    // --- Hardware pins (shared) ---
    int _pin_sck, _pin_miso, _pin_mosi, _pin_cs, _pin_rst;
#ifdef SX1262
    int _pin_dio1, _pin_busy;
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
    uint64_t _bitBuffer;
    int _bitCount;

#ifdef SX1262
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
#else
    // --- SX1278: direct register access ---
    void writeReg(uint8_t addr, uint8_t value);
    uint8_t readReg(uint8_t addr);
    void writeRegs(uint8_t addr, const uint8_t *data, size_t len);
    void readRegs(uint8_t addr, uint8_t *data, size_t len);
    void readFifo(uint8_t *data, size_t len);
    int configFSK();
    int setSyncWord(uint32_t syncWord);
    static void IRAM_ATTR dio0IsrHandler(void *arg);
#endif

    // --- Shared methods ---
    int reset();
    int setFrequency(float mhz);
    void processRadio();
    void processCodeword(uint32_t cw);
    uint32_t bchDecode(uint32_t cw, bool *ok);
    void flushMessage();
};

#endif // RADIOHANDLER_H
