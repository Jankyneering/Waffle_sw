import argparse
import csv
import hashlib
import json
import math
import re
import shutil
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ENVIRONMENT = "lolin-s3-mini-sx1278-debug"
ENVIRONMENTS = (DEFAULT_ENVIRONMENT, "lolin-s3-mini-sx1278-release")
CHANNELS = ("alpha", "nightly", "release")
PARTITIONS = ROOT / "waffle_platformio" / "partitions.csv"
DATA_DIR = ROOT / "waffle_platformio" / "data"
FLASH_SIZE = 4 * 1024 * 1024
EXPECTED_FLASH = {
    "CONFIG_ESPTOOLPY_FLASHMODE": "dio",
    "CONFIG_ESPTOOLPY_FLASHFREQ": "80m",
    "CONFIG_ESPTOOLPY_FLASHSIZE": "4MB",
}
VERSION_PATTERNS = {
    "alpha": r"alpha-(?:\d{8}-\d{6}|[A-Za-z0-9][A-Za-z0-9_.-]*-\d{8}-\d{6})",
    "nightly": r"(?:nightly|rc)-\d{8}-\d{6}",
    "release": r"v\d+\.\d+\.\d+(?:[-+][A-Za-z0-9.-]+)?",
}


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--version", required=True)
    parser.add_argument("--built-at", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--environment", choices=ENVIRONMENTS, default=DEFAULT_ENVIRONMENT)
    parser.add_argument("--channel", choices=CHANNELS, default="alpha")
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--output-dir", type=Path, default=ROOT / "release")
    parser.add_argument(
        "--validate-only",
        action="store_true",
        help="validate CLI, channel, and factory inputs without reading build artifacts",
    )
    return parser.parse_args()


def partition_rows():
    with PARTITIONS.open(newline="") as handle:
        for row in csv.reader(handle):
            cells = [cell.strip() for cell in row]
            if cells and cells[0] and not cells[0].startswith("#"):
                yield cells


def sdk_value(text, key, config_path):
    match = re.search(rf'^{re.escape(key)}="([^"]+)"$', text, re.MULTILINE)
    if not match:
        raise ValueError(f"Missing {key} in {config_path}")
    return match.group(1)


def sdk_raw_value(text, key, config_path):
    match = re.search(rf"^{re.escape(key)}=(\S+)$", text, re.MULTILINE)
    if not match:
        raise ValueError(f"Missing {key} in {config_path}")
    return match.group(1)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def validate_factory_defaults(data_dir=DATA_DIR):
    data_dir = Path(data_dir)
    expected_files = {"config.json", "messages.csv", "ringtones.json"}
    actual_files = {path.name for path in data_dir.iterdir()}
    if actual_files != expected_files or any(not (data_dir / name).is_file() for name in actual_files):
        raise ValueError("Factory data must contain only config.json, messages.csv, and ringtones.json")

    config = json.loads((data_dir / "config.json").read_text())
    ringtones = json.loads((data_dir / "ringtones.json").read_text())
    if not isinstance(config, dict) or not isinstance(ringtones, dict):
        raise ValueError("Factory config and ringtones must be JSON objects")
    errors = []

    config_keys = {
        "ADDRESSES", "BACKLIGHT_SLEEP_TIME", "CALLSIGN", "DAPNET_PASS", "DAPNET_USER",
        "DEBUG_VERBOSE", "DISPLAY_SLEEP_TIME", "FREQUENCY", "LOGGERS", "MSG_NEWEST_FIRST",
        "NTFY_ENABLED", "NTFY_PASS", "NTFY_POLL_INTERVAL_SEC", "NTFY_TOPIC", "NTFY_URL",
        "NTFY_USER", "OFFSET", "PAGER_NAME", "REPEATER_NAME_SYNC_RIC", "SCROLL_SPEED", "TIMEZONE_OFFSET_H",
        "TIME_RIC_FALLBACK", "TIME_SOURCE", "WIFI_CHECK_INTERVAL_MIN", "WIFI_ENABLED",
        "WIFI_RF_HANDOFF_TIMEOUT_SEC", "WIFI_RF_MODE", "WIFI_NETWORKS", "XTIME_ADDRESS",
    }
    ric_keys = {"a", "en", "no", "vi", "bu", "fl", "pr", "rt", "vb", "c"}

    def require(condition, message):
        if not condition:
            errors.append(message)

    def reject_unknown(value, allowed, label):
        if not isinstance(value, dict):
            return
        unknown = sorted(set(value) - allowed)
        require(not unknown, f"{label} has unknown keys: {', '.join(unknown)}")

    reject_unknown(config, config_keys, "config")
    loggers = config.get("LOGGERS")
    require(isinstance(loggers, dict), "LOGGERS must be an object")
    reject_unknown(loggers, {"SYSTEM", "MAIN", "UI", "LED", "RADIO", "WIFI", "SPIFFS"}, "LOGGERS")
    reject_unknown(ringtones, {"CUSTOM_RINGTONES"}, "ringtones")

    require(config.get("PAGER_NAME") == "Waffle", "PAGER_NAME must be Waffle")
    require(config.get("CALLSIGN") in ("", "N0CALL"), "CALLSIGN must be blank or N0CALL")
    require(config.get("XTIME_ADDRESS") in (-1, 208), "XTIME_ADDRESS must be blank or 208")
    require(config.get("REPEATER_NAME_SYNC_RIC") == 8, "REPEATER_NAME_SYNC_RIC must be 8")
    require(config.get("SCROLL_SPEED") == 2, "SCROLL_SPEED must be 2 (Fast)")
    require(config.get("WIFI_RF_MODE") == "rf_only", "WIFI_RF_MODE must be rf_only")
    require(config.get("WIFI_RF_HANDOFF_TIMEOUT_SEC") == 600,
            "WIFI_RF_HANDOFF_TIMEOUT_SEC must be 600")
    for key in ("FREQUENCY", "OFFSET"):
        value = config.get(key)
        require(isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value),
                f"{key} must be a finite number")
    for key in ("WIFI_ENABLED", "NTFY_ENABLED"):
        require(config.get(key) is False, f"{key} must be false")
    for key in ("DAPNET_USER", "DAPNET_PASS", "NTFY_USER", "NTFY_PASS", "NTFY_TOPIC"):
        require(config.get(key) == "", f"{key} must be blank")
    require(config.get("NTFY_URL") in ("", "https://ntfy.sh"), "NTFY_URL must be blank or the default service")

    addresses = config.get("ADDRESSES")
    require(isinstance(addresses, list) and len(addresses) == 32, "ADDRESSES must contain 32 slots")
    if isinstance(addresses, list):
        for index, slot in enumerate(addresses):
            if not isinstance(slot, dict):
                errors.append(f"ADDRESSES[{index}] must be an object")
                continue
            reject_unknown(slot, ric_keys, f"ADDRESSES[{index}]")
            require(slot.get("a") == -1, f"ADDRESSES[{index}].a must be -1")
            require(slot.get("c") == "", f"ADDRESSES[{index}].c must be blank")
            for key in ("en", "no", "vi", "bu", "fl", "pr", "rt", "vb"):
                require(slot.get(key) == 0, f"ADDRESSES[{index}].{key} must be 0")

    networks = config.get("WIFI_NETWORKS")
    require(isinstance(networks, list), "WIFI_NETWORKS must be an array")
    if isinstance(networks, list):
        for index, network in enumerate(networks):
            if not isinstance(network, dict):
                errors.append(f"WIFI_NETWORKS[{index}] must be an object")
                continue
            reject_unknown(network, {"ssid", "pass"}, f"WIFI_NETWORKS[{index}]")
            require(network.get("ssid") == "", f"WIFI_NETWORKS[{index}].ssid must be blank")
            require(network.get("pass") == "", f"WIFI_NETWORKS[{index}].pass must be blank")

    custom = ringtones.get("CUSTOM_RINGTONES")
    require(isinstance(custom, list) and len(custom) == 10, "CUSTOM_RINGTONES must contain 10 slots")
    if isinstance(custom, list):
        for index, ringtone in enumerate(custom):
            if not isinstance(ringtone, dict):
                errors.append(f"CUSTOM_RINGTONES[{index}] must be an object")
                continue
            reject_unknown(ringtone, {"name", "notes"}, f"CUSTOM_RINGTONES[{index}]")
            require(ringtone.get("name") == "", f"CUSTOM_RINGTONES[{index}].name must be blank")
            notes = ringtone.get("notes")
            require(notes == [], f"CUSTOM_RINGTONES[{index}].notes must be empty")
            if isinstance(notes, list):
                for note_index, note in enumerate(notes):
                    reject_unknown(note, {"n", "d"}, f"CUSTOM_RINGTONES[{index}].notes[{note_index}]")

    require((data_dir / "messages.csv").read_bytes().strip() == b"", "messages.csv must be empty")
    if errors:
        raise ValueError("Factory defaults are not release-safe: " + "; ".join(errors))


