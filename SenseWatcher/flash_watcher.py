"""Back up and flash an ESP-IDF Watcher application in its existing OTA slot."""

import argparse
import binascii
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import time

import serial


PORT = "COM14"
SECTOR_SIZE = 4096
IMAGE_SHA256 = "5826ae63167fd85c356c990b8cc30e0809b6437c7172cc937282ccd5fb36ba40"
ERASED = 0xFFFFFFFF
EXPECTED_PARTITIONS = {
    "nvsfactory": (1, 2, 0x9000, 200 * 1024),
    "otadata": (1, 0, 0x10D000, 2 * SECTOR_SIZE),
    "ota_0": (0, 16, 0x200000, 12 * 1024 * 1024),
    "ota_1": (0, 17, 0xE00000, 12 * 1024 * 1024),
}


def esptool(command, *args, port=None, rom=False, baud=460800, capture=False):
    options = [
        sys.executable, "-m", "esptool", "--chip", "esp32s3",
    ]
    if port is not None:
        options.extend(["--port", port, "--baud", str(baud), "--connect-attempts", "2"])
    if rom:
        options.append("--no-stub")
    result = subprocess.run(
        [*options, command, *map(str, args)],
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None,
        encoding="utf-8", errors="replace",
        env={**os.environ, "PYTHONUTF8": "1"},
    )
    if result.returncode:
        if result.stdout:
            print(result.stdout)
        raise RuntimeError(f"esptool {command} failed (exit {result.returncode})")
    return result.stdout


def check_partition_table(data):
    entries = {}
    for start in range(0, len(data), 32):
        magic, kind, subtype, offset, size, label, _flags = struct.unpack_from(
            "<HBBII16sI", data, start
        )
        if magic != 0x50AA:
            break
        name = label.rstrip(b"\0").decode("ascii")
        entries[name] = (kind, subtype, offset, size)
    for name, expected in EXPECTED_PARTITIONS.items():
        if entries.get(name) != expected:
            raise RuntimeError(f"Unexpected layout for {name}")
    apps = {name for name, entry in entries.items() if entry[0] == 0}
    if apps != {"ota_0", "ota_1"}:
        raise RuntimeError("Unexpected application partitions")


def boot_slot(data):
    if len(data) != 2 * SECTOR_SIZE:
        raise RuntimeError("Incomplete OTA selector")
    if data == b"\xff" * len(data):
        return "ota_0"

    valid = []
    for start in (0, SECTOR_SIZE):
        sequence, state, crc = struct.unpack_from("<I20xII", data, start)
        computed = binascii.crc32(data[start:start + 4], ERASED)
        if 0 < sequence < ERASED and crc == computed and state not in (3, 4):
            valid.append((sequence, state))
    if not valid:
        raise RuntimeError("Cannot determine the boot slot from OTA data")
    sequence, state = max(valid, key=lambda entry: entry[0])
    if state not in (2, ERASED):
        raise RuntimeError("The selected OTA image is pending or has an unexpected state")
    return f"ota_{(sequence - 1) % 2}"


def check_startup(port):
    deadline = time.monotonic() + 12
    with serial.Serial(port=None, baudrate=115200, timeout=0.5) as uart:
        uart.dtr = False
        uart.rts = False
        uart.port = port
        uart.open()
        while time.monotonic() < deadline:
            line = uart.readline().decode("utf-8", errors="replace").strip()
            if "WatcherWalkie" in line:
                print(line)
                if "Ready:" in line or "TX=" in line or "Searching Wi-Fi RF" in line:
                    return True
    return False


def check_application_image(image):
    report = esptool("image_info", "--version", "2", image, capture=True)
    image_details = (
        r"^Chip ID: 9 \(ESP32-S3\)$",
        r"^Flash size: 32MB$",
        r"^Project name: watcher_walkie$",
        r"^Checksum: \S+ \(valid\)$",
        r"^Validation hash: [0-9a-f]{64} \(valid\)$",
    )
    if any(not re.search(field, report, re.M) for field in image_details):
        raise RuntimeError("Expected a verified ESP32-S3 watcher_walkie application image")


