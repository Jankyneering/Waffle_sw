import re
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
LIB_DIR = ROOT / "waffle_platformio" / "lib" / "radioHandler"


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


def instructions(body):
    without_comments = re.sub(r"/\*.*?\*/|//[^\n]*", "", body, flags=re.DOTALL)
    return [line.strip() for line in without_comments.splitlines() if line.strip()]


class RadioStopTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sources = {
            name: (LIB_DIR / name).read_text()
            for name in (
                "radioHandler_sx1278.cpp",
                "radioHandler_sx1278_direct.cpp",
                "radioHandler_sx1262.cpp",
            )
        }
        cls.stop_bodies = {
            name: function_body(source, "int radioHandler::stopRx()")
            for name, source in cls.sources.items()
        }

    def test_public_api_and_inactive_before_hardware_transition(self):
        header = (LIB_DIR / "radioHandler.h").read_text()
        public_api = header.split("public:", 1)[1].split("private:", 1)[0]
        self.assertIn("int stopRx();", public_api)

        transitions = {
            "radioHandler_sx1278.cpp": "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_SLEEP);",
            "radioHandler_sx1278_direct.cpp": "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_SLEEP);",
            "radioHandler_sx1262.cpp": "writeCommand(SX126X_CMD_SET_STANDBY, &standbyMode, 1);",
        }
        for name, transition in transitions.items():
            with self.subTest(driver=name):
                body = self.stop_bodies[name]
                self.assertIn("_spi == nullptr", body)
                self.assertIn("_msgQueue == nullptr", body)
                self.assertLess(body.index("_rxActive = false;"), body.index(transition))

    def test_every_stop_discards_decoder_irq_and_queue_state(self):
        required_resets = (
            "_currentAddress = 0;",
            "memset(_msgBuffer, 0, sizeof(_msgBuffer));",
            "_msgLen = 0;",
            "_msgActive = false;",
            "_msgPriority = 0;",
            "_bitBuffer = 0;",
            "_bitCount = 0;",
            "while (xSemaphoreTake(_irqSemaphore, 0) == pdTRUE)",
            "xQueueReset(_msgQueue);",
        )
        for name, body in self.stop_bodies.items():
            with self.subTest(driver=name):
                for reset in required_resets:
                    self.assertIn(reset, body)

    def test_sx1278_packet_uses_fsk_lf_sleep_and_clears_irq_flags(self):
        body = self.stop_bodies["radioHandler_sx1278.cpp"]
        self.assertIn(
            "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_SLEEP);",
            body,
        )
        self.assertIn("readReg(SX1278_REG_IRQFLAGS1);", body)
        self.assertIn("readReg(SX1278_REG_IRQFLAGS2);", body)

    def test_sx1278_direct_clears_all_receive_state_and_rejects_stale_clocks(self):
        body = self.stop_bodies["radioHandler_sx1278_direct.cpp"]
        for reset in (
            "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_SLEEP);",
            "readReg(SX1278_REG_IRQFLAGS1);",
            "readReg(SX1278_REG_IRQFLAGS2);",
            "_directState = DIRECT_STATE_HUNT_PREAMBLE;",
            "_directShiftReg = 0;",
            "_directBitCount = 0;",
            "_directCodewordCount = 0;",
            "_directInvert = true;",
            "_directSyncCandidates = 0;",
            "memset(_directCodewords, 0, sizeof(_directCodewords));",
            "_bitWritePos = 0;",
            "_bitReadPos = 0;",
            "_bitsAvailable = 0;",
            "memset((void *)_bitBuf, 0, sizeof(_bitBuf));",
        ):
            self.assertIn(reset, body)

        source = self.sources["radioHandler_sx1278_direct.cpp"]
        isr = function_body(source, "void IRAM_ATTR radioHandler::dio1ClockIsr(void *arg)")
        self.assertLess(isr.index("if (!self->_rxActive) return;"), isr.index("gpio_get_level"))
        self.assertLess(isr.index("if (!self->_rxActive) return;"), isr.index("_bitBuf"))

    def test_packet_and_sx1262_isrs_reject_stale_interrupts(self):
        signatures = {
            "radioHandler_sx1278.cpp": "void IRAM_ATTR radioHandler::dio0IsrHandler(void *arg)",
            "radioHandler_sx1262.cpp": "void IRAM_ATTR radioHandler::dio1IsrHandler(void *arg)",
        }
        for name, signature in signatures.items():
            with self.subTest(driver=name):
                isr = function_body(self.sources[name], signature)
                self.assertLess(
                    isr.index("if (!self->_rxActive) return;"),
                    isr.index("xSemaphoreGiveFromISR"),
                )

    def test_sx1262_uses_rc_standby_not_sleep_and_clears_irqs(self):
        body = self.stop_bodies["radioHandler_sx1262.cpp"]
        self.assertIn("uint8_t standbyMode = SX126X_STANDBY_RC;", body)
        self.assertIn("writeCommand(SX126X_CMD_SET_STANDBY, &standbyMode, 1);", body)
        self.assertIn("clearIrqStatus();", body)
        self.assertNotIn("SX126X_CMD_SET_SLEEP", body)

    def test_available_and_read_message_are_safe_while_stopped(self):
        for name, source in self.sources.items():
            with self.subTest(driver=name):
                available = function_body(source, "int radioHandler::available()")
                read_message = function_body(
                    source, "int radioHandler::readMessage(uint8_t *buffer, size_t maxLen, int *addr)"
                )
                self.assertIn("if (!_rxActive || _msgQueue == nullptr) return 0;", available)
                self.assertIn("if (!_rxActive || _msgQueue == nullptr) return -1;", read_message)
                self.assertLess(available.index("if (!_rxActive"), available.index("processRadio();"))
                self.assertLess(read_message.index("if (!_rxActive"), read_message.index("processRadio();"))

    def test_existing_start_rx_instruction_sequences_are_unchanged(self):
        expected = {
            "radioHandler_sx1278.cpp": [
                "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_STDBY);",
                "vTaskDelay(pdMS_TO_TICKS(5));",
                "readReg(SX1278_REG_IRQFLAGS1);",
                "readReg(SX1278_REG_IRQFLAGS2);",
                "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_RX);",
                "_rxActive = true;",
                'ESP_LOGI(_tag, "RX started (opmode=0x%02X)", readReg(SX1278_REG_OPMODE));',
                "return 0;",
            ],
            "radioHandler_sx1278_direct.cpp": [
                "_directState = DIRECT_STATE_HUNT_PREAMBLE;",
                "_directShiftReg = 0;",
                "_directBitCount = 0;",
                "_directCodewordCount = 0;",
                "_directInvert = true;",
                "_directSyncCandidates = 0;",
                "_bitWritePos = 0;",
                "_bitReadPos = 0;",
                "_bitsAvailable = 0;",
                "readReg(SX1278_REG_IRQFLAGS1);",
                "readReg(SX1278_REG_IRQFLAGS2);",
                "writeReg(SX1278_REG_OPMODE, SX1278_OPMODE_FSK_LF | SX1278_MODE_RX);",
                "_rxActive = true;",
                'ESP_LOGI(_tag, "RX started (direct mode, opmode=0x%02X)", readReg(SX1278_REG_OPMODE));',
                "return 0;",
            ],
            "radioHandler_sx1262.cpp": [
                "clearIrqStatus();",
                "uint8_t rxParams[3] = {0xFF, 0xFF, 0xFF};",
                "writeCommand(SX126X_CMD_SET_RX, rxParams, 3);",
                "_rxActive = true;",
                'ESP_LOGI(_tag, "RX started");',
                "return 0;",
            ],
        }
        for name, expected_instructions in expected.items():
            with self.subTest(driver=name):
                start = function_body(self.sources[name], "int radioHandler::startRx()")
                self.assertEqual(instructions(start)[1:-1], expected_instructions)


if __name__ == "__main__":
    unittest.main()
