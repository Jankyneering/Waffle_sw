#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <iostream>
#include <string>

#include "spiffs_alias_shim.h"
#include "messageStore.h"

namespace {

int failures = 0;

const char *currentPath = "/messages.csv";
const char *temporaryPath = "/messages.temp";
const char *backupPath = "/messages.backup";
const char *restorePath = "/messages.restore";

StoredMessageFilePaths paths = {
    currentPath, temporaryPath, backupPath, restorePath
};

void expect(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        failures++;
    }
}

std::string row(int address) {
    StoredMessage message = {};
    message.address = address;
    message.rssi = -69;
    message.timestamp = 1700000000L + address;
    snprintf(message.text, sizeof(message.text), "message-%d", address);
    char line[STORED_MESSAGE_ROW_MAX];
    int length = formatStoredMessage(line, sizeof(line), &message);
    expect(length > 0, "fixture row formats");
    return std::string(line, length > 0 ? static_cast<size_t>(length) : 0);
}

void expectDeletedRead(const char *path) {
    struct stat st;
    expect(waffleShimStat(path, &st) == 0,
           "deleted SPIFFS object still has a visible index header");
    FILE *input = waffleShimFopen(path, "rb");
    expect(input != nullptr, "deleted SPIFFS object can still be opened by name");
    if (input == nullptr) return;
    char buffer[16];
    errno = 0;
    const size_t count = waffleShimFread(buffer, 1, sizeof(buffer), input);
    expect(count == 0, "deleted SPIFFS object returns no payload");
    expect(waffleShimFerror(input) != 0, "deleted SPIFFS object sets the read error");
    expect(errno == ENOENT, "deleted SPIFFS object reports ENOENT");
    waffleShimFclose(input);
}

void expectEmptyCurrent() {
    expect(waffleShimExists(currentPath) == 1, "reset recreates current");
    expect(waffleShimExists(temporaryPath) == 0, "reset removes temporary");
    expect(waffleShimExists(backupPath) == 0, "reset removes backup");
    expect(waffleShimExists(restorePath) == 0, "reset removes restore");
    const char *data = waffleShimData(currentPath);
    expect(data != nullptr && data[0] == 0, "reset current is empty");
}

void testCurrentBackupAliasWithIndependentTemp() {
    waffleShimReset();
    waffleShimCreate("/config.json", "config");
    waffleShimCreate("/ringtones.json", "ringtones");
    const std::string oldRow = row(42);
    const std::string newRow = row(43);
    waffleShimCreate(currentPath, oldRow.c_str());       // object 1
    waffleShimCreate("/decoy", "decoy");                // object 2
    waffleShimAlias(backupPath, currentPath);            // object 1 alias
    waffleShimAlias(restorePath, currentPath);           // object 1 alias
    waffleShimCreate(temporaryPath, newRow.c_str());     // object 3
    expect(waffleShimSameObject(currentPath, backupPath) == 1 &&
               waffleShimSameObject(currentPath, restorePath) == 1,
           "primary fixture has current/backup/restore aliases");
    expect(waffleShimSameObject(currentPath, temporaryPath) == 0,
           "primary fixture has independent newer temp");

    expect(!recoverStoredMessageRewrite(&paths),
           "current/backup/temp ambiguity is rejected without cleanup");
    expect(waffleShimExists(currentPath) == 1 &&
               waffleShimExists(backupPath) == 1 &&
               waffleShimExists(temporaryPath) == 1 &&
               waffleShimExists(restorePath) == 1,
           "failed recovery leaves every alias for explicit policy");
    expect(resetStoredMessageStore(&paths), "primary alias fixture resets");
    expectEmptyCurrent();
    expect(strcmp(waffleShimData("/config.json"), "config") == 0,
           "message reset preserves config");
    expect(strcmp(waffleShimData("/ringtones.json"), "ringtones") == 0,
           "message reset preserves ringtones");

    StoredMessage message = {};
    message.address = 99;
    message.rssi = -50;
    message.timestamp = 1700000099L;
    strcpy(message.text, "after-reset");
    expect(appendStoredMessageToFile(&paths, &message),
           "store accepts a new message immediately after alias reset");
    expect(strstr(waffleShimData(currentPath), "after-reset") != nullptr,
           "new post-reset message is readable");
}

void testCurrentTempAliasWithoutBackup() {
    waffleShimReset();
    const std::string oldRow = row(7);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimAlias(temporaryPath, currentPath);
    waffleShimSetDataDeleted(currentPath, 1);
    expectDeletedRead(temporaryPath);
    expect(!recoverStoredMessageRewrite(&paths),
           "current/temp alias is rejected even without backup");
    expect(resetStoredMessageStore(&paths), "current/temp alias resets");
    expectEmptyCurrent();
}

void testCurrentOnlyDeletedData() {
    waffleShimReset();
    const std::string oldRow = row(8);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimSetDataDeleted(currentPath, 1);
    expectDeletedRead(currentPath);
    expect(!recoverStoredMessageRewrite(&paths),
           "current-only read ENOENT is not treated as an empty store");
    expect(waffleShimExists(currentPath) == 1,
           "read failure does not silently remove the header");
    expect(resetStoredMessageStore(&paths), "current-only read failure resets");
    expectEmptyCurrent();
}

