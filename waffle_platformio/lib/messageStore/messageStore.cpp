#include "messageStore.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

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
    if (output == NULL || outputSize == 0 || message == NULL ||
        (message->readFlag != 0 && message->readFlag != 1) ||
        message->address < 0 || message->address > 2097151 ||
        message->timestamp < 0 || message->timestamp > 2147483647L ||
        strnlen(message->text, STORED_MESSAGE_TEXT_MAX) >= STORED_MESSAGE_TEXT_MAX) {
        return -1;
    }
    char text[STORED_MESSAGE_TEXT_MAX * 2 + 1];
    if (escapeStoredMessageText(text, sizeof(text), message->text) < 0) return -1;
    return snprintf(output, outputSize, "3,%d,%d,%d,%ld,%s\n",
                    message->readFlag ? 1 : 0, message->address, message->rssi,
                    message->timestamp, text);
}

// The embedded caller serializes these operations with messageStoreMutex.
// Static buffers keep large CSV rows off the serial and radio task stacks.
static char operationLine[STORED_MESSAGE_ROW_MAX];
static char operationNewLine[STORED_MESSAGE_ROW_MAX];

static bool validMessagePaths(const StoredMessageFilePaths *paths) {
    return paths != NULL && paths->currentPath != NULL &&
           paths->temporaryPath != NULL && paths->backupPath != NULL;
}

static bool statIfExists(const char *path, struct stat *st, bool *exists) {
    if (stat(path, st) == 0) {
        *exists = true;
        return true;
    }
    if (errno == ENOENT) {
        *exists = false;
        return true;
    }
    return false;
}

static bool removeIfExists(const char *path) {
    return remove(path) == 0 || errno == ENOENT;
}

bool recoverStoredMessageRewrite(const StoredMessageFilePaths *paths) {
    if (!validMessagePaths(paths)) return false;
    struct stat st;
    bool hasCurrent = false;
    bool hasBackup = false;
    if (!statIfExists(paths->currentPath, &st, &hasCurrent) ||
        !statIfExists(paths->backupPath, &st, &hasBackup)) {
        return false;
    }
    if (!hasCurrent && hasBackup) {
        // Never create a replacement current file if this restoration fails.
        if (rename(paths->backupPath, paths->currentPath) != 0) return false;
    } else if (hasCurrent && hasBackup && !removeIfExists(paths->backupPath)) {
        return false;
    }
    return removeIfExists(paths->temporaryPath);
}

static bool writeCanonicalMessage(FILE *output, const StoredMessage *message) {
    int length = formatStoredMessage(
        operationLine, sizeof(operationLine), message);
    return length > 0 && length < (int)sizeof(operationLine) &&
           fputs(operationLine, output) != EOF;
}

bool commitStoredMessageStagedFile(const StoredMessageFilePaths *paths,
                                   const char *stagedPath) {
    if (!validMessagePaths(paths) || stagedPath == NULL) return false;
    struct stat st;
    bool hadOriginal = false;
    if (!statIfExists(paths->currentPath, &st, &hadOriginal)) return false;
    if (hadOriginal && rename(paths->currentPath, paths->backupPath) != 0) {
        removeIfExists(stagedPath);
        return false;
    }
    if (rename(stagedPath, paths->currentPath) != 0) {
        if (hadOriginal) {
            if (rename(paths->backupPath, paths->currentPath) != 0) {
                // Keep both files so a later recovery can retry the rollback.
                return false;
            }
        }
        removeIfExists(stagedPath);
        return false;
    }
    // The new current file is committed even if stale-backup cleanup fails.
    if (hadOriginal) removeIfExists(paths->backupPath);
    return true;
}

bool compactStoredMessageStore(const StoredMessageFilePaths *paths) {
    if (!validMessagePaths(paths) || !recoverStoredMessageRewrite(paths)) return false;
    FILE *input = fopen(paths->currentPath, "r");
    if (input == NULL) return errno == ENOENT;

    StoredMessage parsed;
    int totalCount = 0;
    while (fgets(operationLine, sizeof(operationLine), input)) {
        if (parseStoredMessage(operationLine, &parsed)) totalCount++;
    }
    bool ok = !ferror(input);
    if (fclose(input) != 0) ok = false;
    if (!ok) return false;
    if (totalCount <= STORED_MESSAGE_COUNT_MAX) return true;

    const int skipCount = totalCount - STORED_MESSAGE_COUNT_MAX;
    input = fopen(paths->currentPath, "r");
    if (input == NULL) return false;
    FILE *output = fopen(paths->temporaryPath, "w");
    if (output == NULL) {
        fclose(input);
        return false;
    }

    int validIndex = 0;
    ok = true;
    while (ok && fgets(operationLine, sizeof(operationLine), input)) {
        if (!parseStoredMessage(operationLine, &parsed)) continue;
        if (validIndex >= skipCount && !writeCanonicalMessage(output, &parsed)) {
            ok = false;
            break;
        }
        validIndex++;
    }
    if (ferror(input)) ok = false;
    if (fclose(input) != 0) ok = false;
    if (fclose(output) != 0) ok = false;
    if (!ok) {
        removeIfExists(paths->temporaryPath);
        return false;
    }
    return commitStoredMessageStagedFile(paths, paths->temporaryPath);
}

