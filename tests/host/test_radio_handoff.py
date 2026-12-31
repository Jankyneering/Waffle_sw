import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIB_DIR = ROOT / "waffle_platformio" / "lib" / "radioHandoff"


class RadioHandoffBehaviorTests(unittest.TestCase):
    def test_handoff_policy(self):
        compiler = next(
            (shutil.which(name) for name in ("c++", "g++", "clang++") if shutil.which(name)),
            None,
        )
        command = [compiler] if compiler else []
        if not command:
            zig = shutil.which("zig") or next(
                iter(sorted((ROOT / ".venv").glob("lib/python*/site-packages/ziglang/zig"))),
                None,
            )
            if zig:
                command = [zig, "c++"]
        self.assertTrue(command, "A host C++ compiler or Zig is required")
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "radio_handoff_test"
            compiled = subprocess.run(
                [
                    *command,
                    "-std=c++11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{LIB_DIR}",
                    str(LIB_DIR / "radioHandoff.cpp"),
                    str(ROOT / "tests" / "host" / "radio_handoff_test.cpp"),
                    "-o",
                    str(executable),
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                compiled.returncode, 0, compiled.stdout + compiled.stderr
            )
            result = subprocess.run(
                [str(executable)],
                cwd=ROOT,
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("All radio-handoff behavior tests passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
