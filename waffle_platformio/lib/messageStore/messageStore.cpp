#include "messageStore.h"

#include <stdio.h>
#include <string.h>

static size_t lineTextLength(const char *source, size_t length) {
    if (length > 0 && source[length - 1] == '\n') length--;
    if (length > 0 && source[length - 1] == '\r') length--;
    return length;
}

static bool copyRawMessageText(char *destination, size_t destinationSize,
                               const char *source, size_t length) {
    length = lineTextLength(source, length);
    if (length >= destinationSize) return false;
    for (size_t i = 0; i < length; i++) {
        if (source[i] == '\r' || source[i] == '\n') return false;
    }
    memcpy(destination, source, length);
    destination[length] = 0;
    return true;
}

static bool copyEscapedMessageText(char *destination, size_t destinationSize,
                                   const char *source, size_t length) {
    length = lineTextLength(source, length);
    size_t outputLength = 0;
    for (size_t i = 0; i < length; i++) {
        char c = source[i];
        if (c == '\r' || c == '\n') return false;
        if (c == '\\') {
            if (++i >= length) return false;
            switch (source[i]) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case '\\': c = '\\'; break;
            default: return false;
            }
        }
        if (outputLength + 1 >= destinationSize) return false;
        destination[outputLength++] = c;
    }
    destination[outputLength] = 0;
    return true;
}

int escapeStoredMessageText(char *output, size_t outputSize, const char *text) {
    if (output == NULL || outputSize == 0 || text == NULL) return -1;
    size_t inputLength = strnlen(text, STORED_MESSAGE_TEXT_MAX);
    if (inputLength == STORED_MESSAGE_TEXT_MAX) return -1;

    size_t outputLength = 0;
    for (size_t i = 0; i < inputLength; i++) {
        char c = text[i];
        const char *escape = NULL;
        if (c == '\\') escape = "\\\\";
        else if (c == '\n') escape = "\\n";
        else if (c == '\r') escape = "\\r";
        size_t count = escape != NULL ? 2 : 1;
        if (outputLength + count + 1 > outputSize) return -1;
        if (escape != NULL) {
            output[outputLength++] = escape[0];
            output[outputLength++] = escape[1];
        } else {
            output[outputLength++] = c;
        }
    }
    output[outputLength] = 0;
    return (int)outputLength;
}

bool parseStoredMessage(const char *line, StoredMessage *message) {
    if (line == NULL || message == NULL) return false;
    memset(message, 0, sizeof(*message));

    int version, readFlag, address, rssi;
    long timestamp;
    int textOffset = 0;
    if (sscanf(line, "%d,%d,%d,%d,%ld,%n",
               &version, &readFlag, &address, &rssi, &timestamp, &textOffset) != 5 ||
        textOffset <= 0 || (version != 2 && version != 3)) {
        return false;
    }
    if ((readFlag != 0 && readFlag != 1) ||
        address < 0 || address > 2097151 ||
        timestamp < 0 || timestamp > 2147483647L) {
        return false;
    }

    const char *text = line + textOffset;
    size_t textLength = strlen(text);
    bool copied = version == 3
                      ? copyEscapedMessageText(message->text, sizeof(message->text), text, textLength)
                      : copyRawMessageText(message->text, sizeof(message->text), text, textLength);
    if (!copied) return false;

    message->readFlag = readFlag;
    message->address = address;
    message->rssi = rssi;
    message->timestamp = timestamp;
    return true;
}

int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message) {
    if (output == NULL || outputSize == 0 || message == NULL) return -1;
    char text[STORED_MESSAGE_TEXT_MAX * 2 + 1];
    if (escapeStoredMessageText(text, sizeof(text), message->text) < 0) return -1;
    return snprintf(output, outputSize, "3,%d,%d,%d,%ld,%s\n",
                    message->readFlag ? 1 : 0, message->address, message->rssi,
                    message->timestamp, text);
}
