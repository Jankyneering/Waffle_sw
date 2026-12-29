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
RADIO = ROOT / "waffle_platformio/lib/radioHandler/radioHandler_sx1278.cpp"
MAIN = ROOT / "waffle_platformio/src/main.cpp"
WEBUI = ROOT / "tools/webserial_config.html"
WORKFLOW = ROOT / ".github/workflows/build-release.yml"

spec = importlib.util.spec_from_file_location(
    "build_release_manifest", ROOT / "tools/build_release_manifest.py"
)
manifest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(manifest)


def function_source(path, start, end):
    text = path.read_text()
    return text[text.index(start):text.index(end, text.index(start))]


class ReleaseToolTests(unittest.TestCase):
    def test_python_sources_parse(self):
        for path in (ROOT / "tools").glob("*.py"):
            with self.subTest(path=path.name):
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
            "alpha": ("alpha-20261229-184024", "alpha-vibe-pocsag-tx-20261229-184024"),
            "nightly": ("nightly-20261229-184024", "rc-20261229-184024"),
            "release": ("v0.0.1", "v1.2.3-rc.1", "v1.2.3+build.5"),
        }
        for channel, versions in valid.items():
            for version in versions:
                with self.subTest(channel=channel, version=version):
                    self.assertIsNotNone(re.fullmatch(manifest.VERSION_PATTERNS[channel], version))
        for channel, version in (
            ("alpha", "alpha-_foo-20261229-184024"),
            ("nightly", "nightly-20261299-999999-extra"),
            ("release", "0.0.1"),
        ):
            with self.subTest(channel=channel, version=version):
                self.assertIsNone(re.fullmatch(manifest.VERSION_PATTERNS[channel], version))

    def test_workflow_branch_sanitizer_matches_packaging_grammar(self):
        workflow = WORKFLOW.read_text()
        scripts = re.findall(r"sed -E '([^']+)'", workflow)
        sanitizer = next((script for script in scripts if "A-Za-z0-9_.-" in script), None)
        self.assertIsNotNone(sanitizer)
        for branch in ("_foo", ".foo", "foo_", "vibe/pocsag-tx", "---", "valid-branch"):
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
        for path in (ROOT / ".github/workflows").glob("*.yml"):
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


class WebUiTests(unittest.TestCase):
    def test_custom_command_form_uses_existing_serial_guard(self):
        html = WEBUI.read_text()
        for element_id in ("customCommandForm", "customCommand"):
            self.assertEqual(html.count(f'id="{element_id}"'), 1)
        self.assertLess(html.index('id="customCommandForm"'), html.index('id="log"'))
        self.assertIn('maxlength="4095"', html)
        self.assertIn('placeholder="Custom command, e.g. POCSAG_CW 5"', html)

        handler = html[html.index("$('customCommandForm').addEventListener"):]
        self.assertIn("event.preventDefault()", handler)
        self.assertIn("input.value.trim()", handler)
        self.assertIn("new TextEncoder().encode(command).length", handler)
        self.assertIn("byteLength > SERIAL_CMD_MAX_BYTES", handler)
        self.assertIn("await sendCommand(command)", handler)
        self.assertIn("input.value = ''", handler)


