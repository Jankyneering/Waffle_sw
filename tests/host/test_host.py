import ast
import importlib.util
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
WEBUI = ROOT / "tools" / "webserial_config.html"
WORKFLOW = ROOT / ".github" / "workflows" / "build-release.yml"
WORKFLOWS = ROOT / ".github" / "workflows"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


manifest = load_module("build_release_manifest", ROOT / "tools" / "build_release_manifest.py")
webui_server = load_module("serve_webui", ROOT / "tools" / "serve_webui.py")


class ReleaseToolTests(unittest.TestCase):
    def test_python_sources_parse(self):
        paths = list((ROOT / "tools").glob("*.py")) + list((ROOT / "tests" / "host").glob("*.py"))
        for path in paths:
            with self.subTest(path=path.relative_to(ROOT)):
                ast.parse(path.read_text(), filename=str(path))

    def test_checked_in_factory_data_is_clean(self):
        manifest.validate_factory_defaults()

    def test_factory_validator_rejects_private_data(self):
        with tempfile.TemporaryDirectory() as temporary:
            data_dir = Path(temporary) / "data"
            shutil.copytree(manifest.DATA_DIR, data_dir)
            config_path = data_dir / "config.json"
            config = json.loads(config_path.read_text())
            config["NTFY_PASS"] = "secret"
            config_path.write_text(json.dumps(config))
            with self.assertRaisesRegex(ValueError, "NTFY_PASS"):
                manifest.validate_factory_defaults(data_dir)

            config["NTFY_PASS"] = ""
            config_path.write_text(json.dumps(config))
            (data_dir / "messages.csv").write_text("private message\n")
            with self.assertRaisesRegex(ValueError, "messages.csv"):
                manifest.validate_factory_defaults(data_dir)

    def test_factory_validator_rejects_unknown_fields(self):
        for target in ("config", "ADDRESSES", "WIFI_NETWORKS", "LOGGERS", "ringtones", "CUSTOM_RINGTONES"):
            with self.subTest(target=target), tempfile.TemporaryDirectory() as temporary:
                data_dir = Path(temporary) / "data"
                shutil.copytree(manifest.DATA_DIR, data_dir)
                config_path = data_dir / "config.json"
                ringtones_path = data_dir / "ringtones.json"
                config = json.loads(config_path.read_text())
                ringtones = json.loads(ringtones_path.read_text())
                if target == "config":
                    config["PUSH_PASS"] = "secret"
                elif target == "ADDRESSES":
                    config["ADDRESSES"][0]["rn"] = "legacy name"
                elif target == "WIFI_NETWORKS":
                    config["WIFI_NETWORKS"][0]["legacy"] = "secret"
                elif target == "LOGGERS":
                    config["LOGGERS"]["LEGACY"] = True
                elif target == "ringtones":
                    ringtones["LEGACY"] = {"secret": True}
                else:
                    ringtones["CUSTOM_RINGTONES"][0]["notes"] = [{"n": 60, "d": 100, "secret": True}]
                config_path.write_text(json.dumps(config))
                ringtones_path.write_text(json.dumps(ringtones))
                with self.assertRaisesRegex(ValueError, "unknown keys"):
                    manifest.validate_factory_defaults(data_dir)

    def test_factory_validator_requires_repeater_name_sync_default(self):
        for value in (7, -1, 2097152, "8", None):
            with self.subTest(value=value), tempfile.TemporaryDirectory() as temporary:
                data_dir = Path(temporary) / "data"
                shutil.copytree(manifest.DATA_DIR, data_dir)
                config_path = data_dir / "config.json"
                config = json.loads(config_path.read_text())
                if value is None:
                    del config["REPEATER_NAME_SYNC_RIC"]
                else:
                    config["REPEATER_NAME_SYNC_RIC"] = value
                config_path.write_text(json.dumps(config))
                with self.assertRaisesRegex(ValueError, "REPEATER_NAME_SYNC_RIC"):
                    manifest.validate_factory_defaults(data_dir)

    def test_every_channel_invokes_factory_validation_before_packaging(self):
        versions = {
            "alpha": "alpha-feature-20261229-184024",
            "nightly": "nightly-20261229-184024",
            "release": "v0.0.1",
        }
        for channel, version in versions.items():
            with self.subTest(channel=channel):
                argv = [
                    "build_release_manifest.py",
                    "--version", version,
                    "--built-at", "2026-12-29T18:40:24Z",
                    "--commit", "0" * 40,
                    "--repository", "Jankyneering/Waffle_sw",
                    "--channel", channel,
                ]
                with mock.patch.object(sys, "argv", argv), mock.patch.object(
                    manifest, "validate_factory_defaults",
                    side_effect=ValueError("factory data rejected"),
                ) as validator:
                    with self.assertRaisesRegex(ValueError, "factory data rejected"):
                        manifest.main()
                    validator.assert_called_once_with()

    def test_validate_only_stops_before_reading_artifacts(self):
        versions = {
            "alpha": ("alpha-feature-20261229-184024", "lolin-s3-mini-sx1278-debug"),
            "nightly": ("nightly-20261229-184024", "lolin-s3-mini-sx1278-debug"),
            "release": ("v0.0.1", "lolin-s3-mini-sx1278-release"),
        }
        for channel, (version, environment) in versions.items():
            with self.subTest(channel=channel), tempfile.TemporaryDirectory() as temporary:
                argv = [
                    "build_release_manifest.py",
                    "--version", version,
                    "--built-at", "2026-12-29T18:40:24Z",
                    "--commit", "0" * 40,
                    "--repository", "Jankyneering/Waffle_sw",
                    "--environment", environment,
                    "--channel", channel,
                    "--validate-only",
                ]
                with mock.patch.object(sys, "argv", argv), mock.patch.object(
                    manifest, "ROOT", Path(temporary) / "missing"
                ), mock.patch.object(manifest, "validate_factory_defaults") as validator:
                    manifest.main()
                    validator.assert_called_once_with()

    def test_channel_tag_patterns(self):
        valid = {
            "alpha": ("alpha-20261229-184024", "alpha-vibe-gitflow-qol-20261229-184024"),
            "nightly": ("nightly-20261229-184024", "rc-20261229-184024"),
            "release": ("v0.0.1", "v1.2.3-rc.1", "v1.2.3+build.5"),
        }
        for channel, versions in valid.items():
            for version in versions:
                with self.subTest(channel=channel, version=version):
                    self.assertIsNotNone(re.fullmatch(manifest.VERSION_PATTERNS[channel], version))
                    self.assertIsNotNone(webui_server.TAG_PATTERN.fullmatch(version))
        for channel, version in (
            ("alpha", "alpha-_foo-20261229-184024"),
            ("nightly", "nightly-20261299-999999-extra"),
            ("release", "0.0.1"),
        ):
            with self.subTest(channel=channel, version=version):
                self.assertIsNone(re.fullmatch(manifest.VERSION_PATTERNS[channel], version))
                self.assertIsNone(webui_server.TAG_PATTERN.fullmatch(version))

    def test_workflow_branch_sanitizer_matches_packaging_grammar(self):
        workflow = WORKFLOW.read_text()
        scripts = re.findall(r"sed -E '([^']+)'", workflow)
        sanitizer = next((script for script in scripts if "A-Za-z0-9_.-" in script), None)
        self.assertIsNotNone(sanitizer)
        for branch in ("_foo", ".foo", "foo_", "vibe/gitflow-qol", "---", "valid-branch"):
            with self.subTest(branch=branch):
                result = subprocess.run(
                    ["sed", "-E", sanitizer],
                    input=branch,
                    text=True,
                    capture_output=True,
                    check=True,
                )
                sanitized = result.stdout or "feature"
                version = f"alpha-{sanitized}-20261229-184024"
                self.assertIsNotNone(re.fullmatch(manifest.VERSION_PATTERNS["alpha"], version))

    def test_workflow_run_blocks_have_valid_bash_syntax(self):
        checked = 0
        for path in WORKFLOWS.glob("*.yml"):
            lines = path.read_text().splitlines()
            index = 0
            while index < len(lines):
                if lines[index].strip() != "run: |":
                    index += 1
                    continue
                parent_indent = len(lines[index]) - len(lines[index].lstrip())
                index += 1
                block = []
                while index < len(lines):
                    line = lines[index]
                    indent = len(line) - len(line.lstrip())
                    if line.strip() and indent <= parent_indent:
                        break
                    block.append(line[parent_indent + 2:] if line.strip() else "")
                    index += 1
                script = re.sub(r"\$\{\{[^}]+\}\}", "EXPR", "\n".join(block))
                with self.subTest(workflow=path.name, block=checked):
                    subprocess.run(["bash", "-n"], input=script, text=True, check=True)
                checked += 1
        self.assertGreater(checked, 0)

    def test_workflow_credentials_and_packaging_preflight(self):
        workflow = WORKFLOW.read_text()
        self.assertIn("persist-credentials: false", workflow)
        self.assertIn("--validate-only", workflow)
        self.assertLess(
            workflow.index("Check packaging tool channel support"),
            workflow.index("Run host tests"),
        )
        self.assertLess(
            workflow.index("Run host tests"),
            workflow.index("Install PlatformIO"),
        )
        self.assertIn("python tests/host/run_tests.py", workflow)

    def test_workflow_channel_targets(self):
        alpha = (WORKFLOWS / "alpha.yml").read_text()
        nightly = (WORKFLOWS / "nightly-alpha.yml").read_text()
        release = (WORKFLOWS / "release.yml").read_text()
        self.assertIn("channel: alpha", alpha)
        self.assertIn("channel: nightly", nightly)
        self.assertIn("ref: dev", nightly)
        self.assertIn("channel: release", release)
        self.assertIn("environment: lolin-s3-mini-sx1278-release", release)


class WebUiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.html = WEBUI.read_text()

    def test_custom_command_form_uses_existing_serial_guard(self):
        for element_id in ("customCommandForm", "customCommand"):
            self.assertEqual(self.html.count(f'id="{element_id}"'), 1)
        self.assertLess(self.html.index('id="customCommandForm"'), self.html.index('id="log"'))
        self.assertIn('maxlength="4095"', self.html)
        self.assertIn('placeholder="Custom command, e.g. VERSION"', self.html)

        handler = self.html[self.html.index("$('customCommandForm').addEventListener"):]
        self.assertIn("event.preventDefault()", handler)
        self.assertIn("input.value.trim()", handler)
        self.assertIn("new TextEncoder().encode(command).length", handler)
        self.assertIn("byteLength > SERIAL_CMD_MAX_BYTES", handler)
        self.assertIn("await sendCommand(command)", handler)
        self.assertIn("input.value = ''", handler)

    def test_release_channel_filtering_and_manifest_validation(self):
        for element_id in ("releaseChannel", "releaseSelect"):
            self.assertEqual(self.html.count(f'id="{element_id}"'), 1)
        for source in (
            "let allReleaseCache = []",
            "let releasesLoaded = false",
            "function releaseChannelFor(release)",
            "async function applyReleaseChannel()",
            "matching.slice(0, 5)",
            "releases?per_page=100",
            "const UPDATE_ENVIRONMENTS",
            "channel: releaseChannel",
            "UPDATE_ENVIRONMENTS.includes(manifest.environment)",
        ):
            self.assertIn(source, self.html)

    def test_logger_switches_are_deferred_to_config_upload(self):
        self.assertNotIn("const loggerControls", self.html)
        self.assertNotIn("LOGGERS: { [logger]", self.html)
        self.assertIn("Firmware logger switches are saved with <strong>Write to Device</strong>", self.html)
        self.assertIn("LOGGERS: {", self.html)

    def test_repeater_name_sync_control_and_upload(self):
        self.assertEqual(self.html.count('id="repeaterNameSyncRic"'), 1)
        self.assertIn('id="repeaterNameSyncRic" value="8" min="0" max="2097151"', self.html)
        self.assertIn("config.REPEATER_NAME_SYNC_RIC ?? 8", self.html)
        self.assertIn("const repeaterNameSyncRicRaw = $('repeaterNameSyncRic').value.trim()", self.html)
        self.assertIn("const repeaterNameSyncRic = Number(repeaterNameSyncRicRaw)", self.html)
        self.assertIn("repeaterNameSyncRicRaw === ''", self.html)
        self.assertIn("!Number.isInteger(repeaterNameSyncRic)", self.html)
        header = self.html.split("await send('CONFIG_BEGIN ' + JSON.stringify({", 1)[1].split("}), 'OK:BEGIN');", 1)[0]
        self.assertIn("REPEATER_NAME_SYNC_RIC: repeaterNameSyncRic", header)
        self.assertIn("They are not stored and do not trigger notifications or wake the display.", self.html)
        self.assertIn("RF-learned names expire when the RSSI bars decay", self.html)
        self.assertIn("WiFi-learned names expire on WiFi disconnect or AP loss.", self.html)

    def test_scroll_speed_control_and_upload(self):
        self.assertEqual(self.html.count('id="scrollSpeed"'), 1)
        for value in (0, 1, 2, 3):
            self.assertIn(f'<option value="{value}"', self.html)
        self.assertIn('<option value="2" selected>Fast (current default)</option>', self.html)
        self.assertIn(
            "String([0, 1, 2, 3].includes(config.SCROLL_SPEED) ? config.SCROLL_SPEED : 2)",
            self.html,
        )
        self.assertIn("const scrollSpeed = Number($('scrollSpeed').value);", self.html)
        self.assertIn("!Number.isInteger(scrollSpeed) || scrollSpeed < 0 || scrollSpeed > 3", self.html)
        header = self.html.split("await send('CONFIG_BEGIN ' + JSON.stringify({", 1)[1].split(
            "}), 'OK:BEGIN');", 1
        )[0]
        self.assertIn("SCROLL_SPEED: scrollSpeed", header)
        self.assertIn("Button-driven menu movement is unchanged.", self.html)

    def test_ric_patterns_are_edited_in_the_address_table(self):
        self.assertIn("<summary>🎵 Ringtone editor</summary>", self.html)
        self.assertNotIn("RIC notification editor", self.html)
        self.assertIn(
            "<th>Comment</th><th>Priority</th><th>Ringtone</th><th>Vibration pattern</th>",
            self.html,
        )
        for element_id in (
            "notificationRic",
            "notificationRicLabel",
            "notificationPriority",
            "notificationRingtone",
            "notificationVibration",
            "btnPreviewRingtone",
            "btnPreviewVibration",
        ):
            self.assertNotIn(f'id="{element_id}"', self.html)
        build = self.html.split("function buildAddressTable() {", 1)[1].split(
            "function getInvalidRicSlots", 1
        )[0]
        for control in ("pr", "rt", "vb"):
            self.assertIn(f'id="addr_${{i}}_{control}"', build)
            self.assertNotIn(f'type="hidden" id="addr_${{i}}_{control}"', build)
        self.assertIn("previewRicNotificationPattern(i, true)", build)
        self.assertIn("previewRicNotificationPattern(i, false)", build)
        self.assertLess(build.index('id="addr_${i}_vi"'), build.index('id="addr_${i}_bu"'))
        self.assertLess(build.index('id="addr_${i}_rt"'), build.index('id="addr_${i}_vb"'))
        refresh = self.html.split("function refreshRingtoneOptions() {", 1)[1].split(
            "function setNotificationNotesStatus", 1
        )[0]
        self.assertIn("selects.push($(`addr_${i}_rt`))", refresh)
        preview = self.html.split(
            "async function previewRicNotificationPattern(slot, ringtone) {", 1
        )[1].split("function readMidiVariableLength", 1)[0]
        self.assertIn("scheduleVibrationRumble(context, cursor, onMs)", preview)
        self.assertIn("Browser vibration preview failed; continuing with audio", preview)
        self.assertIn("Vibration rumble preview playing", preview)
        self.assertNotIn("Vibration: ${vibrationPattern.join(' / ')} ms", preview)
        rumble = self.html.split("function scheduleVibrationRumble", 1)[1].split(
            "async function previewNotificationMelody", 1
        )[0]
        self.assertIn("oscillator.type = 'sawtooth'", rumble)
        self.assertIn("oscillator.frequency.value = 70", rumble)
        self.assertEqual(self.html.count('id="ricPreviewStatus"'), 1)
        self.assertEqual(self.html.count('id="notificationPreviewStatus"'), 1)
        self.assertNotIn("refreshNotificationEditor", self.html)
        self.assertNotIn("refreshNotificationSlotList", self.html)

    def test_full_backup_message_limit_uses_one_shared_constant(self):
        self.assertEqual(self.html.count("const STORED_MESSAGE_LIMIT = 256;"), 1)
        validator = self.html.split("function validateFullBackup(backup) {", 1)[1].split(
            "function downloadFullBackup(backup)", 1
        )[0]
        self.assertIn("backup.messages.length > STORED_MESSAGE_LIMIT", validator)
        self.assertIn("at most ${STORED_MESSAGE_LIMIT} entries", validator)
        self.assertNotIn("backup.messages.length > 64", validator)
        self.assertNotIn("at most 64 entries", validator)
        self.assertEqual(self.html.count("validateFullBackup(backup);"), 2)
        self.assertIn("const SCREEN_H = 64;", self.html)
        self.assertIn("const NOTIFICATION_MELODY_MAX_NOTES = 64;", self.html)

    def test_stored_message_actions_use_generations_and_common_refresh(self):
        for element_id in (
            "btnSelectAllMessages",
            "btnClearMessageSelection",
            "btnBulkMarkRead",
            "btnBulkMarkUnread",
            "btnBulkDeleteMessages",
            "messageSelectionStatus",
            "messageActionStatus",
        ):
            self.assertEqual(self.html.count(f'id="{element_id}"'), 1)
        self.assertIn("timestamp = 0, storedIndex = null)", self.html)
        self.assertIn("if (hasStoredIndex) entry.dataset.storedIndex", self.html)
        self.assertIn("`MSG_DELETE ${index} ${generation}`", self.html)
        self.assertIn("`MSG_READ ${index} ${readState} ${generation}`", self.html)
        self.assertIn("`MSG_CLEAR ${generation}`", self.html)
        self.assertIn("operation === 'delete' ? b - a : a - b", self.html)
        self.assertIn("if (position + 1 < orderedIndices.length)", self.html)
        self.assertIn("await refreshStoredMessageList(true);", self.html)
        self.assertIn("mutateStoredMessages([], 'clear')", self.html)
        self.assertIn("parseCustomMessageMutation(command)", self.html)
        self.assertIn("runCustomMessageMutation(command, messageMutation)", self.html)
        self.assertIn("Usage: MSG_DELETE <index> [generation]", self.html)
        self.assertIn("Usage: MSG_READ <index> <0|1> [generation]", self.html)
        self.assertIn("Usage: MSG_CLEAR [generation]", self.html)
        self.assertIn("await refreshStoredMessagesFromDevice();", self.html)
        self.assertIn("const messages = messageResult.messages;", self.html)
        connect = self.html.split("async function connect() {", 1)[1].split(
            "async function disconnect()", 1
        )[0]
        self.assertIn("await refreshStoredMessagesFromDevice();", connect)
        self.assertNotIn("sendCommand('MSG_GET'", connect)
        self.assertEqual(self.html.count("sendCommand('MSG_GET'"), 1)
        self.assertIn("Clear Feed above only clears this browser view", self.html)

    def test_bulk_continuation_revalidates_generation_and_identity(self):
        self.assertIn("let lastValidatedMessageRows = [];", self.html)
        render = self.html.split("function renderStoredMessageFeed(result) {", 1)[1].split(
            "function clearFeed", 1
        )[0]
        self.assertIn(
            "messages.map((message, index) => canonicalMessageRow(message, index))", render
        )
        self.assertIn("lastValidatedMessageRows = canonicalRows;", render)
        mutation = self.html.split("async function mutateStoredMessages(indices, operation) {", 1)[1].split(
            "function parseCustomMessageMutation", 1
        )[0]
        self.assertIn("if (orderedIndices.length > 1)", mutation)
        self.assertIn("snapshotBulkContinuationTargets(orderedIndices)", mutation)
        self.assertIn("parseBulkUint32Generation(lastValidatedMessageGeneration);", self.html)
        self.assertIn("return current === 4294967295 ? 0 : current + 1;", self.html)
        self.assertIn("value > 4294967295", self.html)
        self.assertIn("targets.slice(position + 1)", self.html)
        self.assertIn("lastValidatedMessageRows[target.index] !== target.identity", self.html)
        self.assertIn("bulkContinuationTargets, position, generation", mutation)
        refresh = mutation.split("if (position + 1 < orderedIndices.length) {", 1)[1]
        self.assertLess(refresh.index("await refreshStoredMessageList(true);"), refresh.index("validateBulkContinuation("))

    def test_validated_message_stream_generations_timeouts_and_drains(self):
        self.assertIn("const MSG_GET_TOTAL_TIMEOUT_MS = 30000;", self.html)
        self.assertIn("const MSG_GET_INACTIVITY_TIMEOUT_MS = 2500;", self.html)
        self.assertIn("const MSG_GET_DRAIN_TIMEOUT_MS = 30000;", self.html)
        self.assertIn("request.writeCompleted = true;", self.html)
        self.assertIn("armMessageRequestTimers(request);", self.html)
        self.assertIn("touchMessageRequest(request);", self.html)
        self.assertIn("parseMessageBoundary(line, 'MSGS_BEGIN')", self.html)
        self.assertIn("parseMessageBoundary(line, 'MSGS_END')", self.html)
        self.assertIn("MSGS_BEGIN/MSGS_END generation mismatch", self.html)
        self.assertIn("request.messages.length >= STORED_MESSAGE_LIMIT", self.html)
        self.assertIn("request.messages.push(message);", self.html)
        self.assertIn("result.epoch !== messageViewEpoch", self.html)
        self.assertIn("await waitForMessageDrain();", self.html)
        self.assertIn("error.code !== 'MSG_REQUEST_BUSY'", self.html)
        self.assertIn("function handleMessageDrainLine(line, begin, end)", self.html)
        self.assertIn("function fenceMessageDrain(drain)", self.html)
        self.assertIn("Legacy MSG_GET stream has no generation", self.html)
        for stale in (
            "messagePollActive",
            "messagePollNextIndex",
            "messageStorageGeneration",
            "settleMessageExport",
            "Ignored invalid stored message",
        ):
            self.assertNotIn(stale, self.html)

    def test_live_events_and_writer_fences_cancel_stale_mutations(self):
        handle_line = self.html.split("function handleLine(line) {", 1)[1].split(
            "// Serialized write queue", 1
        )[0]
        self.assertEqual(handle_line.count("invalidateStoredIndicesForLiveEvent();"), 2)
        invalidation = self.html.split("function invalidateStoredIndices(reason, advanceEpoch = true) {", 1)[1].split(
            "function invalidateStoredIndicesForLiveEvent()", 1
        )[0]
        self.assertIn("messageViewEpoch += 1;", invalidation)
        self.assertIn("messageIndicesStale = true;", invalidation)
        self.assertIn("messageMutationCancelEpoch = messageViewEpoch;", invalidation)
        writer = self.html.split("function messageMutationWriteBlockReason(pending) {", 1)[1].split(
            "function settlePing(value)", 1
        )[0]
        self.assertIn("pending.epoch !== messageViewEpoch", writer)
        self.assertIn("lastValidatedMessageGeneration !== pending.generation", writer)
        self.assertIn("options.messageMutation", writer)
        self.assertGreaterEqual(writer.count("fenceError = writeFenceError();"), 3)
        self.assertLess(writer.rindex("fenceError = writeFenceError();"), writer.index("localWriter.write(payload)"))
        self.assertIn("failMessageRequest(activeMessageRequest", self.html)

    def test_flash_entry_points_share_serial_operation_guards(self):
        guard = self.html.split("function serialOperationBlockReason() {", 1)[1].split(
            "function settleMessageMutation", 1
        )[0]
        for source in (
            "messageMutationActive || messageMutationPending",
            "messageExportActive || activeMessageRequest",
            "messageStreamDrain",
            "messageRestorePending",
            "configUploadActive || configUploadPending || configExportResolve",
            "fullBackupInProgress",
        ):
            self.assertIn(source, guard)
        self.assertGreaterEqual(self.html.count("const serialBlock = serialOperationBlockReason();"), 6)
        controls = self.html.split("function updateFlashOperationControls() {", 1)[1].split(
            "function setInstallReady()", 1
        )[0]
        self.assertIn("$('btnOpenUpdate').disabled = blocked;", controls)
        self.assertIn("$('btnEraseFlash').disabled = blocked;", controls)
        self.assertIn("if (!beginFlashOperation()) return;", self.html)

    def test_tx_controls_are_absent(self):
        for identifier in (
            "POCSAG_TX",
            "POCSAG_CW",
            "POCSAG_BRIDGE_ENABLED",
            "pocsagTx",
            "pocsagBridge",
            "settlePocsagTx",
            "tab-pocsag",
        ):
            with self.subTest(identifier=identifier):
                self.assertNotIn(identifier, self.html)


