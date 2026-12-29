#!/usr/bin/env python3
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HOST_DIR = ROOT / "tests/host"
ENCODER_DIR = ROOT / "waffle_platformio/lib/radioHandler"


def run(command, **kwargs):
    print("+", shlex.join(str(part) for part in command), flush=True)
    return subprocess.run([str(part) for part in command], cwd=ROOT, check=True, **kwargs)


def compiler_command():
    if os.environ.get("CXX"):
        return shlex.split(os.environ["CXX"])
    if shutil.which("c++"):
        return ["c++"]
    return [sys.executable, "-m", "ziglang", "c++"]


def main():
    environment = os.environ.copy()
    environment["PYTHONDONTWRITEBYTECODE"] = "1"
    with tempfile.TemporaryDirectory(prefix="waffle-host-tests-") as temporary:
        binary = Path(temporary) / "pocsag_encoder_test"
        command = compiler_command() + [
            "-std=c++11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-fno-omit-frame-pointer",
        ]
        if os.environ.get("SANITIZE", "1") != "0":
            command += ["-fsanitize=address,undefined"]
        command += [
            f"-I{ENCODER_DIR}",
            HOST_DIR / "pocsag_encoder_test.cpp",
            ENCODER_DIR / "pocsagEncoder.cpp",
            "-o",
            binary,
        ]
        run(command, env=environment)
        run([binary], env=environment)

    run(
        [
            sys.executable,
            "-m",
            "unittest",
            "discover",
            "-s",
            HOST_DIR,
            "-p",
            "test_*.py",
            "-v",
        ],
        env=environment,
    )
    print("All host tests passed.", flush=True)


if __name__ == "__main__":
    main()
