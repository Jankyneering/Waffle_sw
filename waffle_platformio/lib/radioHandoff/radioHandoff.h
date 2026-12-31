#ifndef RADIO_HANDOFF_H
#define RADIO_HANDOFF_H

#include <stdint.h>

enum RadioHandoffMode : uint32_t {
    RADIO_HANDOFF_AUTO = 0,
    RADIO_HANDOFF_WIFI_RF,
    RADIO_HANDOFF_WIFI_ONLY,
    RADIO_HANDOFF_RF_ONLY,
};

struct RadioHandoffState {
    RadioHandoffMode mode;
    uint32_t timeoutSec;
    uint32_t lastRfActivityMs;
};

static const uint32_t RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC = 600;
static const uint32_t RADIO_HANDOFF_MIN_TIMEOUT_SEC = 30;
static const uint32_t RADIO_HANDOFF_MAX_TIMEOUT_SEC = 86400;

void radioHandoffInit(RadioHandoffState *state, RadioHandoffMode mode,
                      uint32_t timeoutSec, uint32_t nowMs);
void radioHandoffNoteRfActivity(RadioHandoffState *state, uint32_t nowMs);
bool radioHandoffWifiRequested(const RadioHandoffState *state, uint32_t nowMs);
bool radioHandoffRfRequested(RadioHandoffMode mode);
const char *radioHandoffModeName(RadioHandoffMode mode);
bool radioHandoffParseMode(const char *name, RadioHandoffMode *mode);
uint32_t radioHandoffSanitizeTimeout(uint32_t timeoutSec);

#endif
