#ifndef REPEATER_NAME_H
#define REPEATER_NAME_H

#define REPEATER_NAME_MAX 32

typedef enum {
    REPEATER_NAME_SOURCE_NONE = 0,
    REPEATER_NAME_SOURCE_RF,
    REPEATER_NAME_SOURCE_WIFI,
} RepeaterNameSource;

typedef struct {
    char name[REPEATER_NAME_MAX];
    RepeaterNameSource source;
} RepeaterNameState;

typedef enum {
    REPEATER_NAME_UPDATE_INVALID = 0,
    REPEATER_NAME_UPDATE_UNCHANGED,
    REPEATER_NAME_UPDATE_CHANGED,
} RepeaterNameUpdate;

void repeaterNameReset(RepeaterNameState *state);
RepeaterNameUpdate repeaterNameUpdate(RepeaterNameState *state,
                                      const char *payload,
                                      RepeaterNameSource source);
bool repeaterNameExpire(RepeaterNameState *state, RepeaterNameSource source);

#endif
