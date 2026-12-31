#include "radioHandoff.h"

#include <string.h>

void radioHandoffInit(RadioHandoffState *state, RadioHandoffMode mode,
                      uint32_t timeoutSec, uint32_t nowMs) {
    if (state == nullptr) return;

    switch (mode) {
        case RADIO_HANDOFF_AUTO:
        case RADIO_HANDOFF_WIFI_RF:
        case RADIO_HANDOFF_WIFI_ONLY:
        case RADIO_HANDOFF_RF_ONLY:
            break;
        default:
            mode = RADIO_HANDOFF_RF_ONLY;
            break;
    }

    state->mode = mode;
    state->timeoutSec = radioHandoffSanitizeTimeout(timeoutSec);
    state->lastRfActivityMs = nowMs;
}

void radioHandoffNoteRfActivity(RadioHandoffState *state, uint32_t nowMs) {
    if (state == nullptr) return;
    state->lastRfActivityMs = nowMs;
}

bool radioHandoffWifiRequested(const RadioHandoffState *state, uint32_t nowMs) {
    if (state == nullptr) return false;

    switch (state->mode) {
        case RADIO_HANDOFF_AUTO: {
            const uint32_t elapsedMs =
                static_cast<uint32_t>(nowMs - state->lastRfActivityMs);
            const uint32_t timeoutMs = state->timeoutSec * 1000u;
            return elapsedMs >= timeoutMs;
        }
        case RADIO_HANDOFF_WIFI_RF:
        case RADIO_HANDOFF_WIFI_ONLY:
            return true;
        case RADIO_HANDOFF_RF_ONLY:
        default:
            return false;
    }
}

bool radioHandoffRfRequested(RadioHandoffMode mode) {
    return mode != RADIO_HANDOFF_WIFI_ONLY;
}

const char *radioHandoffModeName(RadioHandoffMode mode) {
    switch (mode) {
        case RADIO_HANDOFF_AUTO:
            return "auto";
        case RADIO_HANDOFF_WIFI_RF:
            return "wifi_rf";
        case RADIO_HANDOFF_WIFI_ONLY:
            return "wifi_only";
        case RADIO_HANDOFF_RF_ONLY:
        default:
            return "rf_only";
    }
}

bool radioHandoffParseMode(const char *name, RadioHandoffMode *mode) {
    if (name == nullptr || mode == nullptr) return false;

    if (strcmp(name, "auto") == 0) {
        *mode = RADIO_HANDOFF_AUTO;
    } else if (strcmp(name, "wifi_rf") == 0) {
        *mode = RADIO_HANDOFF_WIFI_RF;
    } else if (strcmp(name, "wifi_only") == 0) {
        *mode = RADIO_HANDOFF_WIFI_ONLY;
    } else if (strcmp(name, "rf_only") == 0) {
        *mode = RADIO_HANDOFF_RF_ONLY;
    } else {
        return false;
    }
    return true;
}

uint32_t radioHandoffSanitizeTimeout(uint32_t timeoutSec) {
    if (timeoutSec < RADIO_HANDOFF_MIN_TIMEOUT_SEC) {
        return RADIO_HANDOFF_MIN_TIMEOUT_SEC;
    }
    if (timeoutSec > RADIO_HANDOFF_MAX_TIMEOUT_SEC) {
        return RADIO_HANDOFF_MAX_TIMEOUT_SEC;
    }
    return timeoutSec;
}
