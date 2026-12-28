#ifndef MESSAGE_STORE_H
#define MESSAGE_STORE_H

#include <stddef.h>

#define STORED_MESSAGE_TEXT_MAX 256

typedef enum {
    STORED_MESSAGE_LEGACY,
    STORED_MESSAGE_V1,
    STORED_MESSAGE_V2,
} StoredMessageFormat;

typedef struct {
    StoredMessageFormat format;
    int readFlag;
    int address;
    int rssi;
    long timestamp;
    char text[STORED_MESSAGE_TEXT_MAX];
} StoredMessage;

bool parseStoredMessage(const char *line, StoredMessage *message);
int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message);

#endif
