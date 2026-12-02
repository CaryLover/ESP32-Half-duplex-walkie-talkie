"""Coordinate device registration with EMQX and SQLite."""

import base64
import json
import logging
import secrets
import threading
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener

from core import DEVICE_ID
from registry import RELAY_USER

log = logging.getLogger(__name__)
PENDING = {
    "create": "creating", "enable": "enabling", "disable": "disabling",
    "reset": "resetting", "delete": "deleting",
}
PASSWORD_ACTIONS = {"create", "enable", "reset"}


class Problem(Exception):
    def __init__(self, message, status=400):
        super().__init__(message)
        self.status = status


class BrokerError(Exception):
    pass


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


class Emqx:
    AUTH = "/authentication/password_based:built_in_database"

    def __init__(self, base_url, key, secret):
        url = urlsplit(base_url)
        if (url.scheme not in {"http", "https"} or not url.hostname or url.username is not None
                or url.path not in {"", "/"} or url.query or url.fragment or not key or not secret):
            raise ValueError("EMQX URL and API credentials are required")
        self.base_url = base_url.rstrip("/") + "/api/v5"
        self.authorization = "Basic " + base64.b64encode(f"{key}:{secret}".encode()).decode()
        self.opener = build_opener(ProxyHandler({}), NoRedirect())

    def request(self, method, path, expected, payload=None):
        body = None if payload is None else json.dumps(payload).encode()
        request = Request(self.base_url + path, body, method=method, headers={
            "Authorization": self.authorization, "Accept": "application/json", "Content-Type": "application/json",
        })
        try:
            with self.opener.open(request, timeout=4) as response:
                status, data = response.status, response.read(2_000_000)
        except HTTPError as error:
            status, data = error.code, b""
            error.close()
        except (OSError, URLError) as error:
            raise BrokerError("EMQX 请求超时或连接失败，请检查连接后重试。") from error
        if status not in expected:
            raise BrokerError(f"EMQX 请求失败（HTTP {status}）。请核对 API 权限或账号状态后重试。")
        try:
            return status, json.loads(data) if data else None
        except (ValueError, UnicodeError) as error:
            raise BrokerError("EMQX 返回了无法识别的数据。") from error

    def user_path(self, device):
        return f"{self.AUTH}/users/{quote(device, safe='')}"

    def user_exists(self, device):
        status, _ = self.request("GET", self.user_path(device), {200, 404})
        if status == 404:
            self.request("GET", self.AUTH, {200})
        return status == 200

    def create(self, device, password):
        self.request("POST", f"{self.AUTH}/users", {201},
                     {"user_id": device, "password": password, "is_superuser": False})

    def reset(self, device, password):
        self.request("PUT", self.user_path(device), {200}, {"password": password, "is_superuser": False})

    def remove(self, device):
        status, _ = self.request("DELETE", self.user_path(device), {204, 404})
        if status == 404:
            self.request("GET", self.AUTH, {200})

    def disconnect(self, device):
        self.request("DELETE", f"/clients/{quote(device, safe='')}", {204, 404})

    def online(self):
        online = set()
        page = 1
        while True:
            query = urlencode({"page": page, "limit": 100, "conn_state": "connected"})
            _, response = self.request("GET", f"/clients?{query}", {200})
            try:
                data, meta = response["data"], response["meta"]
                if not isinstance(data, list) or not isinstance(meta, dict):
                    raise TypeError
                for client in data:
                    if client.get("connected") is True and client.get("username") == client["clientid"]:
                        online.add(client["clientid"])
                if not data or not meta.get("hasnext", len(data) == 100):
                    return online
                page += 1
            except (AttributeError, TypeError, KeyError) as error:
                raise BrokerError("EMQX 返回了无法识别的连接状态。") from error


def identifier(value, *, device=False):
    if not isinstance(value, str) or not DEVICE_ID.fullmatch(value) or (device and value == RELAY_USER):
        raise Problem("ID 须为 1–32 位英文字母、数字、下划线或连字符。设备 ID 不能使用 _relay。")
    return value


def label(value):
    if not isinstance(value, str) or not 1 <= len(value.strip()) <= 64 or not value.strip().isprintable():
        raise Problem("名称须为 1–64 个可显示字符。")
    return value.strip()


def mqtt_password(value):
    if not isinstance(value, str) or "\x00" in value or not 1 <= len(value.encode()) <= 128:
        raise Problem("请输入 MQTT 密码（最多 128 字节）。")
    return value


