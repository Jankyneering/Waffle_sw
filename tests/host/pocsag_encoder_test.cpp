#include "pocsagEncoder.h"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::cerr << "CHECK failed at line " << __LINE__ << ": "          \
                      << #condition << std::endl;                               \
            return false;                                                       \
        }                                                                       \
    } while (0)

static uint32_t referenceEncode(uint32_t data) {
    data &= 0x1FFFFFUL;
    uint64_t remainder = static_cast<uint64_t>(data) << 10;
    for (int bit = 31; bit >= 10; bit--) {
        if ((remainder & (1ULL << bit)) != 0) {
            remainder ^= static_cast<uint64_t>(0x769UL) << (bit - 10);
        }
    }
    uint32_t codeword = (data << 11) | ((remainder & 0x3FFUL) << 1);
    uint32_t parity = 0;
    for (int bit = 0; bit < 32; bit++) parity ^= (codeword >> bit) & 1UL;
    if (parity != 0) codeword |= 1;
    return codeword;
}

static std::string referenceNormalized(const std::string &input) {
    std::string output;
    for (size_t i = 0; i < input.size(); i++) {
        unsigned char c = static_cast<unsigned char>(input[i]);
        if (c == '\r') {
            c = '\n';
            if (i + 1 < input.size() && input[i + 1] == '\n') i++;
        }
        output.push_back(static_cast<char>(c));
    }
    return output;
}

static bool checkMessage(uint32_t ric, const std::string &input) {
    PocsagTxMessage message;
    std::memset(&message, 0xA5, sizeof(message));
    CHECK(pocsagEncodeMessage(ric, input.data(), input.size(), &message));

    const std::string normalized = referenceNormalized(input);
    const size_t blockCount = (normalized.size() * 7 + 19) / 20;
    const size_t framePosition = 2 * (ric & 7);
    const size_t requiredCodewords = framePosition + 1 + blockCount + 1;
    const size_t expectedBatches =
        (requiredCodewords + POCSAG_TX_CODEWORDS_PER_BATCH - 1) /
        POCSAG_TX_CODEWORDS_PER_BATCH;
    CHECK(message.batchCount == expectedBatches);
    CHECK(message.batchCount <= POCSAG_TX_MAX_BATCHES);

    uint32_t stream[POCSAG_TX_MAX_STREAM_CODEWORDS + 2];
    std::fill(stream, stream + POCSAG_TX_MAX_STREAM_CODEWORDS + 2, 0xDEADBEEFUL);
    const size_t streamLength =
        pocsagSerializeMessage(&message, stream, POCSAG_TX_MAX_STREAM_CODEWORDS);
    const size_t expectedLength =
        POCSAG_TX_PREAMBLE_CODEWORDS +
        message.batchCount * (POCSAG_TX_CODEWORDS_PER_BATCH + 1);
    CHECK(streamLength == expectedLength);
    CHECK(stream[POCSAG_TX_MAX_STREAM_CODEWORDS] == 0xDEADBEEFUL);
    CHECK(stream[POCSAG_TX_MAX_STREAM_CODEWORDS + 1] == 0xDEADBEEFUL);

    for (size_t i = 0; i < POCSAG_TX_PREAMBLE_CODEWORDS; i++) {
        CHECK(stream[i] == POCSAG_TX_PREAMBLE_CODEWORD);
    }

    std::vector<uint32_t> words;
    for (size_t batch = 0; batch < message.batchCount; batch++) {
        const size_t offset = POCSAG_TX_PREAMBLE_CODEWORDS +
                              batch * (POCSAG_TX_CODEWORDS_PER_BATCH + 1);
        CHECK(stream[offset] == POCSAG_TX_SYNC_CODEWORD);
        for (size_t index = 0; index < POCSAG_TX_CODEWORDS_PER_BATCH; index++) {
            words.push_back(stream[offset + 1 + index]);
        }
    }
    CHECK(words.size() == message.batchCount * POCSAG_TX_CODEWORDS_PER_BATCH);

    const uint32_t expectedAddress =
        referenceEncode(((ric >> 3) << 2) | 3UL);
    CHECK(words[framePosition] == expectedAddress);

    std::vector<uint8_t> bits;
    for (size_t position = 0; position < words.size(); position++) {
        if (position >= framePosition + 1 &&
            position < framePosition + 1 + blockCount) {
            const uint32_t codeword = words[position];
            CHECK((codeword & 0x80000000UL) != 0);
            const uint32_t data = (codeword >> 11) & 0xFFFFFUL;
            CHECK(codeword == referenceEncode(0x100000UL | data));
            for (int bit = 19; bit >= 0; bit--) {
                bits.push_back((data >> bit) & 1UL);
            }
        } else if (position != framePosition) {
            CHECK(words[position] == POCSAG_TX_IDLE_CODEWORD);
        }
    }
    CHECK(bits.size() == blockCount * 20);

    for (size_t i = 0; i < normalized.size(); i++) {
        uint32_t packed = 0;
        for (size_t bit = 0; bit < 7; bit++) {
            packed = (packed << 1) | bits[i * 7 + bit];
        }
        const char decoded = static_cast<char>(pocsagReverse7Bits(packed));
        CHECK(decoded == normalized[i]);
    }
    for (size_t i = normalized.size() * 7; i < bits.size(); i++) {
        CHECK(bits[i] == 0);
    }
    CHECK(words[framePosition + 1 + blockCount] == POCSAG_TX_IDLE_CODEWORD);
    return true;
}

