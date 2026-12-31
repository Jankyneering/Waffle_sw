#ifndef MESSAGE_STORE_H
#define MESSAGE_STORE_H

#include <stddef.h>

#define STORED_MESSAGE_TEXT_MAX 256
#define STORED_MESSAGE_ROW_MAX 640
#define STORED_MESSAGE_COUNT_MAX 256

typedef struct {
    int readFlag;
    int address;
    int rssi;
    long timestamp;
    char text[STORED_MESSAGE_TEXT_MAX];
} StoredMessage;

typedef struct {
    const char *currentPath;
    const char *temporaryPath;
    const char *backupPath;
} StoredMessageFilePaths;

typedef enum {
    STORED_MESSAGE_REWRITE_ERROR = -1,
    STORED_MESSAGE_REWRITE_INVALID = 0,
    STORED_MESSAGE_REWRITE_OK = 1,
} StoredMessageRewriteResult;

bool recoverStoredMessageRewrite(const StoredMessageFilePaths *paths);
bool commitStoredMessageStagedFile(const StoredMessageFilePaths *paths,
                                   const char *stagedPath);
bool compactStoredMessageStore(const StoredMessageFilePaths *paths);
bool appendStoredMessageToFile(const StoredMessageFilePaths *paths,
                               const StoredMessage *message);
StoredMessageRewriteResult rewriteStoredMessageInFile(
    const StoredMessageFilePaths *paths, int targetIndex,
    bool deleteTarget, int readState);

bool parseStoredMessage(const char *line, StoredMessage *message);
int formatStoredMessage(char *output, size_t outputSize, const StoredMessage *message);
int escapeStoredMessageText(char *output, size_t outputSize, const char *text);

#endif