class Management:
    def __init__(self, registry, broker):
        self.registry = registry
        self.broker = broker
        self.mutation = threading.Lock()

    def listing(self):
        devices, groups = self.registry.listing()
        try:
            online = self.broker.online()
        except BrokerError:
            online = None
        for row in devices:
            row["mqtt_online"] = None if online is None else row["id"] in online
        return {"devices": devices, "groups": groups, "broker_available": online is not None}

    @staticmethod
    def require_group(db, group):
        if not db.execute("SELECT 1 FROM groups WHERE id = ?", (group,)).fetchone():
            raise Problem("指定群组不存在。", 404)

    @staticmethod
    def device(db, device):
        row = db.execute("SELECT * FROM devices WHERE id = ?", (device,)).fetchone()
        if not row:
            raise Problem("设备不存在。", 404)
        return row

    def perform(self, actor, entity, action, data):
        target = identifier(data.get("id"), device=entity == "device")
        if not self.mutation.acquire(blocking=False):
            raise Problem("另一项管理操作正在执行，请稍后重试。", 409)
        try:
            if entity == "group":
                self.group(action, target, data)
            elif action == "edit":
                self.edit(target, data)
            else:
                self.change(action, target, data)
        except Exception:
            log.info("admin=%s entity=%s operation=%s id=%s outcome=failed", actor, entity, action, target)
            raise
        else:
            log.info("admin=%s entity=%s operation=%s id=%s outcome=completed", actor, entity, action, target)
        finally:
            self.mutation.release()

    def group(self, action, group, data):
        name = label(data.get("name"))
        with self.registry.write() as db:
            if action == "create":
                if db.execute("SELECT 1 FROM groups WHERE id = ?", (group,)).fetchone():
                    raise Problem("群组 ID 已存在。", 409)
                db.execute("INSERT INTO groups VALUES (?, ?)", (group, name))
            else:
                self.require_group(db, group)
                db.execute("UPDATE groups SET name = ? WHERE id = ?", (name, group))

    def edit(self, device, data):
        group, name = identifier(data.get("group_id")), label(data.get("name"))
        with self.registry.write() as db:
            row = self.device(db, device)
            if row["state"] not in {"enabled", "disabled"}:
                raise Problem("请先处理设备待完成的操作。", 409)
            self.require_group(db, group)
            generation = row["generation"] if group == row["group_id"] else secrets.token_hex(16)
            db.execute("UPDATE devices SET name = ?, group_id = ?, generation = ? WHERE id = ?",
                       (name, group, generation, device))

    def change(self, action, device, data):
        if action in {"delete", "cancel"} and data.get("confirm") != device:
            raise Problem("请输入设备 ID 确认删除。")
        with self.registry.connection() as db:
            row = db.execute("SELECT * FROM devices WHERE id = ?", (device,)).fetchone()
        if action == "cancel":
            if not row or row["state"] != "creating":
                raise Problem("只有待完成的新建设备可以取消。", 409)
            if self.broker.user_exists(device):
                raise Problem("请先在 EMQX 确认同名账号的归属及状态，再取消新建登记。", 409)
            with self.registry.write() as db:
                db.execute("DELETE FROM devices WHERE id = ?", (device,))
            return

        password = mqtt_password(data.get("password")) if action in PASSWORD_ACTIONS else None
        state = PENDING[action]
        previous_state = {"create": None, "enable": "disabled", "disable": "enabled", "reset": "enabled"}
        if row is None and action != "create":
            if action == "delete":
                return
            raise Problem("设备不存在。", 404)
        retry = row is not None and row["state"] == state
        allowed = {"enabled", "disabled"} if action == "delete" else {previous_state[action]}
        if not retry and (row["state"] if row else None) not in allowed:
            if action in {"enable", "disable"} and row["state"] == ("enabled" if action == "enable" else "disabled"):
                return
            raise Problem("设备已存在，或当前状态不支持此操作。", 409)

        if action == "create" and not retry:
            group, name = identifier(data.get("group_id")), label(data.get("name"))
            with self.registry.connection() as db:
                self.require_group(db, group)
            if self.broker.user_exists(device):
                raise Problem("EMQX 已有同名 MQTT 账号，请使用其他设备 ID。", 409)
            with self.registry.write() as db:
                db.execute("INSERT INTO devices VALUES (?, ?, ?, ?, ?, NULL)",
                           (device, name, group, state, secrets.token_hex(16)))
        elif action == "create":
            if (("group_id" in data and identifier(data["group_id"]) != row["group_id"])
                    or ("name" in data and label(data["name"]) != row["name"])):
                raise Problem("请先完成待处理的登记，再修改设备名称或群组。", 409)
        elif not retry:
            with self.registry.write() as db:
                db.execute("UPDATE devices SET state = ?, generation = ?, error = NULL WHERE id = ?",
                           (state, secrets.token_hex(16), device))

        try:
            if action in {"create", "enable"}:
                if (retry or action == "enable") and self.broker.user_exists(device):
                    raise Problem("EMQX 中已有同名账号，无法确认归属。请在 Dashboard 核对后处理，再重试。", 409)
                self.broker.create(device, password)
            elif action == "reset":
                self.broker.reset(device, password)
                self.broker.disconnect(device)
            else:
                self.broker.remove(device)
                self.broker.disconnect(device)
        except (BrokerError, Problem) as error:
            with self.registry.write() as db:
                db.execute("UPDATE devices SET error = ? WHERE id = ?", (str(error), device))
            raise

        with self.registry.write() as db:
            if action == "delete":
                db.execute("DELETE FROM devices WHERE id = ?", (device,))
            else:
                result = "disabled" if action == "disable" else "enabled"
                db.execute("UPDATE devices SET state = ?, error = NULL WHERE id = ?", (result, device))
