"""Store one working relay login, encrypted for the current Windows user with DPAPI."""

import ctypes
from ctypes import wintypes
from dataclasses import asdict, dataclass, field
import json
import os
from pathlib import Path
from tempfile import NamedTemporaryFile


@dataclass(frozen=True)
class RemoteSettings:
    host: str
    mqtt_port: int
    udp_port: int
    device: str
    password: str = field(repr=False)

    def connect(self):
        from remote import Remote
        return Remote(self.host, self.mqtt_port, self.udp_port, self.device, self.password)


class Blob(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD), ("data", ctypes.c_void_p)]


def protect(data, *, decrypt=False):
    buffer = ctypes.create_string_buffer(data)
    source = Blob(len(data), ctypes.cast(buffer, ctypes.c_void_p))
    result = Blob()
    crypt = ctypes.WinDLL("crypt32", use_last_error=True)
    convert = crypt.CryptUnprotectData if decrypt else crypt.CryptProtectData
    # No prompt and no machine-wide key. Both calls return a LocalAlloc buffer.
    if not convert(ctypes.byref(source), None, None, None, None, 1, ctypes.byref(result)):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        return ctypes.string_at(result.data, result.size)
    finally:
        ctypes.windll.kernel32.LocalFree(ctypes.c_void_p(result.data))


def profile_path():
    return Path(os.environ["LOCALAPPDATA"]) / "Talker" / "connection.dat"


def read_settings():
    try:
        data = profile_path().read_bytes()
    except FileNotFoundError:
        return None
    return RemoteSettings(**json.loads(protect(data, decrypt=True).decode("utf-8")))


def save_settings(settings):
    data = protect(json.dumps(asdict(settings), ensure_ascii=False).encode("utf-8"))
    atomic_write(profile_path(), data)


def atomic_write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    stream = NamedTemporaryFile(dir=path.parent, delete=False)
    temp = Path(stream.name)
    try:
        with stream:
            stream.write(data)
        os.replace(temp, path)
    finally:
        temp.unlink(missing_ok=True)