static bool testCodewords() {
    for (uint32_t value = 0; value < 128; value++) {
        uint8_t expected = 0;
        for (int bit = 0; bit < 7; bit++) {
            expected |= ((value >> bit) & 1) << (6 - bit);
        }
        CHECK(pocsagReverse7Bits(value) == expected);
        CHECK(pocsagReverse7Bits(expected) == value);
    }

    CHECK(pocsagEncodeCodeword(0) == 0);
    CHECK(pocsagEncodeCodeword((POCSAG_TX_SYNC_CODEWORD >> 11) & 0x1FFFFFUL) ==
          POCSAG_TX_SYNC_CODEWORD);
    CHECK(pocsagEncodeCodeword((POCSAG_TX_IDLE_CODEWORD >> 11) & 0x1FFFFFUL) ==
          POCSAG_TX_IDLE_CODEWORD);

    std::mt19937 random(0x504F4353);
    for (size_t i = 0; i < 20000; i++) {
        const uint32_t data = random() & 0x1FFFFFUL;
        CHECK(pocsagEncodeCodeword(data) == referenceEncode(data));
    }
    return true;
}

static bool testValidation() {
    PocsagTxMessage message;
    const char text[] = "A";
    CHECK(!pocsagEncodeMessage(0, text, 1, &message));
    CHECK(!pocsagEncodeMessage(POCSAG_TX_MAX_RIC + 1, text, 1, &message));
    CHECK(!pocsagEncodeMessage(1, text, 0, &message));
    CHECK(!pocsagEncodeMessage(1, NULL, 1, &message));
    CHECK(!pocsagEncodeMessage(1, text, 1, NULL));

    const std::string tooLong(POCSAG_TX_MAX_TEXT_LENGTH + 1, 'X');
    CHECK(!pocsagEncodeMessage(1, tooLong.data(), tooLong.size(), &message));
    const std::string control("A\nB", 3);
    CHECK(pocsagEncodeMessage(1, control.data(), control.size(), &message));
    const std::string embeddedNull("A\0B", 3);
    CHECK(!pocsagEncodeMessage(1, embeddedNull.data(), embeddedNull.size(), &message));
    const std::string nonAscii("A\x80" "B", 3);
    CHECK(!pocsagEncodeMessage(1, nonAscii.data(), nonAscii.size(), &message));
    return true;
}

static bool testMessages() {
    const size_t lengths[] = {1, 2, 3, 19, 20, 21, 79, 80};
    for (uint32_t frame = 0; frame < 8; frame++) {
        const uint32_t ric = frame == 0 ? 8 : frame;
        for (size_t length : lengths) {
            std::string text(length, ' ');
            for (size_t i = 0; i < length; i++) {
                text[i] = static_cast<char>(0x20 + ((i * 17 + frame) % 95));
            }
            CHECK(checkMessage(ric, text));
        }
    }
    CHECK(checkMessage(1, std::string("A\r\nB\rC\n")));
    CHECK(checkMessage(POCSAG_TX_MAX_RIC, std::string(80, 'Z')));

    std::mt19937 random(0x4E544659);
    for (size_t test = 0; test < 250; test++) {
        const uint32_t ric = 1 + (random() % POCSAG_TX_MAX_RIC);
        const size_t length = 1 + (random() % POCSAG_TX_MAX_TEXT_LENGTH);
        std::string text(length, ' ');
        for (size_t i = 0; i < length; i++) {
            text[i] = static_cast<char>(0x20 + (random() % 95));
        }
        CHECK(checkMessage(ric, text));
    }
    return true;
}