class SourceInvariantTests(unittest.TestCase):
    def test_tx_holds_shared_bus_and_checks_register_writes(self):
        source = function_source(RADIO, "int radioHandler::transmitMessage", "int radioHandler::transmitCarrier")
        self.assertEqual(source.count("spi_device_acquire_bus(_spi, portMAX_DELAY)"), 1)
        self.assertEqual(source.count("spi_device_release_bus(_spi)"), 1)
        self.assertLess(source.index("spi_device_acquire_bus"), source.index("stopRx()"))
        self.assertLess(source.index("transmitCodeword"), source.index("spi_device_release_bus"))
        self.assertLess(source.rindex("writeFrequencyRaw"), source.index("spi_device_release_bus"))
        self.assertNotIn("writeReg(", source)
        self.assertIn("POCSAG_TX_TIMING_TOLERANCE_US", RADIO.read_text())
        self.assertIn("PocsagTxTiming timing = {};", source)
        self.assertIn("timing.nextDeadlineUs = timing.startUs;", source)
        self.assertEqual(source.count("SX1278_MODE_TX"), 2)
        tx_write = source.index("SX1278_OPMODE_FSK_LF | SX1278_MODE_TX")
        tx_ready = source.index("waitForMode(SX1278_MODE_TX")
        tx_start = source.index("timing.startUs = esp_timer_get_time();")
        self.assertLess(
            source.index("writeFrequencyRaw(pocsagTxFrequency(stream[0], 31, baseFrf))"),
            tx_write,
        )
        self.assertLess(tx_write, tx_ready)
        self.assertLess(tx_ready, tx_start)
        final_standby = "enterStandby(streamCompleted ? &timing.nextDeadlineUs : nullptr)"
        self.assertIn("bool streamCompleted = false;", source)
        self.assertIn("streamCompleted = result == 0 && timing.bitIndex == streamLength * 32;", source)
        self.assertIn(final_standby, source)
        self.assertLess(source.rindex(final_standby), source.index("spi_device_release_bus"))

    def test_tx_defers_diagnostics_and_latches_standby_timing(self):
        radio = RADIO.read_text()
        source = function_source(RADIO, "int radioHandler::transmitMessage", "int radioHandler::transmitCarrier")
        self.assertNotIn("esp_task_wdt", radio)
        mutex = function_source(MAIN, "static bool takeRadioOperationMutex", "static bool applyPocsagBridgeState")
        self.assertNotIn("esp_task_wdt_reset", mutex)
        self.assertIn("_deferTxErrors = true;", source)
        self.assertLess(source.index("spi_device_release_bus"), source.index("_deferTxErrors = false;"))
        self.assertLess(source.index("_deferTxErrors = false;"), source.index("if (timing.errorPending)"))
        self.assertLess(source.index("spi_device_release_bus"), source.index("if (_spiError.pending)"))
        self.assertLess(source.index("spi_device_release_bus"), source.index("if (_standbyError.pending)"))
        self.assertLess(source.index("spi_device_release_bus"), source.index("if (_txEntryError.pending)"))
        self.assertIn(
            "if (_spiError.pending || _standbyError.pending || _txEntryError.pending) result = -1;",
            source,
        )
        self.assertIn("TX stream bit %lu (codeword bit %d) started %lld us late", source)
        self.assertIn("TX stream bit %lu (codeword bit %d) overran deadline by %lld us", source)
        self.assertIn("SPI write reg=0x%02X", radio)
        self.assertIn("SPI frequency write frf=0x%06X", radio)

        standby = function_source(RADIO, "int radioHandler::enterStandby", "int radioHandler::startRx")
        self.assertIn("attempt < 3", standby)
        self.assertIn("waitForMode(SX1278_MODE_STDBY", standby)
        self.assertIn("pocsagTxStandbyTimingInit", standby)
        self.assertIn("bool wasPending = timing.pending;", standby)
        self.assertIn("int64_t writeStarted = esp_timer_get_time();", standby)
        self.assertIn("return timing.ok && !transitionFailed ? 0 : -1;", standby)
        self.assertNotIn("vTaskDelay", standby)
        self.assertIn("if (_deferTxErrors)", standby)
        self.assertIn("_standbyError.pending = true;", standby)

        codeword = function_source(RADIO, "int radioHandler::transmitCodeword", "int radioHandler::transmitMessage")
        self.assertIn("writeStarted", codeword)
        self.assertNotIn("carrierStarted", codeword)
        self.assertNotIn("ESP_LOGE", codeword)
        self.assertNotIn("SX1278_MODE_TX", codeword)
        self.assertIn("if (streamBit != 0", codeword)
        self.assertIn("timing->errorPending = true;", codeword)
        self.assertIn(
            "timing->nextDeadlineUs = timing->startUs + pocsagTxBitOffsetUs(timing->bitIndex);",
            codeword,
        )
        self.assertNotIn("POCSAG_TX_BIT_DURATION_US", codeword)

    def test_tx_mode_transitions_use_hardware_ready(self):
        radio = RADIO.read_text()
        self.assertIn("#define SX1278_MODE_RX        0x05", radio)
        wait = function_source(RADIO, "int radioHandler::waitForMode", "int radioHandler::enterStandby")
        self.assertIn("SX1278_MODE_READY_TIMEOUT_US", wait)
        self.assertIn("readRegStatus(SX1278_REG_OPMODE", wait)
        self.assertIn("readRegStatus(SX1278_REG_IRQFLAGS1", wait)
        self.assertIn("SX1278_IRQ1_MODEREADY", wait)
        self.assertIn("(mode & SX1278_OPMODE_MODE_MASK)", wait)
        self.assertNotIn("vTaskDelay", wait)

    def test_rx_restoration_uses_known_working_sequence(self):
        start = function_source(RADIO, "int radioHandler::startRx", "int radioHandler::stopRx")
        self.assertNotIn("enterStandby", start)
        self.assertNotIn("waitForMode", start)
        self.assertNotIn("writeRegStatus", start)
        self.assertNotIn("writeFrequencyRaw", start)
        self.assertLess(
            start.index("writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY)"),
            start.index("writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_RX)"),
        )
        self.assertLess(start.index("SX1278_MODE_RX"), start.index("_rxActive = true;"))

        stop = function_source(RADIO, "int radioHandler::stopRx", "static uint32_t pocsagTxFrequency")
        self.assertNotIn("enterStandby", stop)
        self.assertIn("writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY)", stop)

        retune = function_source(RADIO, "int radioHandler::setFrequency", "int radioHandler::setSyncWord")
        self.assertNotIn("writeFrequencyRaw", retune)
        self.assertIn("writeReg(SX1278_REG_FRFMSB", retune)
        self.assertIn("writeReg(SX1278_REG_FRFMID", retune)
        self.assertIn("writeReg(SX1278_REG_FRFLSB", retune)

    def test_carrier_diagnostic_and_pa_dac_normal_mode(self):
        radio = RADIO.read_text()
        self.assertIn("#define SX1278_PA_DAC_NORMAL    0x84", radio)
        self.assertIn("#define SX1278_PLLHOP_FAST      0xAD", radio)
        pa = function_source(RADIO, "int radioHandler::configureTxPa", "int radioHandler::transmitMessage")
        self.assertIn("writeRegStatus(SX1278_REG_PADAC, SX1278_PA_DAC_NORMAL)", pa)
        self.assertIn("readRegStatus(SX1278_REG_PADAC, &paDac)", pa)
        self.assertIn("paDac != SX1278_PA_DAC_NORMAL", pa)
        self.assertNotIn("SX1278_PA_DAC_KEEP", pa)
        self.assertNotIn("SX1278_PA_DAC_OFF", pa)
        self.assertIn("writeRegStatus(SX1278_REG_PLLHOP, SX1278_PLLHOP_FAST)", pa)
        self.assertIn("readRegStatus(SX1278_REG_PLLHOP, &pllHop)", pa)
        self.assertIn("pllHop != SX1278_PLLHOP_FAST", pa)

        carrier = function_source(RADIO, "int radioHandler::transmitCarrier", "// IRQ handler")
        self.assertIn("configureTxPa()", carrier)
        self.assertIn("waitForMode(SX1278_MODE_TX", carrier)
        self.assertIn("enterStandby()", carrier)
        self.assertLess(carrier.index("spi_device_acquire_bus"), carrier.index("spi_device_release_bus"))
        self.assertIn("CW TX active for %lu ms", carrier)
        self.assertIn("pllhop=0x%02X", carrier)

        wrapper = function_source(MAIN, "static bool transmitPocsagCarrier", "static void applyLogLevels")
        self.assertIn("sxradio.transmitCarrier(durationMs)", wrapper)
        self.assertIn("sxradio.startRx()", wrapper)
        self.assertIn("xSemaphoreGive(radioOperationMutex)", wrapper)
        main = MAIN.read_text()
        self.assertIn('strncmp(cmd, "POCSAG_CW ", 10)', main)
        self.assertIn("seconds < 1 || seconds > 10", main)

    def test_bridge_tx_failure_rechecks_shutdown(self):
        source = function_source(MAIN, "static bool transmitPocsagMessage", "static void applyLogLevels")
        self.assertIn("else if (result != 0)", source)
        self.assertIn("int stopResult = sxradio.stopRx();", source)
        self.assertIn("if (stopResult != 0) radioReady = false;", source)

    def test_configuration_retunes_before_rx_restart(self):
        source = function_source(MAIN, "static bool applyPocsagBridgeState", "static bool transmitPocsagMessage")
        self.assertLess(source.index("stopRx()"), source.index("setFrequency(getRadioFrequency())"))
        self.assertLess(source.index("setFrequency(getRadioFrequency())"), source.index("startRx()"))
        self.assertEqual(MAIN.read_text().count("if (!applyPocsagBridgeState())"), 3)

    def test_ntfy_long_buffer_and_ordered_retry_invariants(self):
        main = MAIN.read_text()
        self.assertIn("char text[NTFY_RESP_MAX];", main)
        source = function_source(MAIN, "static int processNtfyResponse", "static bool base64Encode")
        self.assertIn("static NtfyMessage msg;", source)
        self.assertLess(source.index("if (!delivered)"), source.index("processIncomingMessage"))
        self.assertLess(source.index("processIncomingMessage"), source.index("advanceCursor = true"))
        self.assertIn("cJSON_Delete(root);\n                        break;", source)
        self.assertIn("if (POCSAG_BRIDGE_ENABLED)", source)

    def test_workflow_credentials_and_packaging_preflight(self):
        workflow = WORKFLOW.read_text()
        self.assertIn("persist-credentials: false", workflow)
        self.assertIn("--validate-only", workflow)
        self.assertNotIn('tools/build_release_manifest.py --channel "$CHANNEL" --help', workflow)
        self.assertLess(workflow.index("Check packaging tool channel support"), workflow.index("Install PlatformIO"))


if __name__ == "__main__":
    unittest.main()