def main():
    args = parse_args()
    if not re.fullmatch(VERSION_PATTERNS[args.channel], args.version):
        raise ValueError(f"Version does not match the {args.channel} channel format")
    if not re.fullmatch(r"[0-9a-fA-F]{40}", args.commit):
        raise ValueError("Commit must be a full git SHA")
    if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", args.repository):
        raise ValueError("Repository must use owner/name format")
    try:
        datetime.strptime(args.built_at, "%Y-%m-%dT%H:%M:%SZ")
    except ValueError as error:
        raise ValueError("Built time must use YYYY-MM-DDTHH:MM:SSZ format") from error
    validate_factory_defaults()
    if args.validate_only:
        print(f"Packaging inputs valid for {args.channel}/{args.environment}")
        return

    environment = args.environment
    sdkconfig_path = ROOT / "waffle_platformio" / f"sdkconfig.{environment}"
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

    sdkconfig = sdkconfig_path.read_text()
    flash = {key: sdk_value(sdkconfig, key, sdkconfig_path) for key in EXPECTED_FLASH}
    if flash != EXPECTED_FLASH:
        raise ValueError(f"Unsupported flash configuration: {flash}")
    bootloader_offset = int(sdk_raw_value(sdkconfig, "CONFIG_BOOTLOADER_OFFSET_IN_FLASH", sdkconfig_path), 0)
    partition_table_offset = int(sdk_raw_value(sdkconfig, "CONFIG_PARTITION_TABLE_OFFSET", sdkconfig_path), 0)
    if bootloader_offset != 0x0 or partition_table_offset != 0x8000:
        raise ValueError("Unsupported bootloader or partition-table offset")
    if not bootloader_offset < partition_table_offset < nvs_offset:
        raise ValueError("Bootloader, partition table, and NVS offsets are inconsistent")

    build_dir = args.build_dir or ROOT / "waffle_platformio" / ".pio" / "build" / environment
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
    shutil.copy2(sdkconfig_path, args.output_dir / sdkconfig_path.name)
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
        "channel": args.channel,
        "environment": environment,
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
    channel_titles = {
        "alpha": "Alpha pre-release",
        "nightly": "Nightly/RC pre-release",
        "release": "Stable release",
    }
    channel_warnings = {
        "alpha": "Alpha builds may be unstable.",
        "nightly": "Nightly/RC builds may be unstable.",
        "release": "This is a stable release.",
    }
    notes = f"""# Waffle {args.version}

{channel_titles[args.channel]} for `{environment}` on the `{args.channel}` channel.

- Commit: `{args.commit}`
- Built: `{args.built_at}`
- Flash: `{manifest['flashMode']}`, `{manifest['flashFreq']}`, `{manifest['flashSize']}`
- Firmware SHA-256: `{firmware_hash}`

The normal WebUI update writes only the app partition at `0x10000` with `eraseAll: false`; SPIFFS configuration and messages are preserved.

Factory recovery erases the entire chip and writes `bootloader.bin`, `partitions.bin`, `ota_data_initial.bin`, `firmware.bin`, and `spiffs.bin`. The default SPIFFS image is built from `waffle_platformio/data`. Every channel's packaging rejects populated RIC slots, personal callsigns, messages, credentials, custom ringtones, and unknown or legacy fields; `N0CALL`, time RIC `208`, and repeater-name sync RIC `8` are allowed factory defaults. Factory recovery and full erase permanently remove configuration, messages, and NVS data. {channel_warnings[args.channel]}

If GitHub binary downloads are blocked by browser CORS, download the release assets with the browser links and select them under **Local update files** in the WebUI.
"""
    (args.output_dir / "notes.md").write_text(notes)
    print(manifest_path)
    print(firmware_hash)


if __name__ == "__main__":
    main()
