#ifndef MESSAGE_STORE_H
#define MESSAGE_STORE_H

#include <stddef.h>

#define STORED_MESSAGE_TEXT_MAX 256
#define STORED_MESSAGE_ROW_MAX 640

typedef struct {
    int readFlag;
    int address;
    int rssi;
    long timestamp;
    char text[STORED_MESSAGE_TEXT_MAX];
} StoredMessage;

bool parseStoredMessage(const char *line, StoredMessage *message);
int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message);
int escapeStoredMessageText(char *output, size_t outputSize, const char *text);

#endif
