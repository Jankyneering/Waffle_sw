import csv
import csv
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIB_DIR = ROOT / "waffle_platformio" / "lib" / "messageStore"
MAIN = ROOT / "waffle_platformio" / "src" / "main.cpp"
UI_HEADER = ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.h"
UI_SOURCE = ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.cpp"
HOST_DIR = ROOT / "tests" / "host"


def host_cxx_command():
    compiler = next(
        (shutil.which(name) for name in ("c++", "g++", "clang++") if shutil.which(name)),
        None,
    )
    if compiler:
        return [compiler]
    zig = shutil.which("zig") or next(
        iter(sorted((ROOT / ".venv").glob("lib/python*/site-packages/ziglang/zig"))),
        None,
    )
    return [zig, "c++"] if zig else []


class MessageStoreBehaviorTests(unittest.TestCase):
    def test_rolling_capacity_edits_failures_and_recovery(self):
        command = host_cxx_command()
        self.assertTrue(command, "A host C++ compiler or Zig is required")
        with tempfile.TemporaryDirectory(prefix="waffle-message-store-") as temporary:
            executable = Path(temporary) / "message_store_test"
            compiled = subprocess.run(
                [
                    *command,
                    "-std=c++11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{LIB_DIR}",
                    str(LIB_DIR / "messageStore.cpp"),
                    str(ROOT / "tests" / "host" / "message_store_test.cpp"),
                    "-o",
                    str(executable),
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run(
                [str(executable), temporary],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("All message-store behavior tests passed", result.stdout)

    def test_spiffs_shared_object_alias_regression(self):
        command = host_cxx_command()
        self.assertTrue(command, "A host C++ compiler or Zig is required")
        shim = HOST_DIR / "spiffs_alias_shim.h"
        with tempfile.TemporaryDirectory(prefix="waffle-message-alias-") as temporary:
            build = Path(temporary)
            common = [
                *command,
                "-std=c++11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-D_GNU_SOURCE",
                f"-I{LIB_DIR}",
                f"-I{HOST_DIR}",
            ]
            objects = []
            compilations = [
                (
                    "messageStore.o",
                    [
                        "-include",
                        str(shim),
                        "-c",
                        str(LIB_DIR / "messageStore.cpp"),
                    ],
                ),
                (
                    "alias_test.o",
                    ["-c", str(HOST_DIR / "message_store_alias_test.cpp")],
                ),
                (
                    "shim.o",
                    ["-c", str(HOST_DIR / "spiffs_alias_shim.cpp")],
                ),
            ]
            for output, arguments in compilations:
                object_path = build / output
                compiled = subprocess.run(
                    [*common, *arguments, "-o", str(object_path)],
                    cwd=ROOT,
                    check=False,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(
                    compiled.returncode, 0, compiled.stdout + compiled.stderr
                )
                objects.append(str(object_path))
            executable = build / "message_store_alias_test"
            linked = subprocess.run(
                [*command, *objects, "-o", str(executable)],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(linked.returncode, 0, linked.stdout + linked.stderr)
            result = subprocess.run(
                [str(executable)],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("All SPIFFS alias regression tests passed", result.stdout)


class MessageStoreIntegrationTests(unittest.TestCase):
    def test_spiffs_capacity_has_rotation_and_overhead_reserve(self):
        header = (LIB_DIR / "messageStore.h").read_text()
        count = int(re.search(r"#define STORED_MESSAGE_COUNT_MAX (\d+)", header).group(1))
        row_size = int(re.search(r"#define STORED_MESSAGE_ROW_MAX (\d+)", header).group(1))
        self.assertEqual(count, 256)
        rows = [
            [value.strip() for value in row]
            for row in csv.reader(
                (ROOT / "waffle_platformio" / "partitions.csv").read_text().splitlines()
            )
            if row and not row[0].lstrip().startswith("#")
        ]
        spiffs = next(row for row in rows if row[0] == "spiffs")
        partition_size = int(spiffs[4], 0)
        # Three worst-case copies are conservative: normal rotation needs two.
        # Reserve another 25% for SPIFFS page/object overhead and other data.
        self.assertLessEqual(3 * count * row_size * 5 // 4, partition_size)

    def test_firmware_exposes_all_rows_and_uses_streamed_library_edits(self):
        main = MAIN.read_text()
        ui_header = UI_HEADER.read_text()
        self.assertIn("#define UI_MSG_LIST_SIZE 256", ui_header)
        self.assertIn(
            "static_assert(UI_MSG_LIST_SIZE == STORED_MESSAGE_COUNT_MAX", main
        )
        self.assertNotIn("msgLines[", main)
        self.assertIn("appendStoredMessageToFile(&messageFilePaths, &stored)", main)
        self.assertIn("recoverStoredMessageRewrite(&messageFilePaths)", main)
        self.assertIn("msgRestoreCount >= STORED_MESSAGE_COUNT_MAX", main)
        self.assertIn("msgFileIndices[uiIndex] = validIndex;", main)
        self.assertNotIn("msgFileIndices[uiIndex] = rawIndex;", main)
        self.assertEqual(main.count("rewriteStoredMessageInFile("), 4)

    def test_recovery_generation_and_serial_guards(self):
        main = MAIN.read_text()
        ui_source = UI_SOURCE.read_text()
        self.assertIn("compactStoredMessageStore(&messageFilePaths)", main)
        self.assertIn("commitStoredMessageStagedFile(&messageFilePaths, MSG_RESTORE_FILE)", main)
        self.assertIn("static bool cancelMessageRestoreForMutation()", main)
        self.assertIn("if (!cancelMessageRestoreForMutation())", main)
        self.assertIn("resetStoredMessageStore(&messageFilePaths)", main)
        self.assertIn("!ensureMessageStoreReady()", main)
        self.assertIn("ensureSpiffsRegistered()", main)
        self.assertIn("const bool recovered = recoverMessageStore();", main)
        self.assertIn("MSG_RESTORE_ABORT", main)
        self.assertIn("MSG_RESTORE_IDLE_TIMEOUT_US", main)
        self.assertIn("recoverMessageStoreForRestoreCommit()", main)
        self.assertIn("xSemaphoreCreateRecursiveMutexStatic", main)
        self.assertIn("messageStoreGeneration++;", main)
        self.assertIn("stored.storeGeneration = messageStoreGeneration;", main)
        self.assertIn("activeNotification.storeGeneration != messageStoreGeneration", main)
        self.assertIn("void UIHandler::cancelMessagePopup()", ui_source)
        self.assertIn("ERR:Storage not ready", main)
        self.assertIn('xTaskCreate(vSerialTask, "SerialTask", 8192', main)
        self.assertIn("parseMessageIndex(cmd + 11", main)
        self.assertIn("parseMessageReadState(end, &readState, &end)", main)
        self.assertIn("checkMessageGenerationArgument(end)", main)
        self.assertIn("ERR:Stale message index\\n", main)
        self.assertIn("ERR:Invalid generation\\n", main)
        self.assertEqual(main.count('serialWriteMessageStoreMarker("MSGS_END")'), 4)
        self.assertIn("FILE *output = fopen(MSG_TEMP_FILE, \"w\")", main)
        self.assertIn(
            "return commitStoredMessageStagedFile(&messageFilePaths, MSG_TEMP_FILE);",
            main,
        )
        self.assertNotIn('fopen(MSG_FILE, "w")', main)
        self.assertIn("actionGeneration != messageStoreGeneration", main)
        self.assertNotIn("atoi(cmd + 11)", main)
        self.assertNotIn("atoi(cmd + 9)", main)
        self.assertGreaterEqual(main.count("noteMessageStoreChanged();"), 7)

    def test_recovery_and_generation_follow_the_completed_index_map(self):
        main = MAIN.read_text()
        helper = main.split("static bool recoverMessageStoreForAction()", 1)[1].split(
            "#if defined(SX1262)", 1
        )[0]
        self.assertLess(
            helper.index("loadMessageSummaries();"),
            helper.index("noteMessageStoreChanged();"),
        )
        self.assertIn("if (msgRestoreActive)", helper)
        self.assertIn("if (!ensureMessageStoreReady()) return false;", helper)
        self.assertIn("if (!recoverMessageRewrite())", helper)
        self.assertIn("if (!resetMessageStoreFiles())", helper)
        self.assertIn("const int loadResult = loadMessageSummaries();", helper)
        self.assertIn("return loadResult >= 0;", helper)
        self.assertGreaterEqual(main.count("recoverMessageStoreForAction()"), 8)
        self.assertNotRegex(
            main,
            r"noteMessageStoreChanged\(\);\s*loadMessageSummaries\(",
        )
        self.assertIn("if (ferror(f)) return failMessageSummaryLoad", main)
        self.assertIn("if (fseek(f, 0, SEEK_SET) != 0)", main)
        self.assertIn("if (fclose(f) != 0) return failMessageSummaryLoad", main)
        send = main.split("static void serialSendStoredMessages()", 1)[1].split(
            "static bool trailingSpacesOnly", 1
        )[0]
        self.assertLess(
            send.index("recoverMessageStoreForAction()"),
            send.index('serialWriteMessageStoreMarker("MSGS_BEGIN")'),
        )

    def test_summary_validity_latch_retries_failed_rebuild(self):
        main = MAIN.read_text()
        self.assertIn("static bool messageSummariesValid = false;", main)
        failure = main.split("static int failMessageSummaryLoad(", 1)[1].split(
            "// Load message summaries", 1
        )[0]
        self.assertIn("messageSummariesValid = false;", failure)
        loader = main.split("static int loadMessageSummaries(int *listedCount) {", 1)[1].split(
            "static int mapMessageFileIndex", 1
        )[0]
        self.assertEqual(loader.count("messageSummariesValid = true;"), 3)
        helper = main.split("static bool recoverMessageStoreForAction()", 1)[1].split(
            "#if defined(SX1262)", 1
        )[0]
        self.assertIn("if (!messageSummariesValid)", helper)
        self.assertIn("messageSummariesValid = false;", helper)
        self.assertLess(
            helper.index("loadMessageSummaries();"),
            helper.index("noteMessageStoreChanged();"),
        )
        self.assertIn("return loadResult >= 0;", helper)

    def test_failed_mutations_and_restore_abort_invalidate_state(self):
        main = MAIN.read_text()
        self.assertNotIn("if (storeOk) noteMessageStoreChanged();", main)
        self.assertNotIn(
            "if (result == STORED_MESSAGE_REWRITE_OK) noteMessageStoreChanged();",
            main,
        )
        restore = main.split("static bool serialHandleMessageRestoreCommand", 1)[1].split(
            "static void serialWriteMessageStoreMarker", 1
        )[0]
        self.assertIn("MSG_RESTORE_ABORT", restore)
        self.assertIn("recoverMessageStoreForRestoreCommit()", restore)
        self.assertLess(
            restore.index("loadMessageSummaries();"),
            restore.index("if (!committed)"),
        )
        self.assertLess(
            restore.index("noteMessageStoreChanged();"),
            restore.index("if (!committed)"),
        )
        action = main.split("static bool recoverMessageStoreForAction()", 1)[1].split(
            "#if defined(SX1262)", 1
        )[0]
        self.assertLess(
            action.index("if (msgRestoreActive)"),
            action.index("if (!recoverMessageRewrite())"),
        )
        self.assertIn("messageStoreReady = false;", action)

    def test_on_demand_recovery_publishes_before_returning(self):
        main = MAIN.read_text()
        ensure = main.split("static bool ensureMessageStoreReady() {", 1)[1].split(
            "static bool recoverMessageStoreForRestoreCommit() {", 1
        )[0]
        self.assertLess(
            ensure.index("recoverMessageStore()"),
            ensure.index("loadMessageSummaries();"),
        )
        self.assertLess(
            ensure.index("loadMessageSummaries();"),
            ensure.index("noteMessageStoreChanged();"),
        )
        self.assertIn("if (!recovered || loadResult < 0)", ensure)

    def test_boot_publishes_one_complete_storage_state(self):
        main = MAIN.read_text()
        boot = main.split("void app_main()", 1)[1]
        self.assertLess(
            boot.index("ensureSpiffsRegistered()"),
            boot.index("readConfig();"),
        )
        self.assertLess(
            boot.index("readConfig();"),
            boot.index("loadMessageSummaries();"),
        )
        self.assertLess(
            boot.index("loadMessageSummaries();"),
            boot.index("noteMessageStoreChanged();"),
        )
        self.assertIn("Keep storage clients", boot)

    def test_notification_generation_checks_use_the_store_lock(self):
        main = MAIN.read_text()
        for signature in (
            "static bool submitMessageNotification(",
            "static bool takeMessageNotification(",
        ):
            function = main.split(signature, 1)[1].split("\n}", 1)[0]
            self.assertLess(
                function.index("MessageStoreLock storeLock;"),
                function.index("xSemaphoreTake(notificationMutex"),
            )
        self.assertIn("notification.storeGeneration == messageStoreGeneration", main)
        self.assertIn("activeNotification.sequence == notification.sequence", main)
        self.assertIn("activeNotification.storeGeneration == messageStoreGeneration", main)


if __name__ == "__main__":
    unittest.main()
