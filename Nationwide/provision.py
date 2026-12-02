"""Generate a first-run EMQX account file and the relay's device allowlist."""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import secrets
import tempfile

LABEL = re.compile(r"[a-zA-Z0-9_-]{1,32}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("devices", metavar="DEVICE:GROUP", nargs="+")
    args = parser.parse_args()
    devices = {}
    for spec in args.devices:
        device, _, group = spec.partition(":")
        if (not LABEL.fullmatch(device) or not LABEL.fullmatch(group)
                or device in devices or device == "_relay"):
            parser.error(f"Invalid or duplicate DEVICE:GROUP: {spec!r}")
        devices[device] = group

    root = Path(__file__).resolve().parent
    runtime = root / "runtime"
    if runtime.exists():
        parser.error("Configuration already exists. Keep it when adding devices via the Talker admin console.")

    relay_password = secrets.token_urlsafe(24)
    with tempfile.TemporaryDirectory(prefix=".talker-", dir=root) as staging:
        output = Path(staging) / "runtime"
        output.mkdir(mode=0o700)
        accounts = output / "users.csv"
        allowed = output / "devices.json"
        with accounts.open("x", encoding="utf-8", newline="") as file:
            writer = csv.writer(file, lineterminator="\n")
            writer.writerow(("user_id", "password", "is_superuser"))
            writer.writerow(("_relay", relay_password, "false"))
            for device in devices:
                writer.writerow((device, secrets.token_urlsafe(24), "false"))
        with allowed.open("x", encoding="utf-8") as file:
            json.dump(devices, file, indent=2)
            file.write("\n")
        for path in (accounts, allowed):
            path.chmod(0o644)
        for name, entry in (
            ("emqx.env", f"EMQX_NODE__COOKIE={secrets.token_urlsafe(32)}"),
            ("relay.env", f"TALKER_RELAY_PASSWORD={relay_password}"),
        ):
            fd = os.open(output / name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as file:
                file.write(entry + "\n")
        output.rename(runtime)
    print(f"Created {len(devices)} device accounts in runtime/users.csv.")


if __name__ == "__main__":
    main()
