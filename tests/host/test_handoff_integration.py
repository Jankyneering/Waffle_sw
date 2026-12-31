import importlib.util
import json
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "waffle_platformio" / "src" / "main.cpp"
WEBUI = ROOT / "tools" / "webserial_config.html"


def load_manifest_module():
    path = ROOT / "tools" / "build_release_manifest.py"
    spec = importlib.util.spec_from_file_location("handoff_build_release_manifest", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def function_body(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening:index + 1]
    raise AssertionError("Unterminated function body: " + signature)


class HandoffFactoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.manifest = load_manifest_module()

    def test_factory_handoff_defaults_are_release_safe(self):
        self.manifest.validate_factory_defaults()
        config = json.loads((self.manifest.DATA_DIR / "config.json").read_text())
        self.assertEqual(config["WIFI_RF_MODE"], "rf_only")
        self.assertEqual(config["WIFI_RF_HANDOFF_TIMEOUT_SEC"], 600)
        self.assertIs(config["WIFI_ENABLED"], False)

    def test_factory_validator_rejects_nondefault_handoff_values(self):
        cases = {
            "WIFI_RF_MODE": ("auto", "wifi_rf", "wifi_only", "invalid", None),
            "WIFI_RF_HANDOFF_TIMEOUT_SEC": (0, 30, 601, 86400, "600", None),
        }
        for key, values in cases.items():
            for value in values:
                with self.subTest(key=key, value=value), tempfile.TemporaryDirectory() as temporary:
                    data_dir = Path(temporary) / "data"
                    shutil.copytree(self.manifest.DATA_DIR, data_dir)
                    config_path = data_dir / "config.json"
                    config = json.loads(config_path.read_text())
                    if value is None:
                        del config[key]
                    else:
                        config[key] = value
                    config_path.write_text(json.dumps(config))
                    with self.assertRaisesRegex(ValueError, key):
                        self.manifest.validate_factory_defaults(data_dir)


class HandoffFirmwareIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = MAIN.read_text()

    def test_config_serialization_and_legacy_migration(self):
        self.assertEqual(
            self.main.count('cJSON_AddStringToObject(root, "WIFI_RF_MODE", radioHandoffModeName(handoffConfig.mode));'),
            2,
        )
        self.assertEqual(
            self.main.count('cJSON_AddNumberToObject(root, "WIFI_RF_HANDOFF_TIMEOUT_SEC", handoffConfig.timeoutSec);'),
            2,
        )
        self.assertEqual(
            self.main.count('cJSON_AddBoolToObject(root, "WIFI_ENABLED", handoffConfig.mode != RADIO_HANDOFF_RF_ONLY);'),
            2,
        )
        self.assertIn(
            "configuredMode = legacyWifiEnabled ? RADIO_HANDOFF_WIFI_RF : RADIO_HANDOFF_RF_ONLY;",
            self.main,
        )
        self.assertIn("if (modeValid) {\n        configuredMode = parsedMode;", self.main)
        timeout_parser = function_body(self.main, "static bool parseHandoffTimeout")
        for source in (
            "!isfinite(value)",
            "floor(value) != value",
            "value < RADIO_HANDOFF_MIN_TIMEOUT_SEC",
            "value > RADIO_HANDOFF_MAX_TIMEOUT_SEC",
        ):
            self.assertIn(source, timeout_parser)

    def test_radio_task_owns_sleep_wake_and_rf_activity_precedes_processing(self):
        radio_task = function_body(self.main, "void vRadioTask")
        self.assertEqual(radio_task.count("sxradio.startRx()"), 2)
        self.assertEqual(radio_task.count("sxradio.stopRx()"), 2)
        self.assertEqual(self.main.count("sxradio.startRx()"), 2)
        self.assertEqual(self.main.count("sxradio.stopRx()"), 2)
        self.assertLess(
            radio_task.index("updateHandoffRuntime(true);"),
            radio_task.index("processIncomingMessage(addr"),
        )
        self.assertIn("updateHandoffRuntime(false);", radio_task)

        update = function_body(self.main, "static void updateHandoffRuntime")
        self.assertIn("radioHandoffNoteRfActivity(&handoffState, nowMs);", update)
        self.assertIn("WIFI_CONFIG_BIT", update)
        self.assertNotIn("saveConfig", update)
        apply = function_body(self.main, "static void applyHandoffMode")
        self.assertIn("radioHandoffInit(&handoffState, mode, timeoutSec, nowMs);", apply)
        self.assertNotIn("saveConfig", apply)

    def test_runtime_wifi_disable_blocks_late_network_activity(self):
        incoming = function_body(self.main, "static bool processIncomingMessageLocked")
        self.assertIn("if (fromPush && !WIFI_ENABLED)", incoming)
        connect = function_body(self.main, "static bool connectToNetwork")
        self.assertIn("if (!WIFI_ENABLED) return false;", connect)
        self.assertIn("WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_CONFIG_BIT", connect)
        ntp = function_body(self.main, "static bool syncTimeOverWifi")
        self.assertIn("if (!WIFI_ENABLED || !wifiConnected) return false;", ntp)
        dapnet = function_body(self.main, "static int fetchDapnetMessages")
        self.assertIn("if (!WIFI_ENABLED || !wifiConnected) return -1;", dapnet)
        ntfy = function_body(self.main, "static int fetchNtfyMessages")
        self.assertIn("!NTFY_ENABLED || !WIFI_ENABLED || !wifiConnected", ntfy)

    def test_serial_upload_is_validated_staged_and_reported(self):
        self.assertIn('strncmp(cmd, "WIFI_BEGIN ", 11) == 0', self.main)
        begin = self.main.split('strncmp(cmd, "WIFI_BEGIN ", 11) == 0', 1)[1].split(
            'strncmp(cmd, "WIFI_SET ", 9) == 0', 1
        )[0]
        self.assertIn("pendingHandoffValid = false;", begin)
        self.assertIn("radioHandoffParseMode(modeItem->valuestring, &parsedMode)", begin)
        self.assertIn("parseHandoffTimeout(timeoutItem, &requestedTimeoutSec)", begin)
        self.assertIn("if (!hasMode && en != NULL)", begin)
        self.assertIn("pendingHandoffValid = true;", begin)
        end = self.main.split('strncmp(cmd, "WIFI_END", 8) == 0', 1)[1].split(
            'strncmp(cmd, "WIFI_STATUS", 11) == 0', 1
        )[0]
        self.assertLess(end.index("applyHandoffMode(pendingHandoffMode"), end.index("saveConfig()"))
        self.assertIn(
            "WIFI_STATUS:enabled=%d state=%s last_fetch=%ld mode=%s timeout=%lu rf=%d\\n",
            self.main,
        )
        self.assertIn("? RADIO_HANDOFF_WIFI_RF : RADIO_HANDOFF_RF_ONLY;", self.main)

    def test_pager_selector_cycles_configured_mode_not_runtime_wifi(self):
        header = (ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.h").read_text()
        ui = (ROOT / "waffle_platformio" / "lib" / "UIHandler" / "UIHandler.cpp").read_text()
        self.assertNotIn("UI_ACTION_WIFI_TOGGLED", header)
        self.assertNotIn("UI_ACTION_WIFI_TOGGLED", self.main)
        self.assertIn("UI_ACTION_WIFI_RF_MODE_CHANGED 8", header)
        self.assertIn("UIWifiRfMode _wifiRfMode = UI_WIFI_RF_MODE_RF_ONLY;", header)
        self.assertIn("(_wifiRfMode + 1) % UI_WIFI_RF_MODE_COUNT", ui)
        self.assertNotIn("_wifiEnabled = !_wifiEnabled", ui)
        for label in ('return "Auto";', 'return "WiFi+RF";', 'return "WiFi only";', 'return "RF only";'):
            self.assertIn(label, ui)
        self.assertIn('snprintf(itemBuf, sizeof(itemBuf), "Mode: %s", wifiRfModeLabel(_wifiRfMode));', ui)
        self.assertEqual(self.main.count("static_assert(static_cast<int>(UI_WIFI_RF_MODE_"), 4)
        apply = function_body(self.main, "static void applyHandoffMode")
        self.assertIn("uiHandler.setWifiRfMode(static_cast<UIWifiRfMode>(appliedMode));", apply)
        update = function_body(self.main, "static void updateHandoffRuntime")
        self.assertNotIn("setWifiRfMode", update)
        self.assertIn("case UI_ACTION_WIFI_RF_MODE_CHANGED:", self.main)
        self.assertIn(
            "static_cast<RadioHandoffMode>(uiHandler.getWifiRfMode())",
            self.main,
        )


class HandoffFirmwareWebUiTests(unittest.TestCase):
    def test_embedded_webui_has_matching_handoff_contract(self):
        html = WEBUI.read_text()
        self.assertNotIn('id="wifiEnabled"', html)
        for element_id in ("wifiRfMode", "wifiRfHandoffTimeoutSec", "wifiRfModeHelp"):
            self.assertEqual(html.count(f'id="{element_id}"'), 1)
        for mode in ("auto", "wifi_rf", "wifi_only", "rf_only"):
            self.assertIn(f'<option value="{mode}"', html)
        self.assertIn(
            'id="wifiRfHandoffTimeoutSec" value="600" min="30" max="86400" step="1"',
            html,
        )
        self.assertIn("config.WIFI_ENABLED === true ? 'wifi_rf' : 'rf_only'", html)
        self.assertIn("config.WIFI_RF_HANDOFF_TIMEOUT_SEC ?? 600", html)
        self.assertIn("const handoffUpload = handoffUploadSettings();", html)
        header = html.split("await send('WIFI_BEGIN ' + JSON.stringify({", 1)[1].split(
            "}), 'OK:WIFI_BEGIN');", 1
        )[0]
        for source in (
            "mode: handoffUpload.mode",
            "handoffTimeoutSec: handoffUpload.handoffTimeoutSec",
            "enabled: handoffUpload.enabled",
        ):
            self.assertIn(source, header)
        self.assertIn("setHandoffFirmwareWarning(config.WIFI_RF_MODE === undefined)", html)


if __name__ == "__main__":
    unittest.main()
