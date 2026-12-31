#include "radioHandoff.h"

#include <cstring>
#include <iostream>

namespace {

int failures = 0;

void expect(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        failures++;
    }
}

void testBootGraceAndExactBoundary() {
    RadioHandoffState state = {};
    radioHandoffInit(&state, RADIO_HANDOFF_AUTO, 60, 1000);

    expect(state.mode == RADIO_HANDOFF_AUTO, "init preserves auto mode");
    expect(state.timeoutSec == 60, "init preserves an in-range timeout");
    expect(state.lastRfActivityMs == 1000, "init starts a fresh timeout");
    expect(!radioHandoffWifiRequested(&state, 1000),
           "auto mode has boot grace at startup");
    expect(!radioHandoffWifiRequested(&state, 60999),
           "auto mode waits until just before the timeout");
    expect(radioHandoffWifiRequested(&state, 61000),
           "auto mode requests WiFi at the exact timeout boundary");
    expect(radioHandoffWifiRequested(&state, 62000),
           "auto mode remains requested after the timeout");
}

void testRfActivityResetsTimeout() {
    RadioHandoffState state = {};
    radioHandoffInit(&state, RADIO_HANDOFF_AUTO, 30, 1000);
    radioHandoffNoteRfActivity(&state, 20000);

    expect(state.lastRfActivityMs == 20000, "RF activity resets the timestamp");
    expect(!radioHandoffWifiRequested(&state, 31000),
           "RF activity cancels the old timeout");
    expect(!radioHandoffWifiRequested(&state, 49999),
           "reset timeout has not elapsed one millisecond early");
    expect(radioHandoffWifiRequested(&state, 50000),
           "reset timeout elapses at its exact boundary");
}

void testExplicitModes() {
    struct Expectation {
        RadioHandoffMode mode;
        bool wifi;
        bool rf;
    };
    const Expectation expectations[] = {
        {RADIO_HANDOFF_WIFI_RF, true, true},
        {RADIO_HANDOFF_WIFI_ONLY, true, false},
        {RADIO_HANDOFF_RF_ONLY, false, true},
    };

    for (const Expectation &expectation : expectations) {
        RadioHandoffState state = {};
        radioHandoffInit(&state, expectation.mode, 30, 123);
        expect(state.mode == expectation.mode, "init preserves explicit mode");
        expect(radioHandoffWifiRequested(&state, 123) == expectation.wifi,
               "explicit mode has the correct immediate WiFi request");
        expect(radioHandoffWifiRequested(&state, 1000000) == expectation.wifi,
               "explicit WiFi request does not depend on timeout");
        expect(radioHandoffRfRequested(expectation.mode) == expectation.rf,
               "explicit mode has the correct RF request");
    }
    expect(radioHandoffRfRequested(RADIO_HANDOFF_AUTO),
           "auto mode requests RF");
}

void testTimerWrap() {
    RadioHandoffState state = {};
    const uint32_t start = 0xFFFFFFFFu - 14999u;
    radioHandoffInit(&state, RADIO_HANDOFF_AUTO, 30, start);

    expect(!radioHandoffWifiRequested(&state, start),
           "wrapped timer starts with a full grace period");
    expect(!radioHandoffWifiRequested(&state, 14999),
           "unsigned subtraction handles wrap before the boundary");
    expect(radioHandoffWifiRequested(&state, 15000),
           "unsigned subtraction handles wrap at the boundary");
}

