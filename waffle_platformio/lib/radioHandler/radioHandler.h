/*
 * radioHandler.h
 *
 * Lightweight SX1262 driver for POCSAG reception.
 * Self-contained: no RadioLib dependency.
 *
 * Uses the SX1262 in GFSK mode with hardware sync-word detection
 * for the POCSAG batch sync codeword (0x7CD215D8). Each batch
 * (16 codewords = 64 bytes after sync) is read from the FIFO and
 * decoded in software: BCH(32,21) error correction, address and
 * message assembly with 7-bit ASCII unpacking.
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

// POCSAG constants
#define POCSAG_BATCH_SYNC       0x7CD215D8
#define POCSAG_IDLE_CODEWORD    0x7A89C197
#define POCSAG_CODEWORDS_PER_BATCH 16
#define POCSAG_BATCH_BYTES      (POCSAG_CODEWORDS_PER_BATCH * 4) // 64

// Decoded message queue item
typedef struct {
    uint32_t address;
    int rssi;
    uint16_t length;
    char text[256];
} pocsagMessage_t;

class radioHandler {
public:
    radioHandler(int pin_sck, int pin_miso, int pin_mosi, int pin_cs,
                 int pin_dio1, int pin_busy, int pin_rst);

    // Initialize SX1262 for POCSAG at the given frequency (MHz).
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
    // --- Hardware pins ---
    int _pin_sck, _pin_miso, _pin_mosi, _pin_cs;
    int _pin_dio1, _pin_busy, _pin_rst;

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

    // --- POCSAG decoder state ---
    uint32_t _currentAddress;
    char _msgBuffer[256];
    uint16_t _msgLen;
    bool _msgActive;
    int _msgPriority;
    uint64_t _bitBuffer;
    int _bitCount;

    // --- SX1262 low-level SPI ---
    void waitBusy();
    void writeCommand(uint8_t cmd, const uint8_t *data, size_t len);
    void readCommand(uint8_t cmd, uint8_t *data, size_t len);
    void writeRegister(uint16_t addr, uint8_t value);
    uint8_t readRegister(uint16_t addr);
    void writeRegisters(uint16_t addr, const uint8_t *data, size_t len);

    // --- SX1262 configuration ---
    int reset();
    int configGFSK();
    int setFrequency(float mhz);
    int setSyncWord(uint32_t syncWord);
    uint16_t getIrqStatus();
    void clearIrqStatus();

    // --- FIFO ---
    int readFifo(uint8_t *buffer, size_t maxLen);

    // --- IRQ ---
    static void IRAM_ATTR dio1IsrHandler(void *arg);

    // --- POCSAG decoding ---
    void processRadio();
    void processCodeword(uint32_t cw);
    uint32_t bchDecode(uint32_t cw, bool *ok);
    void flushMessage();
};

#endif // RADIOHANDLER_H
