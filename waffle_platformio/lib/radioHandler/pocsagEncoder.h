#ifndef POCSAG_ENCODER_H
#define POCSAG_ENCODER_H

#include <stddef.h>
#include <stdint.h>

#define POCSAG_TX_MAX_RIC 2097151UL
#define POCSAG_TX_BITRATE 1200UL
#define POCSAG_TX_MAX_TEXT_LENGTH 80
#define POCSAG_TX_CODEWORDS_PER_BATCH 16
#define POCSAG_TX_MAX_BATCHES 4
#define POCSAG_TX_PREAMBLE_CODEWORDS 18
#define POCSAG_TX_PREAMBLE_CODEWORD 0xAAAAAAAAUL
#define POCSAG_TX_SYNC_CODEWORD 0x7CD215D8UL
#define POCSAG_TX_IDLE_CODEWORD 0x7A89C197UL
#define POCSAG_TX_MAX_STREAM_CODEWORDS \
    (POCSAG_TX_PREAMBLE_CODEWORDS + POCSAG_TX_MAX_BATCHES * (POCSAG_TX_CODEWORDS_PER_BATCH + 1))

typedef struct {
    uint32_t batches[POCSAG_TX_MAX_BATCHES][POCSAG_TX_CODEWORDS_PER_BATCH];
    size_t batchCount;
} PocsagTxMessage;

typedef struct {
    bool pending;
    bool ok;
} PocsagTxStandbyTiming;

uint8_t pocsagReverse7Bits(uint8_t value);
uint32_t pocsagTxBitOffsetUs(uint32_t bitIndex);
void pocsagTxStandbyTimingInit(PocsagTxStandbyTiming *timing, bool checkDeadline);
bool pocsagTxStandbyTimingCheck(PocsagTxStandbyTiming *timing, int64_t writeStartedUs,
                                int64_t finalDeadlineUs, int64_t toleranceUs);
uint32_t pocsagEncodeCodeword(uint32_t data);
bool pocsagEncodeMessage(uint32_t ric, const char *text, size_t length, PocsagTxMessage *output);
size_t pocsagSerializeMessage(const PocsagTxMessage *message, uint32_t *output, size_t capacity);

#endif
