#include "repeaterName.h"

#include <cstring>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        failures++;
    }
}

void expectName(const RepeaterNameState &state, const char *name,
                RepeaterNameSource source, const char *message) {
    expect(std::strcmp(state.name, name) == 0 && state.source == source, message);
}

}  // namespace

int main() {
    RepeaterNameState state = {};
    repeaterNameReset(&state);
    expectName(state, "", REPEATER_NAME_SOURCE_NONE, "reset clears name and source");

    expect(repeaterNameUpdate(&state, "  North Relay  \r\n", REPEATER_NAME_SOURCE_RF) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "valid RF payload changes state");
    expectName(state, "North Relay", REPEATER_NAME_SOURCE_RF, "payload is trimmed");

    expect(repeaterNameUpdate(&state, "North Relay", REPEATER_NAME_SOURCE_RF) ==
               REPEATER_NAME_UPDATE_UNCHANGED,
           "identical payload and source are unchanged");
    expect(repeaterNameUpdate(&state, "North Relay", REPEATER_NAME_SOURCE_WIFI) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "source change is significant even when text is unchanged");
    expect(!repeaterNameExpire(&state, REPEATER_NAME_SOURCE_RF),
           "RF expiry does not clear a WiFi-learned name");
    expectName(state, "North Relay", REPEATER_NAME_SOURCE_WIFI, "WiFi name survives RF expiry");
    expect(repeaterNameExpire(&state, REPEATER_NAME_SOURCE_WIFI),
           "WiFi expiry clears a WiFi-learned name");
    expectName(state, "", REPEATER_NAME_SOURCE_NONE, "WiFi expiry resets state");

    expect(repeaterNameUpdate(&state, "RF Relay", REPEATER_NAME_SOURCE_RF) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "RF name can be learned after expiry");
    expect(!repeaterNameExpire(&state, REPEATER_NAME_SOURCE_WIFI),
           "WiFi expiry does not clear an RF-learned name");
    expect(repeaterNameExpire(&state, REPEATER_NAME_SOURCE_RF),
           "RF expiry clears an RF-learned name");

    const char *invalidPayloads[] = {"", "   ", "\r\n\t", nullptr};
    for (const char *invalid : invalidPayloads) {
        expect(repeaterNameUpdate(&state, invalid, REPEATER_NAME_SOURCE_RF) ==
                   REPEATER_NAME_UPDATE_INVALID,
               "empty or control-only payload is invalid");
    }
    expect(repeaterNameUpdate(&state, "A\r\nB\tC", REPEATER_NAME_SOURCE_RF) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "embedded controls are accepted as spaces");
    expectName(state, "A  B C", REPEATER_NAME_SOURCE_RF, "controls become spaces");

    expect(repeaterNameUpdate(&state, "Caf\xc3\xa9", REPEATER_NAME_SOURCE_RF) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "non-ASCII payload is handled deterministically");
    expectName(state, "Caf??", REPEATER_NAME_SOURCE_RF, "non-ASCII bytes become question marks");

    std::string longName(80, 'X');
    expect(repeaterNameUpdate(&state, longName.c_str(), REPEATER_NAME_SOURCE_WIFI) ==
               REPEATER_NAME_UPDATE_CHANGED,
           "long payload is accepted with bounded truncation");
    expect(std::strlen(state.name) == REPEATER_NAME_MAX - 1,
           "name is limited to 31 bytes");
    expect(state.name[REPEATER_NAME_MAX - 1] == 0, "name remains NUL terminated");

    repeaterNameReset(&state);
    expectName(state, "", REPEATER_NAME_SOURCE_NONE, "configuration change can reset state");
    expect(!repeaterNameExpire(&state, REPEATER_NAME_SOURCE_RF),
           "expiry is idempotent for an empty state");
    expect(repeaterNameUpdate(&state, "Name", REPEATER_NAME_SOURCE_NONE) ==
               REPEATER_NAME_UPDATE_INVALID,
           "NONE is not a valid learning source");

    if (failures != 0) {
        std::cerr << failures << " repeater-name test(s) failed\n";
        return 1;
    }
    std::cout << "All repeater-name behavior tests passed\n";
    return 0;
}
