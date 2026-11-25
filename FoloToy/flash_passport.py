"""Install the FoloToy application or restore a saved OTA slot."""

import argparse
import binascii
from datetime import datetime
from functools import cache
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

from serial.tools import list_ports


ROOT = Path(__file__).resolve().parent
SECTOR = 0x1000
ERASED = 0xFFFFFFFF
PARTITIONS = {
    "nvs": (1, 2, 0x9000, 0x4000),
    "otadata": (1, 0, 0xD000, 2 * SECTOR),
    "phy_init": (1, 1, 0xF000, SECTOR),
    "ota_0": (0, 0x10, 0x20000, 0x2F0000),
    "ota_1": (0, 0x11, 0x310000, 0x2F0000),
    "assets": (1, 0x82, 0x600000, 0x200000),
}


@cache
def esptool_python():
    def sdk_python(env_dir):
        return env_dir / ("Scripts/python.exe" if os.name == "nt" else "bin/python")

    candidates = [Path(sys.executable)]
    env_path = os.environ.get("IDF_PYTHON_ENV_PATH")
    if env_path:
        candidates.append(sdk_python(Path(env_path)))
    candidates.append(sdk_python(ROOT.parent / "esp-idf-tools-v6.1.1" / "python_env" / "idf6.1_py3.15_env"))
    for python in dict.fromkeys(candidates):
        if not python.is_file():
            continue
        version = subprocess.run(
            [str(python), "-m", "esptool", "version"], capture_output=True,
            encoding="utf-8", errors="replace", check=False,
        )
        match = re.search(r"^5\.(\d+)\.\d+$", version.stdout, re.M)
        if version.returncode == 0 and match and int(match[1]) >= 6:
            print(f"Using esptool {match[0]} from {python}", flush=True)
            return str(python)
    raise RuntimeError('This script requires esptool 5.6 or later in the 5.x series. '
                       'Run it with the ESP-IDF Python or install it with '
                       'python -m pip install "esptool>=5.6,<6".')


def esptool(*args, capture=False):
    result = subprocess.run(
        [esptool_python(), "-m", "esptool", "--chip", "esp32c3", *map(str, args)],
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None,
        encoding="utf-8", errors="replace", check=False,
    )
    if result.returncode:
        if result.stdout:
            print(result.stdout, end="")
        raise RuntimeError(f"esptool failed with exit code {result.returncode}")
    return result.stdout or ""


def check_application(image, *, restoring=False):
    report = esptool("image-info", image, capture=True)
    fields = (
        r"^Chip ID: 5 \(ESP32-C3\)$",
        r"^Flash size: 8MB$",
        r"^Checksum: \S+ \(valid\)$",
        r"^Validation hash: [0-9a-f]{64} \(valid\)$",
        r"^Project name: \S+$" if restoring else r"^Project name: passport_walkie$",
    )
    if any(not re.search(field, report, re.M) for field in fields):
        raise RuntimeError(f"Expected a valid FoloToy ESP32-C3 application image: {image}")


def check_partitions(data):
    if len(data) != SECTOR:
        raise RuntimeError("Incomplete partition read")
    found = {}
    for start in range(0, SECTOR, 32):
        magic, kind, subtype, offset, size, name, _ = struct.unpack_from("<HBBII16sI", data, start)
        if magic != 0x50AA:
            break
        found[name.split(b"\0", 1)[0].decode("ascii")] = (kind, subtype, offset, size)
    if found != PARTITIONS:
        raise RuntimeError("Partition layout differs from the AI Passport v1.0.0 8 MB layout")


def boot_slot(data):
    if len(data) != 2 * SECTOR:
        raise RuntimeError("Incomplete OTA selector")
    if data == b"\xff" * len(data):
        return 0
    valid = []
    for start in (0, SECTOR):
        sequence, state, crc = struct.unpack_from("<I20xII", data, start)
        expected = binascii.crc32(data[start:start + 4], ERASED)
        if 0 < sequence < ERASED and crc == expected and state not in (3, 4):
            valid.append((sequence, state))
    if not valid:
        raise RuntimeError("Could not determine the active OTA slot")
    sequence, state = max(valid)
    if state not in (2, ERASED):
        raise RuntimeError("The active OTA image is pending validation")
    return (sequence - 1) % 2


def recovery_slot(image):
    for slot in (0, 1):
        offset = PARTITIONS[f"ota_{slot}"][2]
        if image.name == f"ota_{slot}-before-{offset:#x}.bin":
            return slot
    raise RuntimeError("The recovery filename must identify its original OTA slot and offset")


def install(port_name, image, *, restoring=False):
    port = next((p for p in list_ports.comports() if p.device.casefold() == port_name.casefold()), None)
    if port is None or (port.vid, port.pid) != (0x303A, 0x1001):
        raise RuntimeError(f"{port_name} is not an Espressif USB Serial/JTAG port")
    image = image.resolve(strict=True)
    check_application(image, restoring=restoring)
    firmware = image.read_bytes()
    if len(firmware) > PARTITIONS["ota_0"][3]:
        raise RuntimeError("The image is too large for an OTA slot")
    restored_slot = recovery_slot(image) if restoring else None
    if restoring and len(firmware) != PARTITIONS[f"ota_{restored_slot}"][3]:
        raise RuntimeError("The recovery file must contain a complete OTA slot")

    serial_args = ("--port", port.device, "--connect-attempts", "2")
    rom_args = (*serial_args, "--baud", "115200", "--no-stub")
    if "Detected flash size: 8MB" not in esptool(*rom_args, "flash-id", capture=True):
        raise RuntimeError("Expected an 8 MB ESP32-C3")
    security = esptool(*rom_args, "get-security-info", capture=True)
    if "Secure Boot: Disabled" not in security or "Flash Encryption: Disabled" not in security:
        raise RuntimeError("Unexpected Secure Boot or flash encryption configuration")

    backup = ROOT / "backups" / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    backup.mkdir(parents=True)
    flash_args = (*serial_args, "--baud", "460800")
    table = backup / "partition-table.bin"
    esptool(*flash_args, "read-flash", "0x8000", hex(SECTOR), table)
    check_partitions(table.read_bytes())
    selector = backup / "otadata.bin"
    esptool(*flash_args, "read-flash", "0xd000", hex(2 * SECTOR), selector)
    slot = restored_slot if restoring else boot_slot(selector.read_bytes())
    _, _, offset, size = PARTITIONS[f"ota_{slot}"]

    checkpoint = backup / f"ota_{slot}-before-{offset:#x}.bin"
    print(f"Backing up ota_{slot} at {offset:#x} to {checkpoint}", flush=True)
    esptool(*flash_args, "read-flash", hex(offset), hex(size), checkpoint)
    original = checkpoint.read_bytes()
    if len(original) != size:
        raise RuntimeError("Could not back up the complete OTA slot")
    if not restoring:
        check_application(checkpoint, restoring=True)
    if not original.startswith(firmware):
        esptool(*flash_args, "write-flash", "--flash-size", "keep", hex(offset), image)
        print(f"Verified application write to ota_{slot} at {offset:#x}.")
    else:
        print(f"The application is already present in ota_{slot}.")
    print(f"Recovery file: {checkpoint}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="AI Passport serial port")
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--image", type=Path, default=ROOT / "build" / "passport_walkie.bin")
    inputs.add_argument("--restore", type=Path, help="An ota_X-before-0x....bin backup")
    args = parser.parse_args()
    try:
        install(args.port, args.restore or args.image, restoring=args.restore is not None)
    except (OSError, RuntimeError, ValueError) as exc:
        sys.exit(str(exc))


if __name__ == "__main__":
    main()