static bool testSerializationValidation() {
    PocsagTxMessage message;
    CHECK(pocsagEncodeMessage(1, "A", 1, &message));
    uint32_t output[POCSAG_TX_MAX_STREAM_CODEWORDS];
    const size_t required = POCSAG_TX_PREAMBLE_CODEWORDS +
                            message.batchCount * (POCSAG_TX_CODEWORDS_PER_BATCH + 1);
    CHECK(pocsagSerializeMessage(&message, output, required - 1) == 0);
    CHECK(pocsagSerializeMessage(&message, output, required) == required);
    CHECK(pocsagSerializeMessage(NULL, output, required) == 0);
    CHECK(pocsagSerializeMessage(&message, NULL, required) == 0);

    PocsagTxMessage invalid = message;
    invalid.batchCount = 0;
    CHECK(pocsagSerializeMessage(&invalid, output, required) == 0);
    invalid = message;
    invalid.batchCount = POCSAG_TX_MAX_BATCHES + 1;
    CHECK(pocsagSerializeMessage(&invalid, output, required) == 0);
    return true;
}

static bool testBitTiming() {
    const uint32_t expectedOffsets[] = {0, 833, 1666, 2500, 3333};
    for (size_t i = 0; i < sizeof(expectedOffsets) / sizeof(expectedOffsets[0]); i++) {
        CHECK(pocsagTxBitOffsetUs(i) == expectedOffsets[i]);
    }

    const uint32_t maximumBitIndex = POCSAG_TX_MAX_STREAM_CODEWORDS * 32;
    CHECK(maximumBitIndex == 2752);
    CHECK(pocsagTxBitOffsetUs(maximumBitIndex) == 2293333);

    uint32_t previousOffset = 0;
    for (uint32_t bitIndex = 0; bitIndex <= maximumBitIndex; bitIndex++) {
        const uint32_t offset = pocsagTxBitOffsetUs(bitIndex);
        CHECK(offset >= previousOffset);
        const uint64_t exactScaledUs = (uint64_t)bitIndex * 1000000ULL;
        const uint64_t roundedScaledUs = (uint64_t)offset * POCSAG_TX_BITRATE;
        CHECK(exactScaledUs >= roundedScaledUs);
        CHECK(exactScaledUs - roundedScaledUs < POCSAG_TX_BITRATE);
        previousOffset = offset;
    }
    return true;
}

static bool testStandbyTimingRetry() {
    PocsagTxStandbyTiming timing;
    pocsagTxStandbyTimingInit(&timing, false);
    CHECK(pocsagTxStandbyTimingCheck(&timing, 10000, 0, 50));
    CHECK(!timing.pending);

    // A successful standby write followed by a failed readback latches the
    // original on-time result; a later retry must not turn it into a failure.
    pocsagTxStandbyTimingInit(&timing, true);
    CHECK(pocsagTxStandbyTimingCheck(&timing, 1050, 1000, 50));
    CHECK(!timing.pending);
    CHECK(pocsagTxStandbyTimingCheck(&timing, 5000, 1000, 50));
    CHECK(timing.ok);

    // A late first write remains a failure even if a later retry is on time.
    pocsagTxStandbyTimingInit(&timing, true);
    CHECK(!pocsagTxStandbyTimingCheck(&timing, 1051, 1000, 50));
    CHECK(!pocsagTxStandbyTimingCheck(&timing, 1000, 1000, 50));
    CHECK(!timing.ok);

    // No check means the first write failed. A later successful write is
    // checked against the original RF deadline rather than being excused.
    pocsagTxStandbyTimingInit(&timing, true);
    CHECK(timing.pending);
    CHECK(!pocsagTxStandbyTimingCheck(&timing, 5000, 1000, 50));
    CHECK(!timing.ok);
    CHECK(!pocsagTxStandbyTimingCheck(NULL, 1000, 1000, 50));
    return true;
}

int main() {
    if (!testCodewords() || !testValidation() || !testMessages() ||
        !testSerializationValidation() || !testBitTiming() || !testStandbyTimingRetry()) {
        return 1;
    }
    std::cout << "pocsag_encoder_test: all tests passed (20,000 codewords; "
                 "250 randomized messages plus boundaries; exact bit timing; "
                 "standby retry timing)"
              << std::endl;
    return 0;
}
