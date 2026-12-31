#include "repeaterName.h"

#include <stddef.h>
#include <string.h>

void repeaterNameReset(RepeaterNameState *state) {
    if (state == nullptr) return;
    state->name[0] = 0;
    state->source = REPEATER_NAME_SOURCE_NONE;
}

static bool sanitizePayload(const char *payload, char output[REPEATER_NAME_MAX]) {
    if (payload == nullptr) return false;

    const unsigned char *cursor = reinterpret_cast<const unsigned char *>(payload);
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') {
        cursor++;
    }

    size_t length = 0;
    while (*cursor != 0 && length < REPEATER_NAME_MAX - 1) {
        unsigned char c = *cursor++;
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20) {
            output[length++] = ' ';
        } else if (c > 0x7e) {
            output[length++] = '?';
        } else {
            output[length++] = static_cast<char>(c);
        }
    }
    while (length > 0 && output[length - 1] == ' ') length--;
    output[length] = 0;
    return length > 0;
}

RepeaterNameUpdate repeaterNameUpdate(RepeaterNameState *state,
                                      const char *payload,
                                      RepeaterNameSource source) {
    if (state == nullptr || source == REPEATER_NAME_SOURCE_NONE) {
        return REPEATER_NAME_UPDATE_INVALID;
    }

    char sanitized[REPEATER_NAME_MAX];
    if (!sanitizePayload(payload, sanitized)) return REPEATER_NAME_UPDATE_INVALID;

    if (strcmp(state->name, sanitized) == 0 && state->source == source) {
        return REPEATER_NAME_UPDATE_UNCHANGED;
    }

    memcpy(state->name, sanitized, sizeof(state->name));
    state->source = source;
    return REPEATER_NAME_UPDATE_CHANGED;
}

bool repeaterNameExpire(RepeaterNameState *state, RepeaterNameSource source) {
    if (state == nullptr || source == REPEATER_NAME_SOURCE_NONE ||
        state->source != source || state->name[0] == 0) {
        return false;
    }
    repeaterNameReset(state);
    return true;
}