void testRemoveAliasControl() {
    waffleShimReset();
    const std::string oldRow = row(9);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimAlias(backupPath, currentPath);
    expect(waffleShimRemove(backupPath) == 0, "control removes one alias");
    expect(waffleShimExists(currentPath) == 1,
           "control leaves the other alias header visible");
    expectDeletedRead(currentPath);
    expect(resetStoredMessageStore(&paths), "control alias can be explicitly reset");
    expectEmptyCurrent();
}

void testAliasedRestoreCommitCannotReportSuccess() {
    waffleShimReset();
    const std::string oldRow = row(14);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimAlias(restorePath, currentPath);
    expect(waffleShimSameObject(currentPath, restorePath) == 1,
           "restore commit fixture starts with aliased names");
    expect(!commitStoredMessageStagedFile(&paths, restorePath),
           "aliased restore commit fails instead of acknowledging deleted data");
    expect(waffleShimExists(restorePath) == 1,
           "failed aliased commit leaves the staged name for reset");
    expect(!recoverStoredMessageRewrite(&paths),
           "failed aliased commit remains ambiguous on recovery");
    expect(resetStoredMessageStore(&paths), "failed aliased commit resets cleanly");
    expectEmptyCurrent();
}

void testEmptyAliasedRestoreCommitIsSafe() {
    waffleShimReset();
    waffleShimCreate(currentPath, "");
    waffleShimAlias(restorePath, currentPath);
    expect(waffleShimSameObject(currentPath, restorePath) == 1,
           "empty restore commit fixture starts with aliased names");
    expect(commitStoredMessageStagedFile(&paths, restorePath),
           "empty aliased restore commits an independent empty current");
    expect(waffleShimExists(restorePath) == 0,
           "empty aliased restore cleanup removes the old staged name");
    expect(waffleShimNameCount(currentPath) == 1,
           "empty commit leaves one independent current name");
    const char *data = waffleShimData(currentPath);
    expect(data != nullptr && data[0] == 0, "empty commit preserves empty contents");
    expect(recoverStoredMessageRewrite(&paths),
           "empty committed current is clean and readable");
}

void testStagedRemovalFailureIsReported() {
    waffleShimReset();
    const std::string oldRow = row(15);
    const std::string newRow = row(16);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimCreate(temporaryPath, newRow.c_str());
    waffleShimFailRemoves(temporaryPath, 1);
    expect(!commitStoredMessageStagedFile(&paths, temporaryPath),
           "staged removal failure is reported even when current is readable");
    waffleShimFailRemoves(nullptr, 0);
    expect(waffleShimExists(temporaryPath) == 1,
           "failed staged removal leaves the staged name");
    expect(strcmp(waffleShimData(currentPath), newRow.c_str()) == 0,
           "cleanup failure fixture has the copied current bytes");
    expect(!recoverStoredMessageRewrite(&paths),
           "remaining staged name forces explicit recovery");
    expect(resetStoredMessageStore(&paths), "cleanup failure state resets cleanly");
    expectEmptyCurrent();
}

void testInterruptedCopyLeavesResettableState() {
    waffleShimReset();
    const std::string oldRow = row(10);
    const std::string newRow = row(11);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimCreate(temporaryPath, newRow.c_str());
    expect(waffleShimSameObject(currentPath, temporaryPath) == 0,
           "copy fixture starts with independent objects");
    waffleShimFailWrites(currentPath, 100);
    expect(!commitStoredMessageStagedFile(&paths, temporaryPath),
           "injected destination write failure is reported");
    waffleShimFailWrites(nullptr, 0);
    expect(waffleShimExists(temporaryPath) == 1,
           "failed copy retains the independent staged copy");
    expect(!recoverStoredMessageRewrite(&paths),
           "interrupted copy is ambiguous on the next recovery");
    expect(resetStoredMessageStore(&paths), "interrupted copy resets cleanly");
    expectEmptyCurrent();
}

void testSuccessfulCopyDoesNotCreateAlias() {
    waffleShimReset();
    const std::string oldRow = row(12);
    const std::string newRow = row(13);
    waffleShimCreate(currentPath, oldRow.c_str());
    waffleShimCreate(temporaryPath, newRow.c_str());
    expect(commitStoredMessageStagedFile(&paths, temporaryPath),
           "independent staged copy commits successfully");
    expect(waffleShimExists(temporaryPath) == 0,
           "successful commit consumes only the staged name");
    expect(waffleShimNameCount(currentPath) == 1,
           "successful commit leaves one current object name");
    expect(strcmp(waffleShimData(currentPath), newRow.c_str()) == 0,
           "successful commit copies the complete staged bytes");
    expect(recoverStoredMessageRewrite(&paths),
           "successful copy leaves a clean recoverable current");
}

}  // namespace

int main() {
    testCurrentBackupAliasWithIndependentTemp();
    testCurrentTempAliasWithoutBackup();
    testCurrentOnlyDeletedData();
    testRemoveAliasControl();
    testAliasedRestoreCommitCannotReportSuccess();
    testEmptyAliasedRestoreCommitIsSafe();
    testStagedRemovalFailureIsReported();
    testInterruptedCopyLeavesResettableState();
    testSuccessfulCopyDoesNotCreateAlias();
    if (failures == 0) std::cout << "All SPIFFS alias regression tests passed\n";
    return failures == 0 ? 0 : 1;
}
