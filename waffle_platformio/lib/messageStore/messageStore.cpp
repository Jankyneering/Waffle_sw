#include "messageStore.h"

#include <stdio.h>
#include <string.h>

static bool copyMessageText(char *destination, size_t destinationSize,
                            const char *source, size_t length) {
    if (length > 0 && source[length - 1] == '\n') length--;
    if (length > 0 && source[length - 1] == '\r') length--;
    if (length >= destinationSize) return false;
    for (size_t i = 0; i < length; i++) {
        if (source[i] == '\r' || source[i] == '\n') return false;
    }
    memcpy(destination, source, length);
    destination[length] = 0;
    return true;
}

bool parseStoredMessage(const char *line, StoredMessage *message) {
    if (line == NULL || message == NULL) return false;
    memset(message, 0, sizeof(*message));

    int readFlag, address, rssi;
    long timestamp;
    int textOffset = 0;
    if (sscanf(line, "2,%d,%d,%d,%ld,%n",
               &readFlag, &address, &rssi, &timestamp, &textOffset) != 4 ||
        textOffset <= 0) {
        return false;
    }
    if ((readFlag != 0 && readFlag != 1) ||
        address < 0 || address > 2097151 ||
        timestamp < 0 || timestamp > 2147483647L) {
        return false;
    }

    message->readFlag = readFlag;
    message->address = address;
    message->rssi = rssi;
    message->timestamp = timestamp;
    return copyMessageText(message->text, sizeof(message->text),
                           line + textOffset, strlen(line + textOffset));
}

int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message) {
    if (output == NULL || outputSize == 0 || message == NULL) return -1;
    size_t textLength = strnlen(message->text, sizeof(message->text));
    if (textLength == sizeof(message->text)) return -1;

    char text[STORED_MESSAGE_TEXT_MAX];
    memcpy(text, message->text, textLength + 1);
    for (size_t i = 0; i < textLength; i++) {
        if (text[i] == '\r' || text[i] == '\n') text[i] = ' ';
    }
    return snprintf(output, outputSize, "2,%d,%d,%d,%ld,%s\n",
                    message->readFlag ? 1 : 0, message->address, message->rssi,
                    message->timestamp, text);
}
