#!/usr/bin/env python3
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HOST_DIR = ROOT / "tests" / "host"


def main():
    environment = os.environ.copy()
    environment["PYTHONDONTWRITEBYTECODE"] = "1"
    subprocess.run(
        [
            sys.executable,
            "-m",
            "unittest",
            "discover",
            "-s",
            str(HOST_DIR),
            "-p",
            "test_*.py",
            "-v",
        ],
        cwd=ROOT,
        env=environment,
        check=True,
    )
    print("All host tests passed.", flush=True)


if __name__ == "__main__":
    main()
