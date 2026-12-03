"""HTTP backend for the Talker administration console."""

import argparse
from collections import deque
from getpass import getpass
import hashlib
import hmac
from http import HTTPStatus
from http.cookies import SimpleCookie, CookieError
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import os
from pathlib import Path
import re
import secrets
import sqlite3
import threading
import time

from management import BrokerError, Emqx, Management, PENDING, Problem
from registry import Registry

log = logging.getLogger(__name__)
PBKDF2_ROUNDS = 600_000
PASSWORD_MIN = 6
PASSWORD_MAX = 256
SESSION_AGE = 8 * 60 * 60
COOKIE = "talker_admin"
EXPIRED_COOKIE = f"{COOKIE}=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0"
LOCAL_HOST = re.compile(r"(?:127\.0\.0\.1|localhost|\[::1\])(?::[0-9]{1,5})?")
DNS_HOST = re.compile(r"(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z](?:[a-z0-9-]{0,61}[a-z0-9])?")
DEFAULT_PUBLIC_PORT = 18084
ADMIN_USER = re.compile(r"[a-zA-Z0-9_.-]{1,32}")
STATIC = {"/": ("index.html", "text/html"), "/app.css": ("app.css", "text/css"),
          "/app.js": ("app.js", "text/javascript")}
GROUP_ACTIONS = {"create", "edit"}
DEVICE_ACTIONS = set(PENDING) | {"edit", "cancel"}


def derive(password, salt):
    return hashlib.pbkdf2_hmac("sha256", password.encode(), salt, PBKDF2_ROUNDS)


def valid_new_password(password):
    return (isinstance(password, str) and PASSWORD_MIN <= len(password) <= PASSWORD_MAX
            and "\r" not in password and "\n" not in password)


def hash_password(password):
    salt = secrets.token_bytes(16)
    return f"{salt.hex()}${derive(password, salt).hex()}"


class Auth:
    def __init__(self, user, password_hash, registry):
        if not ADMIN_USER.fullmatch(user):
            raise ValueError("Configure TALKER_ADMIN_USER first")
        self.user, self.registry = user, registry
        stored_hash = registry.admin_password_hash(user)
        self.password_hash = password_hash if stored_hash is None else stored_hash
        if not re.fullmatch(r"[0-9a-f]{32}\$[0-9a-f]{64}", self.password_hash):
            raise ValueError("Configure TALKER_ADMIN_USER and TALKER_ADMIN_PASSWORD_HASH first")
        self.lock = threading.Lock()
        self.failures = deque()
        self.sessions = {}

    def _check_attempt_limit(self, now):
        while self.failures and now - self.failures[0] >= 60:
            self.failures.popleft()
        if len(self.failures) >= 5:
            raise Problem("密码验证次数过多，请稍后再试。", 429)

    def _matches_password(self, password):
        if not isinstance(password, str) or not 1 <= len(password) <= PASSWORD_MAX:
            return False
        salt, digest = (bytes.fromhex(part) for part in self.password_hash.split("$"))
        return hmac.compare_digest(derive(password, salt), digest)

    def login(self, user, password):
        with self.lock:
            now = time.monotonic()
            self._check_attempt_limit(now)
            if not self._matches_password(password) or user != self.user:
                self.failures.append(now)
                log.info("admin login outcome=denied")
                raise Problem("管理员用户名或密码错误。", 401)
            self.failures.clear()
            self.sessions = {key: data for key, data in self.sessions.items() if data[0] > now}
            if len(self.sessions) >= 24:
                self.sessions.pop(next(iter(self.sessions)))
            token, csrf = secrets.token_urlsafe(32), secrets.token_urlsafe(32)
            self.sessions[token] = (now + SESSION_AGE, csrf)
            log.info("admin=%s login outcome=completed", self.user)
            return token, csrf

    def _active_session(self, token, now):
        value = self.sessions.get(token)
        return value[1] if value and value[0] > now else None

    def session(self, token):
        with self.lock:
            return self._active_session(token, time.monotonic())

    def change_password(self, token, current, password, confirmation):
        with self.lock:
            now = time.monotonic()
            if self._active_session(token, now) is None:
                raise Problem("请登录管理页面。", 401)
            if not valid_new_password(password):
                raise Problem(f"新密码须为 {PASSWORD_MIN} 至 {PASSWORD_MAX} 个字符，且不能包含换行。")
            if password != confirmation:
                raise Problem("两次输入的新密码不一致。")
            self._check_attempt_limit(now)
            if not self._matches_password(current):
                self.failures.append(now)
                log.info("admin=%s password_change outcome=denied", self.user)
                raise Problem("当前密码错误。")
            password_hash = hash_password(password)
            self.registry.set_admin_password_hash(self.user, password_hash)
            self.password_hash = password_hash
            self.failures.clear()
            self.sessions.clear()
        log.info("admin=%s password_change outcome=completed", self.user)

    def logout(self, token):
        with self.lock:
            self.sessions.pop(token, None)
        log.info("admin=%s logout outcome=completed", self.user)


