#include "messageStore.h"

#include <stdio.h>
#include <string.h>

static const char *fieldAfterCommas(const char *line, int count) {
    const char *p = line;
    for (int i = 0; i < count; i++) {
        p = strchr(p, ',');
        if (p == NULL) return NULL;
        p++;
    }
    return p;
}

static void copyMessageText(char *destination, size_t destinationSize,
                            const char *source, size_t length, bool legacy) {
    if (length >= destinationSize) length = destinationSize - 1;
    memcpy(destination, source, length);
    destination[length] = 0;

    if (legacy) {
        char *start = destination;
        while (*start == ' ' || *start == '"') start++;
        if (start != destination) memmove(destination, start, strlen(start) + 1);
    }

    size_t outputLength = strlen(destination);
    while (outputLength > 0) {
        char c = destination[outputLength - 1];
        if (c != '\n' && c != '\r' && (!legacy || (c != ' ' && c != '"'))) break;
        destination[--outputLength] = 0;
    }
}

bool parseStoredMessage(const char *line, StoredMessage *message) {
    if (line == NULL || message == NULL) return false;
    memset(message, 0, sizeof(*message));

    if (line[0] == '2' && line[1] == ',') {
        int readFlag, address, rssi;
        long timestamp;
        if (sscanf(line, "2,%d,%d,%d,%ld", &readFlag, &address, &rssi, &timestamp) != 4) {
            return false;
        }
        const char *text = fieldAfterCommas(line, 5);
        if (text == NULL) return false;
        message->format = STORED_MESSAGE_V2;
        message->readFlag = readFlag;
        message->address = address;
        message->rssi = rssi;
        message->timestamp = timestamp;
        copyMessageText(message->text, sizeof(message->text), text, strlen(text), false);
        return true;
    }

    if ((line[0] == '0' || line[0] == '1') && line[1] == ',') {
        int readFlag, address, rssi;
        if (sscanf(line, "%d,%d,%d", &readFlag, &address, &rssi) == 3) {
            const char *text = fieldAfterCommas(line, 3);
            if (text != NULL) {
                message->format = STORED_MESSAGE_V1;
                message->readFlag = readFlag;
                message->address = address;
                message->rssi = rssi;
                copyMessageText(message->text, sizeof(message->text), text, strlen(text), false);
                return true;
            }
        }
    }

    const char *firstComma = strchr(line, ',');
    const char *secondComma = firstComma != NULL ? strchr(firstComma + 1, ',') : NULL;
    int address, rssi;
    if (firstComma != NULL && secondComma != NULL &&
        sscanf(line, "%d", &address) == 1 && sscanf(secondComma + 1, "%d", &rssi) == 1) {
        message->format = STORED_MESSAGE_LEGACY;
        message->readFlag = 0;
        message->address = address;
        message->rssi = rssi;
        copyMessageText(message->text, sizeof(message->text), firstComma + 1,
                        (size_t)(secondComma - firstComma - 1), true);
        return true;
    }

    return false;
}

int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message) {
    if (output == NULL || outputSize == 0 || message == NULL) return -1;
    return snprintf(output, outputSize, "2,%d,%d,%d,%ld,%s\n",
                    message->readFlag ? 1 : 0, message->address, message->rssi,
                    message->timestamp, message->text);
}
