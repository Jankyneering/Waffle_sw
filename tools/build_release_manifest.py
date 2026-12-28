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
FLASH_SIZE = 4 * 1024 * 1024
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
    parser.add_argument("--build-dir", type=Path)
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


def sdk_raw_value(text, key):
    match = re.search(rf"^{re.escape(key)}=(\S+)$", text, re.MULTILINE)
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
    nvs = [row for row in rows if len(row) >= 5 and row[0] == "nvs"]
    otadata = [row for row in rows if len(row) >= 5 and row[0] == "otadata"]
    if any(len(partitions) != 1 for partitions in (apps, spiffs, nvs, otadata)):
        raise ValueError("Expected exactly one app, SPIFFS, NVS, and otadata partition")

    app_offset = int(apps[0][3], 0)
    app_size = int(apps[0][4], 0)
    spiffs_offset = int(spiffs[0][3], 0)
    spiffs_size = int(spiffs[0][4], 0)
    nvs_offset = int(nvs[0][3], 0)
    nvs_size = int(nvs[0][4], 0)
    otadata_offset = int(otadata[0][3], 0)
    otadata_size = int(otadata[0][4], 0)
    expected_layout = (
        app_offset == 0x10000
        and app_size == 0x200000
        and spiffs_offset == 0x210000
        and spiffs_size == 0xF0000
        and nvs_offset == 0x9000
        and nvs_size == 0x5000
        and otadata_offset == 0xE000
        and otadata_size == 0x2000
    )
    if not expected_layout:
        raise ValueError("Unsupported partition layout for the WebUI updater")
    if app_offset + app_size != spiffs_offset:
        raise ValueError("App partition must end at the SPIFFS offset")
    if nvs_offset + nvs_size != otadata_offset or otadata_offset + otadata_size != app_offset:
        raise ValueError("NVS, otadata, and app partitions must be contiguous")
    if spiffs_offset + spiffs_size > FLASH_SIZE:
        raise ValueError("Partitions exceed the Lolin S3 Mini 4MB flash")

    sdkconfig = SDKCONFIG.read_text()
    flash = {key: sdk_value(sdkconfig, key) for key in EXPECTED_FLASH}
    if flash != EXPECTED_FLASH:
        raise ValueError(f"Unsupported flash configuration: {flash}")
    bootloader_offset = int(sdk_raw_value(sdkconfig, "CONFIG_BOOTLOADER_OFFSET_IN_FLASH"), 0)
    partition_table_offset = int(sdk_raw_value(sdkconfig, "CONFIG_PARTITION_TABLE_OFFSET"), 0)
    if bootloader_offset != 0x0 or partition_table_offset != 0x8000:
        raise ValueError("Unsupported bootloader or partition-table offset")
    if not bootloader_offset < partition_table_offset < nvs_offset:
        raise ValueError("Bootloader, partition table, and NVS offsets are inconsistent")

    build_dir = args.build_dir or ROOT / "waffle_platformio" / ".pio" / "build" / ENVIRONMENT
    firmware = args.firmware or build_dir / "firmware.bin"
    if not firmware.is_file():
        raise FileNotFoundError(firmware)
    firmware_size = firmware.stat().st_size
    if firmware_size == 0 or firmware_size > app_size:
        raise ValueError(f"Firmware size {firmware_size} does not fit app partition {app_size}")

    factory_specs = [
        {
            "name": "bootloader.bin",
            "path": build_dir / "bootloader.bin",
            "offset": bootloader_offset,
            "max_size": partition_table_offset - bootloader_offset,
        },
        {
            "name": "partitions.bin",
            "path": build_dir / "partitions.bin",
            "offset": partition_table_offset,
            "max_size": nvs_offset - partition_table_offset,
        },
        {
            "name": "ota_data_initial.bin",
            "path": build_dir / "ota_data_initial.bin",
            "offset": otadata_offset,
            "max_size": otadata_size,
            "exact_size": otadata_size,
        },
        {
            "name": "firmware.bin",
            "path": firmware,
            "offset": app_offset,
            "max_size": app_size,
        },
        {
            "name": "spiffs.bin",
            "path": build_dir / "spiffs.bin",
            "offset": spiffs_offset,
            "max_size": spiffs_size,
            "exact_size": spiffs_size,
        },
    ]
    previous_end = 0
    for spec in factory_specs:
        path = spec["path"]
        if not path.is_file():
            raise FileNotFoundError(path)
        size = path.stat().st_size
        if size == 0 or size > spec["max_size"]:
            raise ValueError(f"{spec['name']} size {size} does not fit its flash region {spec['max_size']}")
        if "exact_size" in spec and size != spec["exact_size"]:
            raise ValueError(f"{spec['name']} size {size} does not equal {spec['exact_size']}")
        if spec["offset"] < previous_end:
            raise ValueError(f"{spec['name']} overlaps the previous factory image")
        previous_end = spec["offset"] + size
        spec["size"] = size
    if previous_end > FLASH_SIZE:
        raise ValueError("Factory images exceed the 4MB flash")

    args.output_dir.mkdir(parents=True, exist_ok=True)
    for spec in factory_specs:
        shutil.copy2(spec["path"], args.output_dir / spec["name"])
    shutil.copy2(SDKCONFIG, args.output_dir / SDKCONFIG.name)
    shutil.copy2(PARTITIONS, args.output_dir / "partitions.csv")

    download_base = f"https://github.com/{args.repository}/releases/download/{args.version}"
    factory_images = [
        {
            "name": spec["name"],
            "offset": spec["offset"],
            "size": spec["size"],
            "sha256": sha256(args.output_dir / spec["name"]),
            "url": f"{download_base}/{spec['name']}",
        }
        for spec in factory_specs
    ]
    firmware_hash = next(image["sha256"] for image in factory_images if image["name"] == "firmware.bin")
    manifest = {
        "name": "Waffle",
        "version": args.version,
        "environment": ENVIRONMENT,
        "chipFamily": "ESP32-S3",
        "commit": args.commit.lower(),
        "builtAt": args.built_at,
        "releaseUrl": f"https://github.com/{args.repository}/releases/tag/{args.version}",
        "firmwareUrl": f"{download_base}/firmware.bin",
        "firmwareOffset": app_offset,
        "appSize": app_size,
        "spiffsOffset": spiffs_offset,
        "flashMode": flash["CONFIG_ESPTOOLPY_FLASHMODE"],
        "flashFreq": flash["CONFIG_ESPTOOLPY_FLASHFREQ"],
        "flashSize": flash["CONFIG_ESPTOOLPY_FLASHSIZE"],
        "flashSizeBytes": FLASH_SIZE,
        "sha256": firmware_hash,
        "factoryImages": factory_images,
    }
    manifest_path = args.output_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
    notes = f"""# Waffle {args.version}

Nightly alpha pre-release for `{ENVIRONMENT}`.

- Commit: `{args.commit}`
- Built: `{args.built_at}`
- Flash: `{manifest['flashMode']}`, `{manifest['flashFreq']}`, `{manifest['flashSize']}`
- Firmware SHA-256: `{firmware_hash}`

The normal WebUI update writes only the app partition at `0x10000` with `eraseAll: false`; SPIFFS configuration and messages are preserved.

Factory recovery erases the entire chip and writes `bootloader.bin`, `partitions.bin`, `ota_data_initial.bin`, `firmware.bin`, and `spiffs.bin`. The default SPIFFS image is built from `waffle_platformio/data`. Factory recovery and full erase permanently remove configuration, messages, and NVS data. Alpha builds may be unstable.

If GitHub binary downloads are blocked by browser CORS, download the release assets with the browser links and select them under **Local update files** in the WebUI.
"""
    (args.output_dir / "notes.md").write_text(notes)
    print(manifest_path)
    print(firmware_hash)


if __name__ == "__main__":
    main()