class SourceTreeTests(unittest.TestCase):
    def test_s3_firmware_uses_primary_usb_serial_console(self):
        for environment in ("debug", "release"):
            with self.subTest(environment=environment):
                path = (
                    ROOT / "waffle_platformio"
                    / f"sdkconfig.lolin-s3-mini-sx1278-{environment}"
                )
                config = path.read_text()

                def value(name):
                    match = re.search(rf"^{re.escape(name)}=(.+)$", config, re.MULTILINE)
                    return match.group(1) if match else None

                for name, expected in {
                    "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG": "y",
                    "CONFIG_ESP_CONSOLE_SECONDARY_NONE": "y",
                    "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED": "y",
                    "CONFIG_ESP_CONSOLE_UART_NUM": "-1",
                    "CONFIG_ESP_CONSOLE_ROM_SERIAL_PORT_NUM": "4",
                    "CONFIG_ESP_STDIO_MAX_VFS_ENTRIES": "2",
                    "CONFIG_CONSOLE_UART_NUM": "-1",
                }.items():
                    self.assertEqual(value(name), expected, name)
                for name in (
                    "CONFIG_ESP_CONSOLE_UART_DEFAULT",
                    "CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG",
                    "CONFIG_ESP_CONSOLE_UART",
                    "CONFIG_ESP_CONSOLE_UART_BAUDRATE",
                    "CONFIG_CONSOLE_UART_DEFAULT",
                    "CONFIG_CONSOLE_UART",
                    "CONFIG_CONSOLE_UART_BAUDRATE",
                ):
                    self.assertIsNone(value(name), name)

        main = (ROOT / "waffle_platformio" / "src" / "main.cpp").read_text()
        self.assertIn(
            "#if defined(S3MINI) && defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)",
            main,
        )

    def test_repeater_name_sync_firmware_and_ui_wiring(self):
        main = (ROOT / "waffle_platformio" / "src" / "main.cpp").read_text()
        ui = (ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.cpp").read_text()
        ui_header = (ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.h").read_text()
        factory = json.loads((ROOT / "waffle_platformio" / "data" / "config.json").read_text())
        self.assertEqual(factory["REPEATER_NAME_SYNC_RIC"], 8)
        self.assertIn("int REPEATER_NAME_SYNC_RIC = 8;", main)
        self.assertEqual(
            main.count('cJSON_AddNumberToObject(root, "REPEATER_NAME_SYNC_RIC", REPEATER_NAME_SYNC_RIC);'),
            2,
        )
        self.assertEqual(main.count("applyRepeaterSyncRic(repeaterSyncRic);"), 3)
        self.assertEqual(main.count("publishNetworkStatus();"), 2)
        self.assertEqual(main.count("expireRepeaterName(REPEATER_NAME_SOURCE_RF);"), 1)
        self.assertEqual(main.count("expireRepeaterName(REPEATER_NAME_SOURCE_WIFI);"), 3)

        process = main[main.index("static bool processIncomingMessageLocked"):]
        process = process[:process.index("static bool processIncomingMessage(")]
        special = process.index("if (address == REPEATER_NAME_SYNC_RIC)")
        self.assertLess(special, process.index("for (int i = 0; i < MAX_RICS; i++)", special))
        self.assertIn("Status only: do not store, notify, or wake the display.", process)
        self.assertIn("repeaterNameUpdate(&repeaterNameState, incomingMessage, source)", process)

        self.assertIn("UI_STATE_NETWORK", ui_header)
        self.assertIn("void setNetworkStatus(", ui_header)
        self.assertIn('"Settings",\n    "Network",\n    "About"', ui)
        self.assertIn("#define IDLE_STATUS_COLS 7", ui)
        self.assertIn("u8g2_SetClipWindow", ui)
        self.assertIn("void UIHandler::drawNetwork()", ui)
        self.assertIn("_idleStatusScrollOffset + 1) % _idleStatusCycleLength", ui)
        self.assertIn("_networkNameScrollOffset + 1) % _networkNameCycleLength", ui)

    def test_repeater_sync_push_input_and_ric_zero(self):
        main = (ROOT / "waffle_platformio" / "src" / "main.cpp").read_text()
        self.assertIn("bool matched = ricAddr == REPEATER_NAME_SYNC_RIC;", main)
        self.assertIn("for (int k = 0; !matched && k < MAX_RICS; k++)", main)
        self.assertIn("if (end == q || value < 0 || value > POCSAG_MAX_RIC) continue;", main)
        self.assertIn("if (value < 0 || value > POCSAG_MAX_RIC || item->valuedouble != (double)value) return false;", main)
        self.assertIn("return out->ric >= 0 ? NTFY_PARSE_OK : NTFY_PARSE_NO_RIC;", main)

    def test_tx_firmware_feature_is_absent(self):
        paths = [
            ROOT / "waffle_platformio" / "src" / "main.cpp",
            ROOT / "waffle_platformio" / "data" / "config.json",
            ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.cpp",
            ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.h",
            *sorted((ROOT / "waffle_platformio" / "lib" / "radioHandler").glob("*.cpp")),
            *sorted((ROOT / "waffle_platformio" / "lib" / "radioHandler").glob("*.h")),
        ]
        identifiers = (
            "POCSAG_TX",
            "POCSAG_CW",
            "POCSAG_BRIDGE_ENABLED",
            "pocsagEncodeMessage",
            "transmitPocsag",
            "setPocsagBridge",
            "configureTxPa",
            "SX1278_MODE_TX",
        )
        for path in paths:
            text = path.read_text()
            for identifier in identifiers:
                with self.subTest(path=path.relative_to(ROOT), identifier=identifier):
                    self.assertNotIn(identifier, text)
        self.assertFalse((ROOT / "waffle_platformio" / "lib" / "radioHandler" / "pocsagEncoder.cpp").exists())
        self.assertFalse((ROOT / "waffle_platformio" / "lib" / "radioHandler" / "pocsagEncoder.h").exists())

    def test_known_working_rx_start_sequence_is_retained(self):
        radio = (ROOT / "waffle_platformio" / "lib" / "radioHandler" / "radioHandler_sx1278.cpp").read_text()
        start = radio[radio.index("int radioHandler::startRx()"):]
        start = start[:start.index("// ====")]
        standby = "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY)"
        receive = "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_RX)"
        self.assertIn(standby, start)
        self.assertIn(receive, start)
        self.assertLess(start.index(standby), start.index(receive))
        self.assertLess(start.index(receive), start.index("_rxActive = true"))
        self.assertNotIn("waitForMode", start)
        self.assertNotIn("enterStandby", start)


if __name__ == "__main__":
    unittest.main()