bool appendStoredMessageToFile(const StoredMessageFilePaths *paths,
                               const StoredMessage *message) {
    if (!validMessagePaths(paths) || message == NULL) return false;
    int newLength = formatStoredMessage(
        operationNewLine, sizeof(operationNewLine), message);
    if (newLength <= 0 || newLength >= (int)sizeof(operationNewLine)) return false;
    if (!recoverStoredMessageRewrite(paths)) return false;

    FILE *input = fopen(paths->currentPath, "r");
    if (input == NULL && errno != ENOENT) return false;
    StoredMessage parsed;
    int totalCount = 0;
    bool ok = true;
    if (input != NULL) {
        while (fgets(operationLine, sizeof(operationLine), input)) {
            if (parseStoredMessage(operationLine, &parsed)) totalCount++;
        }
        if (ferror(input)) ok = false;
        if (ok && fseek(input, 0, SEEK_SET) != 0) ok = false;
    }
    if (!ok) {
        if (input != NULL) fclose(input);
        return false;
    }

    // Below the limit, keep every valid row. At or above it, keep only the
    // newest 255 existing rows before adding the new row as number 256.
    const int skipCount = totalCount >= STORED_MESSAGE_COUNT_MAX
                              ? totalCount - (STORED_MESSAGE_COUNT_MAX - 1)
                              : 0;
    FILE *output = fopen(paths->temporaryPath, "w");
    if (output == NULL) {
        if (input != NULL) fclose(input);
        return false;
    }

    int validIndex = 0;
    while (ok && input != NULL && fgets(operationLine, sizeof(operationLine), input)) {
        if (!parseStoredMessage(operationLine, &parsed)) continue;
        if (validIndex >= skipCount && !writeCanonicalMessage(output, &parsed)) {
            ok = false;
            break;
        }
        validIndex++;
    }
    if (input != NULL && ferror(input)) ok = false;
    if (ok && fputs(operationNewLine, output) == EOF) ok = false;
    if (input != NULL && fclose(input) != 0) ok = false;
    if (fclose(output) != 0) ok = false;
    if (!ok) {
        removeIfExists(paths->temporaryPath);
        return false;
    }
    return commitStoredMessageStagedFile(paths, paths->temporaryPath);
}

StoredMessageRewriteResult rewriteStoredMessageInFile(
    const StoredMessageFilePaths *paths, int targetIndex,
    bool deleteTarget, int readState) {
    if (!validMessagePaths(paths)) return STORED_MESSAGE_REWRITE_ERROR;
    if (targetIndex < 0) return STORED_MESSAGE_REWRITE_INVALID;
    if (!recoverStoredMessageRewrite(paths)) return STORED_MESSAGE_REWRITE_ERROR;
    FILE *input = fopen(paths->currentPath, "r");
    if (input == NULL) return STORED_MESSAGE_REWRITE_ERROR;
    FILE *output = fopen(paths->temporaryPath, "w");
    if (output == NULL) {
        fclose(input);
        return STORED_MESSAGE_REWRITE_ERROR;
    }

    StoredMessage parsed;
    int validIndex = 0;
    bool targetSeen = false;
    bool ok = true;
    while (ok && fgets(operationLine, sizeof(operationLine), input)) {
        if (!parseStoredMessage(operationLine, &parsed)) continue;
        if (validIndex == targetIndex) {
            targetSeen = true;
            if (deleteTarget) {
                validIndex++;
                continue;
            }
            parsed.readFlag = readState ? 1 : 0;
        }
        if (!writeCanonicalMessage(output, &parsed)) {
            ok = false;
            break;
        }
        validIndex++;
    }
    if (ferror(input)) ok = false;
    if (fclose(input) != 0) ok = false;
    if (fclose(output) != 0) ok = false;
    if (!ok) {
        remove(paths->temporaryPath);
        return STORED_MESSAGE_REWRITE_ERROR;
    }
    if (!targetSeen) {
        remove(paths->temporaryPath);
        return STORED_MESSAGE_REWRITE_INVALID;
    }
    return commitStoredMessageStagedFile(paths, paths->temporaryPath)
               ? STORED_MESSAGE_REWRITE_OK
               : STORED_MESSAGE_REWRITE_ERROR;
}
