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
