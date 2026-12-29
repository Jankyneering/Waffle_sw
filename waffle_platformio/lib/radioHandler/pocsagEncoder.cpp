#include "pocsagEncoder.h"

#include <string.h>

#define POCSAG_BCH_GENERATOR 0x769UL
#define POCSAG_ADDRESS_FUNCTION_ALPHA 3UL

uint8_t pocsagReverse7Bits(uint8_t value) {
    uint8_t reversed = 0;
    for (int bit = 0; bit < 7; bit++) {
        reversed |= ((value >> bit) & 1) << (6 - bit);
    }
    return reversed;
}

uint32_t pocsagTxBitOffsetUs(uint32_t bitIndex) {
    return (uint32_t)(((uint64_t)bitIndex * 1000000ULL) / POCSAG_TX_BITRATE);
}

void pocsagTxStandbyTimingInit(PocsagTxStandbyTiming *timing, bool checkDeadline) {
    if (timing == NULL) return;
    timing->pending = checkDeadline;
    timing->ok = true;
}

bool pocsagTxStandbyTimingCheck(PocsagTxStandbyTiming *timing, int64_t writeStartedUs,
                                int64_t finalDeadlineUs, int64_t toleranceUs) {
    if (timing == NULL) return false;
    if (!timing->pending) return timing->ok;
    timing->pending = false;
    timing->ok = writeStartedUs <= finalDeadlineUs + toleranceUs;
    return timing->ok;
}

uint32_t pocsagEncodeCodeword(uint32_t data) {
    data &= 0x1FFFFFUL;
    uint32_t codeword = data << 11;
    uint32_t remainder = data << 10;
    for (int bit = 31; bit >= 10; bit--) {
        if ((remainder & (1UL << bit)) != 0) {
            remainder ^= POCSAG_BCH_GENERATOR << (bit - 10);
        }
    }
    codeword |= (remainder & 0x3FFUL) << 1;
    uint32_t parity = codeword;
    parity ^= parity >> 16;
    parity ^= parity >> 8;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    if ((parity & 1) != 0) codeword |= 1;
    return codeword;
}

static void setCodeword(PocsagTxMessage *output, size_t position, uint32_t codeword) {
    size_t batch = position / POCSAG_TX_CODEWORDS_PER_BATCH;
    size_t index = position % POCSAG_TX_CODEWORDS_PER_BATCH;
    output->batches[batch][index] = codeword;
}

bool pocsagEncodeMessage(uint32_t ric, const char *text, size_t length, PocsagTxMessage *output) {
    if (output == NULL || text == NULL || ric == 0 || ric > POCSAG_TX_MAX_RIC ||
        length == 0 || length > POCSAG_TX_MAX_TEXT_LENGTH) {
        return false;
    }

    char normalized[POCSAG_TX_MAX_TEXT_LENGTH + 1];
    size_t normalizedLength = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\r') {
            c = '\n';
            if (i + 1 < length && text[i + 1] == '\n') i++;
        }
        if (c != '\n' && (c < 0x20 || c > 0x7E)) return false;
        normalized[normalizedLength++] = (char)c;
    }
    if (normalizedLength == 0) return false;
    normalized[normalizedLength] = 0;

    uint8_t bits[POCSAG_TX_MAX_TEXT_LENGTH * 7];
    size_t bitCount = 0;
    for (size_t i = 0; i < normalizedLength; i++) {
        uint8_t reversed = pocsagReverse7Bits((uint8_t)normalized[i]);
        for (int bit = 6; bit >= 0; bit--) {
            bits[bitCount++] = (reversed >> bit) & 1;
        }
    }

    size_t blockCount = (bitCount + 19) / 20;
    size_t framePosition = 2 * (ric & 7);
    size_t requiredCodewords = framePosition + 1 + blockCount + 1;
    size_t batchCount = (requiredCodewords + POCSAG_TX_CODEWORDS_PER_BATCH - 1) /
                        POCSAG_TX_CODEWORDS_PER_BATCH;
    if (batchCount == 0 || batchCount > POCSAG_TX_MAX_BATCHES) return false;

    memset(output, 0, sizeof(*output));
    output->batchCount = batchCount;
    for (size_t batch = 0; batch < batchCount; batch++) {
        for (size_t index = 0; index < POCSAG_TX_CODEWORDS_PER_BATCH; index++) {
            output->batches[batch][index] = POCSAG_TX_IDLE_CODEWORD;
        }
    }

    uint32_t address = ((ric >> 3) << 2) | POCSAG_ADDRESS_FUNCTION_ALPHA;
    setCodeword(output, framePosition, pocsagEncodeCodeword(address));

    size_t bitPosition = 0;
    for (size_t block = 0; block < blockCount; block++) {
        uint32_t data = 0;
        for (size_t index = 0; index < 20; index++) {
            data <<= 1;
            if (bitPosition < bitCount) data |= bits[bitPosition];
            bitPosition++;
        }
        setCodeword(output, framePosition + 1 + block,
                    pocsagEncodeCodeword(0x100000UL | data));
    }
    return true;
}

size_t pocsagSerializeMessage(const PocsagTxMessage *message, uint32_t *output, size_t capacity) {
    if (message == NULL || output == NULL || message->batchCount == 0 ||
        message->batchCount > POCSAG_TX_MAX_BATCHES) {
        return 0;
    }
    size_t required = POCSAG_TX_PREAMBLE_CODEWORDS +
                      message->batchCount * (POCSAG_TX_CODEWORDS_PER_BATCH + 1);
    if (capacity < required) return 0;

    size_t position = 0;
    for (size_t i = 0; i < POCSAG_TX_PREAMBLE_CODEWORDS; i++) {
        output[position++] = POCSAG_TX_PREAMBLE_CODEWORD;
    }
    for (size_t batch = 0; batch < message->batchCount; batch++) {
        output[position++] = POCSAG_TX_SYNC_CODEWORD;
        for (size_t index = 0; index < POCSAG_TX_CODEWORDS_PER_BATCH; index++) {
            output[position++] = message->batches[batch][index];
        }
    }
    return position;
}