def rebuild_application(stage):
    project = Path(__file__).resolve().parent
    stage = stage.resolve()
    sdk = stage / "esp-idf"
    build_project = stage / "project"
    idf = sdk / "tools" / "idf.py"
    if not idf.is_file() or not (build_project / "CMakeLists.txt").is_file():
        raise RuntimeError("Expected an existing Watcher build copy with esp-idf and project")

    for name in ("CMakeLists.txt", "partitions.csv", "sdkconfig.defaults"):
        shutil.copy2(project / name, build_project / name)
    shutil.copytree(project / "main", build_project / "main", dirs_exist_ok=True)
    env = {**os.environ, "IDF_PATH": str(sdk), "PYTHONUTF8": "1",
           "IDF_PYTHON_ENV_PATH": str(Path(sys.executable).parent.parent)}
    result = subprocess.run(
        [sys.executable, str(idf), "-C", str(build_project), "--no-ccache", "build"],
        env=env,
    )
    if result.returncode:
        raise RuntimeError(f"Watcher build failed (exit {result.returncode})")
    return build_project / "build" / "watcher_walkie.bin"


def main(build_image=None, *, port=PORT, rebuild=None):
    port = port.strip()
    if not port:
        raise ValueError("Specify the Watcher programming port, for example --port COM14.")
    if rebuild is not None:
        build_image = rebuild_application(rebuild)

    project = Path(__file__).resolve().parent
    image = build_image if build_image is not None else project / "watcher_walkie.bin"
    firmware = image.read_bytes()
    if build_image is not None:
        check_application_image(image)
    elif hashlib.sha256(firmware).hexdigest() != IMAGE_SHA256:
        raise RuntimeError("The application image differs from the verified build")

    security = esptool("get_security_info", port=port, rom=True, baud=115200, capture=True)
    if "Secure Boot: Disabled" not in security or "Flash Encryption: Disabled" not in security:
        raise RuntimeError("Secure Boot or flash encryption status is incompatible")

    backup = project / time.strftime("watcher-backup-%Y%m%d-%H%M%S")
    backup.mkdir()
    live_table = backup / "partitions.bin"
    esptool("read_flash", "--flash_size", "32MB", "0x8000", SECTOR_SIZE, live_table,
            port=port, rom=True)
    table = live_table.read_bytes()
    if len(table) != SECTOR_SIZE:
        raise RuntimeError("The device partition table is incomplete")
    check_partition_table(table)

    factory = backup / "nvsfactory.bin"
    esptool("read_flash", "--flash_size", "32MB", "0x9000", 200 * 1024, factory,
            port=port, rom=True)
    if factory.stat().st_size != 200 * 1024:
        raise RuntimeError("The 200 KiB factory-data backup is incomplete")

    ota_path = backup / "otadata.bin"
    esptool("read_flash", "--flash_size", "32MB", "0x10d000", 2 * SECTOR_SIZE, ota_path,
            port=port, rom=True)
    slot = boot_slot(ota_path.read_bytes())
    _, _, entry_offset, entry_size = EXPECTED_PARTITIONS[slot]
    sector_bytes = (len(firmware) + SECTOR_SIZE - 1) // SECTOR_SIZE * SECTOR_SIZE
    if sector_bytes > entry_size:
        raise RuntimeError("The image does not fit in the selected application slot")

    checkpoint = backup / f"{slot}-before-{time.strftime('%Y%m%d-%H%M%S')}.bin"
    print(f"Selected {slot} at {entry_offset:#x}; reading {sector_bytes} bytes for recovery.")
    esptool("read_flash", "--flash_size", "32MB", hex(entry_offset), sector_bytes, checkpoint,
            port=port, rom=True)
    original = checkpoint.read_bytes()
    if len(original) != sector_bytes or original[0] != 0xE9:
        raise RuntimeError("The selected slot did not yield a complete ESP application backup")

    if original[:len(firmware)] != firmware:
        esptool("write_flash", "--flash_size", "keep", hex(entry_offset), image, port=port)
        print(f"Verified application write at {entry_offset:#x}. Recovery file: {checkpoint}")
    else:
        print("The verified application is already present in the selected slot.")

    try:
        started = check_startup(port)
    except serial.SerialException as error:
        print(f"Application verified. Could not check startup logs on {port}: {error}", file=sys.stderr)
        return
    if started:
        print("Watcher application is running.")
    else:
        print(f"No Watcher application status line was seen on {port} after reset.")


if __name__ == "__main__":
    sys.stdout.reconfigure(errors="backslashreplace")
    sys.stderr.reconfigure(errors="backslashreplace")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=PORT, help="Watcher programming serial port")
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--image", type=Path, help="Application binary from a new ESP-IDF build")
    inputs.add_argument("--rebuild", type=Path, metavar="STAGE",
                        help="Build the current source in an existing ASCII-path copy, then flash")
    args = parser.parse_args()
    try:
        main(args.image, port=args.port, rebuild=args.rebuild)
    except (OSError, RuntimeError, ValueError) as error:
        sys.exit(str(error))