class AdminServer(ThreadingHTTPServer):
    def __init__(self, address, auth, management, *, public_host="", public_port=DEFAULT_PUBLIC_PORT):
        if public_host and (len(public_host) > 253 or not DNS_HOST.fullmatch(public_host)):
            raise ValueError("TALKER_ADMIN_PUBLIC_HOST must be a lowercase DNS hostname without a port")
        if not isinstance(public_port, int) or not 1 <= public_port <= 65535:
            raise ValueError("TALKER_ADMIN_PUBLIC_PORT must be an integer from 1 to 65535")
        super().__init__(address, Handler)
        self.auth, self.management = auth, management
        self.public_authority = None
        if public_host:
            self.public_authority = public_host if public_port == 443 else f"{public_host}:{public_port}"
        root = Path(__file__).with_name("web")
        self.assets = {url: ((root / name).read_bytes(), kind) for url, (name, kind) in STATIC.items()}


class Handler(BaseHTTPRequestHandler):
    timeout = 20
    server_version = "Talker"

    def log_message(self, *args):
        pass

    def respond(self, status, body, kind, cookie=None):
        self.send_response(status)
        self.send_header("Content-Type", f"{kind}; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy", "default-src 'none'; script-src 'self'; style-src 'self'; "
                         "connect-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'")
        if cookie is not None:
            self.send_header("Set-Cookie", cookie)
        self.end_headers()
        self.wfile.write(body)

    def reply(self, status, value, cookie=None):
        self.respond(status, json.dumps(value, ensure_ascii=False).encode(), "application/json", cookie)

    def token(self):
        try:
            cookie = SimpleCookie(self.headers.get("Cookie", ""))
        except CookieError:
            return ""
        value = cookie.get(COOKIE)
        return value.value if value else ""

    def read_json(self):
        if self.headers.get_content_type() != "application/json":
            raise Problem("请求必须使用 JSON。", 415)
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 8192 or self.headers.get("Transfer-Encoding"):
                raise ValueError
            data = json.loads(self.rfile.read(length).decode("utf-8"))
            if not isinstance(data, dict):
                raise ValueError
            # Reject ill-formed Unicode before it reaches SQLite or a response.
            json.dumps(data, ensure_ascii=False).encode()
            return data
        except (ValueError, RecursionError) as error:
            raise Problem("请求数据无效。") from error

    def do_GET(self):
        self.dispatch(False)

    def do_POST(self):
        self.dispatch(True)

    def dispatch(self, post):
        try:
            self.route(post)
        except Problem as error:
            self.reply(error.status, {"error": str(error)})
        except BrokerError as error:
            self.reply(502, {"error": str(error)})
        except sqlite3.Error:
            log.error("Admin device registry request failed")
            self.reply(503, {"error": "设备数据库暂不可用，请刷新后查看操作状态。"})
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            pass

    def route(self, post):
        host = self.headers.get("Host", "")
        proxied = self.headers.get("X-Forwarded-Proto") == "https"
        secure = proxied and host == self.server.public_authority
        if not secure and (proxied or not LOCAL_HOST.fullmatch(host)):
            raise Problem("请使用配置的管理台地址访问。", 403)
        scheme = "https" if secure else "http"
        if post and self.headers.get("Origin") != f"{scheme}://{host}":
            raise Problem("请求来源无效。", 403)
        if not post and self.path in self.server.assets:
            body, kind = self.server.assets[self.path]
            self.respond(HTTPStatus.OK, body, kind)
            return
        auth = self.server.auth
        secure_attr = "; Secure" if secure else ""
        cookie_attrs = f"Path=/; HttpOnly; SameSite=Strict; Max-Age={SESSION_AGE}{secure_attr}"
        if post and self.path == "/api/login":
            data = self.read_json()
            token, csrf = auth.login(data.get("user"), data.get("password"))
            old = self.token()
            if old and auth.session(old):
                auth.logout(old)
            self.reply(200, {"user": auth.user, "csrf": csrf}, f"{COOKIE}={token}; {cookie_attrs}")
            return
        token = self.token()
        csrf = auth.session(token)
        if csrf is None:
            raise Problem("请登录管理页面。", 401)
        if post:
            nonce = self.headers.get("X-CSRF-Token", "")
            if not nonce.isascii() or not hmac.compare_digest(nonce, csrf):
                raise Problem("会话校验失败，请刷新后重试。", 403)
            if self.path == "/api/logout":
                auth.logout(token)
                self.reply(200, {}, EXPIRED_COOKIE + secure_attr)
                return
            if self.path == "/api/password":
                data = self.read_json()
                auth.change_password(token, data.get("current_password"), data.get("new_password"),
                                     data.get("confirm_password"))
                self.reply(200, {}, EXPIRED_COOKIE + secure_attr)
                return
            match = re.fullmatch(r"/api/(group|device)/([a-z]+)", self.path)
            if match:
                entity, action = match.groups()
                if action in (GROUP_ACTIONS if entity == "group" else DEVICE_ACTIONS):
                    self.server.management.perform(auth.user, entity, action, self.read_json())
                    self.reply(200, {})
                    return
        elif self.path == "/api/session":
            self.reply(200, {"user": auth.user, "csrf": csrf})
            return
        elif self.path == "/api/overview":
            self.reply(200, self.server.management.listing())
            return
        raise Problem("请求的页面或操作不存在。", 404)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hash-password", action="store_true")
    args = parser.parse_args()
    if args.hash_password:
        password = getpass("Admin password: ")
        if not valid_new_password(password) or password != getpass("Confirm password: "):
            parser.error(f"Passwords must match and contain {PASSWORD_MIN} to {PASSWORD_MAX} characters without line breaks")
        print(f"TALKER_ADMIN_PASSWORD_HASH='{hash_password(password)}'")
        return
    try:
        public_port = int(os.environ.get("TALKER_ADMIN_PUBLIC_PORT", str(DEFAULT_PUBLIC_PORT)))
    except ValueError:
        parser.error("TALKER_ADMIN_PUBLIC_PORT must be an integer from 1 to 65535")
    if not 1 <= public_port <= 65535:
        parser.error("TALKER_ADMIN_PUBLIC_PORT must be an integer from 1 to 65535")
    registry = Registry(Path(os.environ.get("TALKER_DB", "runtime/state/devices.sqlite3")))
    registry.initialize(Path(os.environ.get("TALKER_DEVICES", "runtime/devices.json")))
    auth = Auth(os.environ.get("TALKER_ADMIN_USER", "admin"), os.environ.get("TALKER_ADMIN_PASSWORD_HASH", ""), registry)
    broker = Emqx(os.environ.get("TALKER_EMQX_API", "http://127.0.0.1:18083"),
                  os.environ.get("TALKER_EMQX_KEY", ""), os.environ.get("TALKER_EMQX_SECRET", ""))
    address = (os.environ.get("TALKER_ADMIN_BIND", "127.0.0.1"), int(os.environ.get("TALKER_ADMIN_PORT", "18084")))
    with AdminServer(address, auth, Management(registry, broker),
                     public_host=os.environ.get("TALKER_ADMIN_PUBLIC_HOST", ""),
                     public_port=public_port) as server:
        log.info("Talker admin listening on port %d", server.server_port)
        server.serve_forever()


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    try:
        main()
    except KeyboardInterrupt:
        pass
