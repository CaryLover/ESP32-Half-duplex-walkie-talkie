"""Persistent device groups shared by the relay and the admin service."""

from contextlib import contextmanager
import json
from pathlib import Path
import secrets
import sqlite3
import time

from core import DEVICE_ID

RELAY_USER = "_relay"


def load_devices(path: Path) -> dict[str, str]:
    def unique_pairs(pairs):
        data = dict(pairs)
        if len(data) != len(pairs):
            raise ValueError("Duplicate device ID in devices.json")
        return data

    data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique_pairs)
    if not isinstance(data, dict) or not data:
        raise ValueError("devices.json must contain an object mapping device IDs to groups")
    for device, group in data.items():
        if (not DEVICE_ID.fullmatch(device) or device == RELAY_USER
                or not isinstance(group, str) or not DEVICE_ID.fullmatch(group)):
            raise ValueError("Invalid device or group in devices.json")
    return data


class Registry:
    def __init__(self, path: Path):
        self.path = path

    @contextmanager
    def connection(self):
        db = sqlite3.connect(self.path, timeout=2, isolation_level=None)
        db.row_factory = sqlite3.Row
        try:
            db.execute("PRAGMA foreign_keys = ON")
            yield db
        finally:
            db.close()

    @contextmanager
    def write(self):
        with self.connection() as db:
            db.execute("BEGIN IMMEDIATE")
            yield db
            db.commit()

    def initialize(self, source: Path | None = None):
        with self.connection() as db:
            deadline = time.monotonic() + 2
            while True:
                try:
                    db.execute("PRAGMA journal_mode = WAL").fetchone()
                    break
                except sqlite3.OperationalError as error:
                    if error.sqlite_errorcode != sqlite3.SQLITE_BUSY or time.monotonic() >= deadline:
                        raise
                    # Both services may open the new database before either switches it to WAL.
                    time.sleep(0.05)
        with self.write() as db:
            db.execute("CREATE TABLE IF NOT EXISTS groups (id TEXT PRIMARY KEY, name TEXT NOT NULL)")
            db.execute("""CREATE TABLE IF NOT EXISTS devices (
                id TEXT PRIMARY KEY, name TEXT NOT NULL, group_id TEXT NOT NULL REFERENCES groups(id),
                state TEXT NOT NULL CHECK (state IN ('enabled', 'disabled', 'creating', 'enabling',
                                                     'disabling', 'resetting', 'deleting')),
                generation TEXT NOT NULL, error TEXT)""")
            db.execute("CREATE TABLE IF NOT EXISTS metadata (key TEXT PRIMARY KEY, value TEXT NOT NULL)")
            db.execute("""CREATE TABLE IF NOT EXISTS relay_status (
                id INTEGER PRIMARY KEY CHECK (id = 1), updated REAL NOT NULL, ready TEXT NOT NULL)""")
            if source is None or db.execute("SELECT 1 FROM metadata WHERE key = 'legacy_import'").fetchone():
                return
            devices = load_devices(source)
            for group in sorted(set(devices.values())):
                db.execute("INSERT INTO groups VALUES (?, ?) ON CONFLICT(id) DO NOTHING", (group, group))
            for device, group in devices.items():
                db.execute("""INSERT INTO devices VALUES (?, ?, ?, 'enabled', ?, NULL)
                              ON CONFLICT(id) DO NOTHING""", (device, device, group, secrets.token_hex(16)))
            db.execute("INSERT INTO metadata VALUES ('legacy_import', '1')")

    def admin_password_hash(self, user):
        with self.connection() as db:
            row = db.execute("SELECT value FROM metadata WHERE key = ?", (f"admin_password:{user}",)).fetchone()
        return row["value"] if row is not None else None

    def set_admin_password_hash(self, user, password_hash):
        with self.write() as db:
            db.execute("""INSERT INTO metadata (key, value) VALUES (?, ?)
                          ON CONFLICT(key) DO UPDATE SET value = excluded.value""",
                       (f"admin_password:{user}", password_hash))

    def enabled(self):
        with self.connection() as db:
            return {row["id"]: (row["group_id"], row["generation"])
                    for row in db.execute("SELECT id, group_id, generation FROM devices WHERE state = 'enabled'")}

    def record_readiness(self, ready):
        with self.write() as db:
            db.execute("INSERT OR REPLACE INTO relay_status VALUES (1, ?, ?)", (time.time(), json.dumps(ready)))

    def listing(self):
        with self.connection() as db:
            db.execute("BEGIN")
            devices = [dict(row) for row in db.execute("SELECT * FROM devices ORDER BY id")]
            groups = [dict(row) for row in db.execute("SELECT * FROM groups ORDER BY id")]
            snapshot = db.execute("SELECT updated, ready FROM relay_status WHERE id = 1").fetchone()
        ready = None
        if snapshot is not None and 0 <= time.time() - snapshot["updated"] < 5:
            ready = json.loads(snapshot["ready"])
        for device in devices:
            generation = device.pop("generation")
            device["voice_ready"] = (False if device["state"] != "enabled" else
                                     None if ready is None else ready.get(device["id"]) == generation)
        return devices, groups
