import argparse
import csv
import hashlib
import json
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ENVIRONMENT = "lolin-s3-mini-sx1278-debug"
SDKCONFIG = ROOT / "waffle_platformio" / f"sdkconfig.{ENVIRONMENT}"
PARTITIONS = ROOT / "waffle_platformio" / "partitions.csv"
EXPECTED_FLASH = {
    "CONFIG_ESPTOOLPY_FLASHMODE": "dio",
    "CONFIG_ESPTOOLPY_FLASHFREQ": "80m",
    "CONFIG_ESPTOOLPY_FLASHSIZE": "4MB",
}


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--version", required=True)
    parser.add_argument("--built-at", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--output-dir", type=Path, default=ROOT / "release")
    return parser.parse_args()


def partition_rows():
    with PARTITIONS.open(newline="") as handle:
        for row in csv.reader(handle):
            cells = [cell.strip() for cell in row]
            if cells and cells[0] and not cells[0].startswith("#"):
                yield cells


def sdk_value(text, key):
    match = re.search(rf'^{re.escape(key)}="([^"]+)"$', text, re.MULTILINE)
    if not match:
        raise ValueError(f"Missing {key} in {SDKCONFIG}")
    return match.group(1)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main():
    args = parse_args()
    if not re.fullmatch(r"alpha-\d{8}-\d{6}", args.version):
        raise ValueError("Version must use alpha-YYYYMMDD-HHMMSS format")
    if not re.fullmatch(r"[0-9a-fA-F]{40}", args.commit):
        raise ValueError("Commit must be a full git SHA")
    if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", args.repository):
        raise ValueError("Repository must use owner/name format")

    rows = list(partition_rows())
    apps = [row for row in rows if len(row) >= 5 and row[1] == "app"]
    spiffs = [row for row in rows if len(row) >= 5 and row[0] == "spiffs"]
    if len(apps) != 1 or len(spiffs) != 1:
        raise ValueError("Expected exactly one app and one SPIFFS partition")
    app_offset = int(apps[0][3], 0)
    app_size = int(apps[0][4], 0)
    spiffs_offset = int(spiffs[0][3], 0)
    spiffs_size = int(spiffs[0][4], 0)
    if app_offset != 0x10000 or app_size != 0x200000 or spiffs_offset != 0x210000:
        raise ValueError("Unsupported app/SPIFFS layout for the WebUI updater")
    if app_offset + app_size != spiffs_offset:
        raise ValueError("App partition must end at the SPIFFS offset")
    if spiffs_offset + spiffs_size > 4 * 1024 * 1024:
        raise ValueError("Partitions exceed the Lolin S3 Mini 4MB flash")

    sdkconfig = SDKCONFIG.read_text()
    flash = {key: sdk_value(sdkconfig, key) for key in EXPECTED_FLASH}
    if flash != EXPECTED_FLASH:
        raise ValueError(f"Unsupported flash configuration: {flash}")

    firmware = args.firmware or ROOT / "waffle_platformio" / ".pio" / "build" / ENVIRONMENT / "firmware.bin"
    if not firmware.is_file():
        raise FileNotFoundError(firmware)
    firmware_size = firmware.stat().st_size
    if firmware_size == 0 or firmware_size > app_size:
        raise ValueError(f"Firmware size {firmware_size} does not fit app partition {app_size}")

    args.output_dir.mkdir(parents=True, exist_ok=True)
    release_firmware = args.output_dir / "firmware.bin"
    shutil.copy2(firmware, release_firmware)
    shutil.copy2(SDKCONFIG, args.output_dir / SDKCONFIG.name)
    shutil.copy2(PARTITIONS, args.output_dir / "partitions.csv")

    encoded_version = args.version
    manifest = {
        "name": "Waffle",
        "version": args.version,
        "environment": ENVIRONMENT,
        "chipFamily": "ESP32-S3",
        "commit": args.commit.lower(),
        "builtAt": args.built_at,
        "releaseUrl": f"https://github.com/{args.repository}/releases/tag/{encoded_version}",
        "firmwareUrl": f"https://github.com/{args.repository}/releases/download/{encoded_version}/firmware.bin",
        "firmwareOffset": app_offset,
        "appSize": app_size,
        "spiffsOffset": spiffs_offset,
        "flashMode": flash["CONFIG_ESPTOOLPY_FLASHMODE"],
        "flashFreq": flash["CONFIG_ESPTOOLPY_FLASHFREQ"],
        "flashSize": flash["CONFIG_ESPTOOLPY_FLASHSIZE"],
        "sha256": sha256(release_firmware),
    }
    manifest_path = args.output_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
    notes = f"""# Waffle {args.version}

Nightly alpha pre-release for `{ENVIRONMENT}`.

- Commit: `{args.commit}`
- Built: `{args.built_at}`
- Flash: `{manifest['flashMode']}`, `{manifest['flashFreq']}`, `{manifest['flashSize']}`
- Firmware SHA-256: `{manifest['sha256']}`

The WebUI updater writes only the app partition at `0x10000` with `eraseAll: false`; SPIFFS configuration and messages are preserved. Alpha builds may be unstable.
"""
    (args.output_dir / "notes.md").write_text(notes)
    print(manifest_path)
    print(manifest["sha256"])


if __name__ == "__main__":
    main()
