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
           paths->temporaryPath != NULL && paths->backupPath != NULL &&
           paths->restorePath != NULL;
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

// These buffers are shared by the serialized message-store callers. Keeping
// them static avoids putting file-sized buffers on embedded task stacks.
static unsigned char fileBufferA[256];
static unsigned char fileBufferB[256];

static bool readFileFully(const char *path) {
    FILE *input = fopen(path, "rb");
    if (input == NULL) return false;
    bool ok = true;
    for (;;) {
        size_t count = fread(fileBufferA, 1, sizeof(fileBufferA), input);
        if (count < sizeof(fileBufferA)) {
            if (ferror(input)) ok = false;
            if (feof(input)) break;
            if (count == 0) {
                ok = false;
                break;
            }
        }
    }
    if (fclose(input) != 0) ok = false;
    return ok;
}

static bool filesEqual(const char *firstPath, const char *secondPath) {
    FILE *first = fopen(firstPath, "rb");
    if (first == NULL) return false;
    FILE *second = fopen(secondPath, "rb");
    if (second == NULL) {
        fclose(first);
        return false;
    }
    bool ok = true;
    for (;;) {
        size_t firstCount = fread(fileBufferA, 1, sizeof(fileBufferA), first);
        size_t secondCount = fread(fileBufferB, 1, sizeof(fileBufferB), second);
        if (firstCount != secondCount ||
            (firstCount > 0 && memcmp(fileBufferA, fileBufferB, firstCount) != 0)) {
            ok = false;
            break;
        }
        if (firstCount < sizeof(fileBufferA)) {
            if (ferror(first) || ferror(second)) ok = false;
            if (feof(first) && feof(second)) break;
            if (firstCount == 0 || secondCount == 0) {
                ok = false;
                break;
            }
        }
    }
    if (fclose(first) != 0) ok = false;
    if (fclose(second) != 0) ok = false;
    return ok;
}

static bool copyFileVerified(const char *sourcePath, const char *destinationPath) {
    FILE *source = fopen(sourcePath, "rb");
    if (source == NULL) return false;
    FILE *destination = fopen(destinationPath, "wb");
    if (destination == NULL) {
        fclose(source);
        return false;
    }
    bool ok = true;
    while (ok) {
        size_t count = fread(fileBufferA, 1, sizeof(fileBufferA), source);
        if (count > 0 && fwrite(fileBufferA, 1, count, destination) != count) {
            ok = false;
            break;
        }
        if (count < sizeof(fileBufferA)) {
            if (ferror(source)) ok = false;
            if (feof(source)) break;
            if (count == 0) {
                ok = false;
                break;
            }
        }
    }
    if (fflush(destination) != 0) ok = false;
    if (fclose(source) != 0) ok = false;
    if (fclose(destination) != 0) ok = false;
    return ok && filesEqual(sourcePath, destinationPath);
}

bool resetStoredMessageStore(const StoredMessageFilePaths *paths) {
    if (!validMessagePaths(paths)) return false;
    const char *rotationPaths[] = {
        paths->restorePath, paths->temporaryPath,
        paths->backupPath, paths->currentPath
    };
    bool ok = true;
    // Remove every possible alias before creating a replacement current file.
    // If power is lost here, the next boot repeats the reset rather than
    // mistaking a partially removed alias for a valid store.
    for (size_t i = 0; i < sizeof(rotationPaths) / sizeof(rotationPaths[0]); i++) {
        if (!removeIfExists(rotationPaths[i])) ok = false;
    }
    struct stat st;
    for (size_t i = 0; i < sizeof(rotationPaths) / sizeof(rotationPaths[0]); i++) {
        bool exists = false;
        if (!statIfExists(rotationPaths[i], &st, &exists) || exists) ok = false;
    }
    if (!ok) return false;
    FILE *output = fopen(paths->currentPath, "wb");
    if (output == NULL) return false;
    if (fflush(output) != 0) ok = false;
    if (fclose(output) != 0) ok = false;
    return ok;
}

static bool recoverStoredMessageFiles(const StoredMessageFilePaths *paths,
                                      bool allowActiveRestore) {
    if (!validMessagePaths(paths)) return false;
    struct stat st;
    bool hasCurrent = false;
    bool hasTemporary = false;
    bool hasBackup = false;
    bool hasRestore = false;
    if (!statIfExists(paths->currentPath, &st, &hasCurrent) ||
        !statIfExists(paths->temporaryPath, &st, &hasTemporary) ||
        !statIfExists(paths->backupPath, &st, &hasBackup) ||
        !statIfExists(paths->restorePath, &st, &hasRestore)) {
        return false;
    }
    // SPIFFS rename can leave two names sharing one object after interrupted
    // writes. Neither name can be removed safely without object identity, so
    // probing must never clean up these files. The caller may explicitly reset
    // the message store instead (discarding message history only).
    if (hasTemporary || hasBackup || (hasRestore && !allowActiveRestore)) {
        return false;
    }
    if (!hasCurrent) return true;
    return readFileFully(paths->currentPath);
}

bool recoverStoredMessageRewrite(const StoredMessageFilePaths *paths) {
    return recoverStoredMessageFiles(paths, false);
}

bool recoverStoredMessageRewriteForRestore(const StoredMessageFilePaths *paths) {
    return recoverStoredMessageFiles(paths, true);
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
    const bool isTemporary = strcmp(stagedPath, paths->temporaryPath) == 0;
    const bool isRestore = strcmp(stagedPath, paths->restorePath) == 0;
    if (!isTemporary && !isRestore) return false;
    const char *otherStagedPath = isTemporary ? paths->restorePath
                                               : paths->temporaryPath;

    struct stat st;
    bool hasCurrent = false;
    bool hasBackup = false;
    bool hasOtherStaged = false;
    if (!statIfExists(paths->currentPath, &st, &hasCurrent) ||
        !statIfExists(paths->backupPath, &st, &hasBackup) ||
        !statIfExists(otherStagedPath, &st, &hasOtherStaged) ||
        hasBackup || hasOtherStaged) {
        return false;
    }
    // Validate both names before changing anything. In particular, never
    // truncate a current header whose data pages have already been deleted.
    if (!readFileFully(stagedPath) ||
        (hasCurrent && !readFileFully(paths->currentPath))) {
        return false;
    }

    // Remove the old current name before opening the destination. The new
    // current is therefore a new object, not a truncate of a possibly aliased
    // object. If current and staged were aliases, removing current invalidates
    // the source and the copy/readback below fails instead of reporting success.
    if (hasCurrent && !removeIfExists(paths->currentPath)) return false;
    bool currentExists = true;
    if (!statIfExists(paths->currentPath, &st, &currentExists) || currentExists) {
        return false;
    }
    if (!copyFileVerified(stagedPath, paths->currentPath)) return false;

    // Cleanup can also expose an alias on filesystems with shared objects.
    // Read current after staged removal so success always means a readable
    // committed file, not merely two equal names before cleanup.
    const bool stagedRemoved = removeIfExists(stagedPath);
    const bool currentReadable = readFileFully(paths->currentPath);
    return stagedRemoved && currentReadable;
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
