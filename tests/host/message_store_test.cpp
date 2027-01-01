#include "messageStore.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>

namespace {

int failures = 0;

void expect(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        failures++;
    }
}

bool fileExists(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

std::string readFile(const std::string &path) {
    std::ifstream input(path.c_str(), std::ios::binary);
    std::ostringstream content;
    content << input.rdbuf();
    return content.str();
}

bool writeFile(const std::string &path, const std::string &content) {
    FILE *output = fopen(path.c_str(), "wb");
    if (output == NULL) return false;
    bool ok = fwrite(content.data(), 1, content.size(), output) == content.size();
    return fclose(output) == 0 && ok;
}

StoredMessage makeMessage(int address, const std::string &text = "") {
    StoredMessage message = {};
    message.readFlag = 0;
    message.address = address;
    message.rssi = -80;
    message.timestamp = 1700000000L + address;
    if (text.empty()) {
        snprintf(message.text, sizeof(message.text), "message-%d", address);
    } else {
        strncpy(message.text, text.c_str(), sizeof(message.text) - 1);
    }
    return message;
}

std::string canonicalRow(const StoredMessage &message) {
    char line[STORED_MESSAGE_ROW_MAX];
    int length = formatStoredMessage(line, sizeof(line), &message);
    expect(length > 0 && length < (int)sizeof(line), "canonical row fits buffer");
    return std::string(line, length > 0 ? (size_t)length : 0);
}

std::vector<StoredMessage> readValidMessages(const std::string &path) {
    std::vector<StoredMessage> messages;
    FILE *input = fopen(path.c_str(), "r");
    if (input == NULL) return messages;
    char line[STORED_MESSAGE_ROW_MAX];
    while (fgets(line, sizeof(line), input)) {
        StoredMessage message;
        if (parseStoredMessage(line, &message)) messages.push_back(message);
    }
    fclose(input);
    return messages;
}

class Fixture {
public:
    explicit Fixture(const std::string &directory)
        : current_(directory + "/messages.csv"),
          temporary_(directory + "/messages.temp"),
          backup_(directory + "/messages.backup"),
          restore_(directory + "/messages.restore") {
        paths_.currentPath = current_.c_str();
        paths_.temporaryPath = temporary_.c_str();
        paths_.backupPath = backup_.c_str();
        paths_.restorePath = restore_.c_str();
        reset();
    }

    void reset() {
        remove(current_.c_str());
        remove(temporary_.c_str());
        remove(backup_.c_str());
        remove(restore_.c_str());
        expect(writeFile(current_, ""), "reset creates an empty store");
    }

    const StoredMessageFilePaths &paths() const { return paths_; }
    const std::string &current() const { return current_; }
    const std::string &temporary() const { return temporary_; }
    const std::string &backup() const { return backup_; }
    const std::string &restore() const { return restore_; }

private:
    std::string current_;
    std::string temporary_;
    std::string backup_;
    std::string restore_;
    StoredMessageFilePaths paths_;
};

void appendRange(Fixture &fixture, int first, int last) {
    for (int address = first; address <= last; address++) {
        StoredMessage message = makeMessage(address);
        expect(appendStoredMessageToFile(&fixture.paths(), &message),
               "initial message append succeeds");
    }
}

void testRollingLimit(Fixture &fixture) {
    fixture.reset();
    appendRange(fixture, 0, STORED_MESSAGE_COUNT_MAX - 1);
    std::vector<StoredMessage> messages = readValidMessages(fixture.current());
    expect(messages.size() == STORED_MESSAGE_COUNT_MAX, "256 messages are stored");
    expect(messages.front().address == 0, "first initial address is retained");
    expect(messages.back().address == STORED_MESSAGE_COUNT_MAX - 1,
           "last initial address is retained");

    StoredMessage extra = makeMessage(STORED_MESSAGE_COUNT_MAX);
    expect(appendStoredMessageToFile(&fixture.paths(), &extra),
           "257th message triggers rolling append");
    messages = readValidMessages(fixture.current());
    expect(messages.size() == STORED_MESSAGE_COUNT_MAX,
           "rollover retains exactly 256 messages");
    expect(messages.front().address == 1, "rollover removes the oldest message");
    expect(messages.back().address == STORED_MESSAGE_COUNT_MAX,
           "rollover appends the newest message");
    expect(!fileExists(fixture.temporary()), "rollover removes temporary file");
    expect(!fileExists(fixture.backup()), "rollover removes backup file");
}

void testOversizedMigration(Fixture &fixture) {
    fixture.reset();
    std::string content = "not-a-message\n";
    const int originalCount = STORED_MESSAGE_COUNT_MAX + 44;
    for (int address = 0; address < originalCount; address++) {
        content += canonicalRow(makeMessage(address));
        if (address == 100) content += "also-invalid\n";
    }
    expect(writeFile(fixture.current(), content), "write oversized legacy fixture");

    StoredMessage extra = makeMessage(1000);
    expect(appendStoredMessageToFile(&fixture.paths(), &extra),
           "oversized store migrates during append");
    std::vector<StoredMessage> messages = readValidMessages(fixture.current());
    expect(messages.size() == STORED_MESSAGE_COUNT_MAX,
           "oversized migration reaches exactly 256 rows");
    expect(messages.front().address == originalCount - (STORED_MESSAGE_COUNT_MAX - 1),
           "migration discards enough oldest rows");
    expect(messages.back().address == 1000, "migration retains new message");
    expect(readFile(fixture.current()).find("invalid") == std::string::npos,
           "full rewrite drops invalid physical rows");
}

void testValidIndexReadAndDelete(Fixture &fixture) {
    fixture.reset();
    std::string content = "invalid-before\n";
    content += canonicalRow(makeMessage(10));
    content += canonicalRow(makeMessage(11));
    content += "invalid-middle\n";
    content += canonicalRow(makeMessage(12));
    expect(writeFile(fixture.current(), content), "write invalid-row fixture");

    expect(rewriteStoredMessageInFile(&fixture.paths(), 1, false, 1) ==
               STORED_MESSAGE_REWRITE_OK,
           "mark valid index read");
    std::vector<StoredMessage> messages = readValidMessages(fixture.current());
    expect(messages.size() == 3, "valid-row rewrite drops invalid rows");
    expect(messages[0].address == 10 && messages[0].readFlag == 0,
           "read update leaves previous row unchanged");
    expect(messages[1].address == 11 && messages[1].readFlag == 1,
           "read update targets valid index rather than physical row");
    expect(messages[2].address == 12 && messages[2].readFlag == 0,
           "read update leaves following row unchanged");

    expect(rewriteStoredMessageInFile(&fixture.paths(), 1, false, 0) ==
               STORED_MESSAGE_REWRITE_OK,
           "mark valid index unread");
    messages = readValidMessages(fixture.current());
    expect(messages[1].readFlag == 0, "unread update is persisted");

    expect(rewriteStoredMessageInFile(&fixture.paths(), 0, true, 0) ==
               STORED_MESSAGE_REWRITE_OK,
           "delete valid index");
    messages = readValidMessages(fixture.current());
    expect(messages.size() == 2 && messages[0].address == 11 &&
               messages[1].address == 12,
           "delete removes only the selected valid message");

    const std::string beforeInvalid = readFile(fixture.current());
    expect(rewriteStoredMessageInFile(&fixture.paths(), 99, true, 0) ==
               STORED_MESSAGE_REWRITE_INVALID,
           "out-of-range delete is rejected");
    expect(rewriteStoredMessageInFile(&fixture.paths(), -1, false, 1) ==
               STORED_MESSAGE_REWRITE_INVALID,
           "negative read index is rejected");
    expect(readFile(fixture.current()) == beforeInvalid,
           "invalid indices leave the original file unchanged");
}

void testFailurePreservesOriginal(Fixture &fixture) {
    fixture.reset();
    appendRange(fixture, 0, STORED_MESSAGE_COUNT_MAX - 1);
    const std::string before = readFile(fixture.current());
    const std::string missing = fixture.temporary() + "/missing/messages.temp";
    StoredMessageFilePaths failingPaths = fixture.paths();
    failingPaths.temporaryPath = missing.c_str();

    StoredMessage extra = makeMessage(999);
    expect(!appendStoredMessageToFile(&failingPaths, &extra),
           "full-store append reports temporary-file failure");
    expect(readFile(fixture.current()) == before,
           "failed rolling append preserves every original row");
    expect(rewriteStoredMessageInFile(&failingPaths, 0, false, 1) ==
               STORED_MESSAGE_REWRITE_ERROR,
           "read update reports temporary-file failure");
    expect(readFile(fixture.current()) == before,
           "failed read update preserves the original file");
}

void testRecoveryRejectsAmbiguityAndExplicitReset(Fixture &fixture) {
    fixture.reset();
    const std::string backupContent = canonicalRow(makeMessage(42));
    expect(writeFile(fixture.backup(), backupContent), "write recovery backup");
    expect(writeFile(fixture.temporary(), "stale"), "write stale temporary file");
    remove(fixture.current().c_str());
    expect(!recoverStoredMessageRewrite(&fixture.paths()),
           "recovery rejects ambiguous rotation files");
    expect(!fileExists(fixture.current()), "failed recovery does not invent current");
    expect(readFile(fixture.backup()) == backupContent,
           "failed recovery preserves the backup for explicit policy");
    expect(readFile(fixture.temporary()) == "stale",
           "failed recovery preserves the temporary file");
    expect(resetStoredMessageStore(&fixture.paths()),
           "explicit message-store reset succeeds");
    expect(readFile(fixture.current()).empty(), "reset creates an empty current");
    expect(!fileExists(fixture.backup()) && !fileExists(fixture.temporary()),
           "reset removes every rotation name");

    const std::string currentContent = canonicalRow(makeMessage(43));
    expect(writeFile(fixture.current(), currentContent), "write current recovery fixture");
    expect(writeFile(fixture.backup(), "stale-backup"), "write stale backup");
    expect(writeFile(fixture.temporary(), "stale-temp"), "write second stale temporary");
    expect(!recoverStoredMessageRewrite(&fixture.paths()),
           "recovery rejects current plus stale rotation files");
    expect(readFile(fixture.current()) == currentContent,
           "read-only recovery keeps current bytes unchanged");
    expect(resetStoredMessageStore(&fixture.paths()),
           "second explicit message-store reset succeeds");
    expect(readFile(fixture.current()).empty() &&
               !fileExists(fixture.backup()) && !fileExists(fixture.temporary()),
           "second reset leaves only an empty current");
}

void testActiveRestoreValidation(Fixture &fixture) {
    fixture.reset();
    const std::string currentContent = canonicalRow(makeMessage(44));
    const std::string restoreContent = canonicalRow(makeMessage(45));
    expect(writeFile(fixture.current(), currentContent), "write current for restore validation");
    expect(writeFile(fixture.restore(), restoreContent), "write active restore fixture");
    expect(!recoverStoredMessageRewrite(&fixture.paths()),
           "ordinary recovery rejects a stale restore name");
    expect(recoverStoredMessageRewriteForRestore(&fixture.paths()),
           "restore commit validation allows the active restore name");
    expect(readFile(fixture.current()) == currentContent &&
               readFile(fixture.restore()) == restoreContent,
           "restore validation does not mutate either file");
    expect(writeFile(fixture.temporary(), "stale"), "write competing temporary file");
    expect(!recoverStoredMessageRewriteForRestore(&fixture.paths()),
           "restore validation still rejects temp/backup ambiguity");
    expect(readFile(fixture.restore()) == restoreContent,
           "failed restore validation preserves the staged rows");
    expect(resetStoredMessageStore(&fixture.paths()),
           "four-name reset succeeds after restore validation failure");
    expect(readFile(fixture.current()).empty() &&
               !fileExists(fixture.temporary()) &&
               !fileExists(fixture.backup()) &&
               !fileExists(fixture.restore()),
           "four-name reset leaves only an empty current");
}

void testCompaction(Fixture &fixture) {
    fixture.reset();
    std::string content;
    const int originalCount = STORED_MESSAGE_COUNT_MAX + 44;
    for (int address = 0; address < originalCount; address++) {
        content += canonicalRow(makeMessage(address));
    }
    expect(writeFile(fixture.current(), content), "write compaction fixture");
    expect(compactStoredMessageStore(&fixture.paths()), "boot compaction succeeds");
    std::vector<StoredMessage> messages = readValidMessages(fixture.current());
    expect(messages.size() == STORED_MESSAGE_COUNT_MAX,
           "boot compaction retains 256 rows");
    expect(messages.front().address == originalCount - STORED_MESSAGE_COUNT_MAX,
           "boot compaction keeps the newest window");
    expect(messages.back().address == originalCount - 1,
           "boot compaction keeps the newest row");
    const std::string compacted = readFile(fixture.current());
    expect(compactStoredMessageStore(&fixture.paths()),
           "second compaction succeeds");
    expect(readFile(fixture.current()) == compacted,
           "compaction is idempotent at the limit");
}

void testInvalidOutgoingMessages(Fixture &fixture) {
    fixture.reset();
    appendRange(fixture, 0, STORED_MESSAGE_COUNT_MAX - 1);
    const std::string before = readFile(fixture.current());
    StoredMessage invalid = makeMessage(STORED_MESSAGE_COUNT_MAX);
    invalid.address = -1;
    char line[STORED_MESSAGE_ROW_MAX];
    expect(formatStoredMessage(line, sizeof(line), &invalid) < 0,
           "invalid outgoing address is rejected by formatter");
    expect(!appendStoredMessageToFile(&fixture.paths(), &invalid),
           "invalid outgoing address is not appended");
    expect(readFile(fixture.current()) == before,
           "invalid address does not evict the oldest row");

    invalid = makeMessage(STORED_MESSAGE_COUNT_MAX);
    invalid.timestamp = 2147483648L;
    expect(!appendStoredMessageToFile(&fixture.paths(), &invalid),
           "out-of-range timestamp is not appended");
    invalid = makeMessage(STORED_MESSAGE_COUNT_MAX);
    invalid.readFlag = 2;
    expect(!appendStoredMessageToFile(&fixture.paths(), &invalid),
           "invalid read flag is not appended");
    invalid = makeMessage(STORED_MESSAGE_COUNT_MAX);
    memset(invalid.text, 'x', sizeof(invalid.text));
    expect(!appendStoredMessageToFile(&fixture.paths(), &invalid),
           "unterminated outgoing text is not appended");
    expect(readFile(fixture.current()) == before,
           "all invalid outgoing rows preserve the original store");
}

void testStagedAppendFailurePreservesOriginal(Fixture &fixture) {
    const int counts[] = {0, 1, STORED_MESSAGE_COUNT_MAX - 1};
    for (int count : counts) {
        fixture.reset();
        if (count > 0) appendRange(fixture, 0, count - 1);
        const std::string before = readFile(fixture.current());
        struct rlimit originalLimit;
        expect(getrlimit(RLIMIT_FSIZE, &originalLimit) == 0,
               "read file-size limit");
        struct rlimit limited = originalLimit;
        limited.rlim_cur = before.size() + 8;
        void (*previousHandler)(int) = signal(SIGXFSZ, SIG_IGN);
        bool limitSet = setrlimit(RLIMIT_FSIZE, &limited) == 0;
        bool appendResult = true;
        if (limitSet) {
            StoredMessage extra = makeMessage(1000, std::string(200, 'x'));
            appendResult = appendStoredMessageToFile(&fixture.paths(), &extra);
        }
        setrlimit(RLIMIT_FSIZE, &originalLimit);
        signal(SIGXFSZ, previousHandler);
        expect(limitSet, "inject staged-append file-size failure");
        expect(!appendResult, "failed staged append reports failure");
        expect(readFile(fixture.current()) == before,
               "failed staged append preserves original bytes");
        expect(!fileExists(fixture.temporary()),
               "failed staged append removes its temporary file");
    }
}

void testRecoveryFailureDoesNotMutateBackup(Fixture &fixture) {
    fixture.reset();
    const std::string backupContent = canonicalRow(makeMessage(42));
    expect(writeFile(fixture.backup(), backupContent), "write backup for failed restore");
    remove(fixture.current().c_str());
    const std::string missingCurrent = fixture.temporary() + "-missing/messages.csv";
    StoredMessageFilePaths failingPaths = fixture.paths();
    failingPaths.currentPath = missingCurrent.c_str();
    expect(!recoverStoredMessageRewrite(&failingPaths),
           "ambiguous backup state is reported without restoration");
    StoredMessage extra = makeMessage(99);
    expect(!appendStoredMessageToFile(&failingPaths, &extra),
           "append aborts after recovery failure");
    expect(readFile(fixture.backup()) == backupContent,
           "failed recovery preserves the only backup");
    expect(!fileExists(missingCurrent),
           "failed recovery does not create a replacement current file");
}

void testMaximumEscapedText(Fixture &fixture) {
    fixture.reset();
    StoredMessage message = makeMessage(7, std::string(STORED_MESSAGE_TEXT_MAX - 1, '\\'));
    const std::string row = canonicalRow(message);
    expect(row.size() < STORED_MESSAGE_ROW_MAX, "worst-case escaped row fits row buffer");
    expect(appendStoredMessageToFile(&fixture.paths(), &message),
           "maximum escaped message append succeeds");
    std::vector<StoredMessage> messages = readValidMessages(fixture.current());
    expect(messages.size() == 1 &&
               strcmp(messages[0].text, message.text) == 0,
           "maximum escaped message round-trips without truncation");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "usage: message_store_test TEMP_DIRECTORY\n";
        return 2;
    }
    Fixture fixture(argv[1]);
    testRollingLimit(fixture);
    testOversizedMigration(fixture);
    testValidIndexReadAndDelete(fixture);
    testFailurePreservesOriginal(fixture);
    testRecoveryRejectsAmbiguityAndExplicitReset(fixture);
    testActiveRestoreValidation(fixture);
    testCompaction(fixture);
    testInvalidOutgoingMessages(fixture);
    testStagedAppendFailurePreservesOriginal(fixture);
    testRecoveryFailureDoesNotMutateBackup(fixture);
    testMaximumEscapedText(fixture);
    if (failures == 0) std::cout << "All message-store behavior tests passed\n";
    return failures == 0 ? 0 : 1;
}