void testInvalidModesAndPointers() {
    const RadioHandoffMode invalid = static_cast<RadioHandoffMode>(99);
    RadioHandoffState state = {};

    radioHandoffInit(nullptr, RADIO_HANDOFF_AUTO, 60, 0);
    radioHandoffNoteRfActivity(nullptr, 0);
    expect(!radioHandoffWifiRequested(nullptr, 0),
           "null state safely requests no WiFi");

    radioHandoffInit(&state, invalid, 60, 77);
    expect(state.mode == RADIO_HANDOFF_RF_ONLY,
           "init sanitizes an invalid mode to RF only");
    expect(state.lastRfActivityMs == 77,
           "invalid mode init still starts a fresh timeout");
    expect(!radioHandoffWifiRequested(&state, 100000),
           "sanitized invalid mode never requests WiFi");
    expect(radioHandoffRfRequested(state.mode),
           "sanitized invalid mode still requests RF");
    expect(std::strcmp(radioHandoffModeName(invalid), "rf_only") == 0,
           "invalid mode name falls back to rf_only");
    expect(radioHandoffRfRequested(invalid),
           "unknown mode fails safe by leaving RF enabled");

    state.mode = invalid;
    expect(!radioHandoffWifiRequested(&state, 100000),
           "corrupt state mode safely requests no WiFi");

    RadioHandoffMode parsed = RADIO_HANDOFF_WIFI_RF;
    expect(!radioHandoffParseMode(nullptr, &parsed),
           "null parse name is rejected");
    expect(parsed == RADIO_HANDOFF_WIFI_RF,
           "null parse name leaves output unchanged");
    expect(!radioHandoffParseMode("auto", nullptr),
           "null parse output is rejected");

    const char *invalidNames[] = {"", "AUTO", "wifi", "rf-only", " wifi_rf"};
    for (const char *name : invalidNames) {
        parsed = RADIO_HANDOFF_WIFI_RF;
        expect(!radioHandoffParseMode(name, &parsed),
               "invalid or non-canonical mode string is rejected");
        expect(parsed == RADIO_HANDOFF_WIFI_RF,
               "failed parse leaves output unchanged");
    }
}

void testTimeoutClamping() {
    expect(RADIO_HANDOFF_DEFAULT_TIMEOUT_SEC == 600,
           "default timeout constant is 600 seconds");
    expect(RADIO_HANDOFF_MIN_TIMEOUT_SEC == 30,
           "minimum timeout constant is 30 seconds");
    expect(RADIO_HANDOFF_MAX_TIMEOUT_SEC == 86400,
           "maximum timeout constant is 86400 seconds");
    expect(radioHandoffSanitizeTimeout(0) == RADIO_HANDOFF_MIN_TIMEOUT_SEC,
           "zero timeout clamps to minimum");
    expect(radioHandoffSanitizeTimeout(29) == RADIO_HANDOFF_MIN_TIMEOUT_SEC,
           "below-minimum timeout clamps to minimum");
    expect(radioHandoffSanitizeTimeout(30) == 30,
           "minimum timeout is preserved");
    expect(radioHandoffSanitizeTimeout(600) == 600,
           "ordinary timeout is preserved");
    expect(radioHandoffSanitizeTimeout(86400) == 86400,
           "maximum timeout is preserved");
    expect(radioHandoffSanitizeTimeout(86401) == RADIO_HANDOFF_MAX_TIMEOUT_SEC,
           "above-maximum timeout clamps to maximum");
    expect(radioHandoffSanitizeTimeout(0xFFFFFFFFu) ==
               RADIO_HANDOFF_MAX_TIMEOUT_SEC,
           "uint32 max timeout clamps without overflow");

    RadioHandoffState state = {};
    radioHandoffInit(&state, RADIO_HANDOFF_AUTO, 0, 10);
    expect(state.timeoutSec == RADIO_HANDOFF_MIN_TIMEOUT_SEC,
           "init clamps a low timeout");
    radioHandoffInit(&state, RADIO_HANDOFF_AUTO, 0xFFFFFFFFu, 10);
    expect(state.timeoutSec == RADIO_HANDOFF_MAX_TIMEOUT_SEC,
           "init clamps a high timeout");
}

void testStringRoundTrips() {
    const RadioHandoffMode modes[] = {
        RADIO_HANDOFF_AUTO,
        RADIO_HANDOFF_WIFI_RF,
        RADIO_HANDOFF_WIFI_ONLY,
        RADIO_HANDOFF_RF_ONLY,
    };
    const char *names[] = {"auto", "wifi_rf", "wifi_only", "rf_only"};

    for (size_t index = 0; index < sizeof(modes) / sizeof(modes[0]); index++) {
        expect(std::strcmp(radioHandoffModeName(modes[index]), names[index]) == 0,
               "mode name matches its canonical string");
        RadioHandoffMode parsed = static_cast<RadioHandoffMode>(99);
        expect(radioHandoffParseMode(names[index], &parsed),
               "canonical mode string parses successfully");
        expect(parsed == modes[index], "mode string round trip preserves mode");
    }
}

}  // namespace

int main() {
    testBootGraceAndExactBoundary();
    testRfActivityResetsTimeout();
    testExplicitModes();
    testTimerWrap();
    testInvalidModesAndPointers();
    testTimeoutClamping();
    testStringRoundTrips();

    if (failures != 0) {
        std::cerr << failures << " radio-handoff test(s) failed\n";
        return 1;
    }
    std::cout << "All radio-handoff behavior tests passed\n";
    return 0;
}
