"""Regression coverage for device lifecycle and local admin access."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stderr, redirect_stdout
from http.client import HTTPResponse
from http.server import BaseHTTPRequestHandler
from io import BytesIO, StringIO
import json
from pathlib import Path
import sqlite3
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.parse import unquote, urlsplit

from admin import AdminServer, Auth, Handler, hash_password, main
from management import BrokerError, Emqx, Management, Problem
from registry import Registry


class MemorySocket:
    def __init__(self, data):
        self.input = BytesIO(data)
        self.output = BytesIO()

    def makefile(self, *args):
        return self.input

    def sendall(self, data):
        self.output.write(data)

    def settimeout(self, timeout):
        pass


def request_in_process(handler, server, method, path, headers, body=b""):
    request = [f"{method} {path} HTTP/1.0", f"Content-Length: {len(body)}"]
    request.extend(f"{key}: {value}" for key, value in headers.items())
    socket = MemorySocket(("\r\n".join(request) + "\r\n\r\n").encode() + body)
    handler(socket, ("127.0.0.1", 0), server)
    response = HTTPResponse(MemorySocket(socket.output.getvalue()), method=method)
    response.begin()
    return response


class BrokerOpener:
    def __init__(self, broker):
        self.broker = broker

    def open(self, request, timeout):
        response = request_in_process(BrokerHandler, self.broker, request.get_method(),
                                      request.selector, request.headers, request.data or b"")
        if response.status >= 400:
            raise HTTPError(request.full_url, response.status, response.reason, response.headers, response)
        return response


class BrokerHandler(BaseHTTPRequestHandler):
    auth = "/api/v5/authentication/password_based:built_in_database"

    def log_message(self, *args):
        pass

    def answer(self, status, data=None):
        self.send_response(status)
        self.end_headers()
        if data is not None:
            self.wfile.write(json.dumps(data).encode())

    def dispatch(self):
        path = unquote(urlsplit(self.path).path)
        users = self.server.users
        if self.headers.get("Authorization") != "Basic a2V5OnNlY3JldA==":
            self.answer(401)
        elif path == "/api/v5/clients":
            data = [{"clientid": key, "username": key, "connected": connected}
                    for key, connected in self.server.clients.items()]
            self.answer(200, {"data": data, "meta": {"hasnext": False}})
        elif path.startswith("/api/v5/clients/"):
            device = path.rsplit("/", 1)[1]
            if self.server.fail_kick:
                self.answer(500)
            else:
                self.answer(204 if self.server.clients.pop(device, None) is not None else 404)
        elif path == self.auth:
            self.answer(200, {"backend": "built_in_database"})
        elif path == f"{self.auth}/users" and self.command == "POST":
            data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            device = data["user_id"]
            if device in users:
                self.answer(400)
            elif self.server.fail_create == "before":
                self.answer(504)
            else:
                users[device] = data["password"]
                self.answer(504 if self.server.fail_create == "after" else 201, {"user_id": device})
        elif path.startswith(f"{self.auth}/users/"):
            device = path.rsplit("/", 1)[1]
            if device not in users:
                self.answer(404)
            elif self.command == "DELETE":
                del users[device]
                self.answer(204)
            elif self.command == "PUT":
                data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                users[device] = data["password"]
                self.answer(200, {"user_id": device})
            else:
                self.answer(200, {"user_id": device})
        else:
            self.answer(404)

    do_GET = do_POST = do_PUT = do_DELETE = dispatch


class AdminTest(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(TemporaryDirectory()))
        self.source = root / "devices.json"
        self.source.write_text('{"passport01":"home","watcher01":"home"}', encoding="utf-8")
        self.registry = Registry(root / "devices.sqlite3")
        self.registry.initialize(self.source)
        self.broker = SimpleNamespace()
        self.broker.users = {"passport01": "original", "watcher01": "existing", "_relay": "relay"}
        self.broker.clients = {"passport01": True, "watcher01": False}
        self.broker.fail_create = None
        self.broker.fail_kick = False
        broker_api = Emqx("http://emqx:18083", "key", "secret")
        broker_api.opener = BrokerOpener(self.broker)
        self.management = Management(self.registry, broker_api)

    def action(self, action, device="spare01", **fields):
        self.management.perform("tester", "device", action, {"id": device, **fields})

    def device(self, device):
        return next(row for row in self.management.listing()["devices"] if row["id"] == device)

    def test_repeat_import_keeps_edits_and_deletions_and_invalid_data_is_atomic(self):
        self.management.perform("tester", "group", "create", {"id": "other", "name": "备用组"})
        self.action("edit", "passport01", name="Passport", group_id="other")
        self.action("delete", "watcher01", confirm="watcher01")
        self.registry.initialize(self.source)
        self.assertEqual(self.registry.enabled()["passport01"][0], "other")
        self.assertNotIn("watcher01", self.registry.enabled())
        self.assertEqual(self.broker.users["passport01"], "original")

        new = Registry(self.source.with_name("new.sqlite3"))
        new.initialize()
        self.source.write_text('{"valid":"home","valid":"other"}', encoding="utf-8")
        with self.assertRaises(ValueError):
            new.initialize(self.source)
        self.assertEqual(new.listing(), ([], []))

    def test_services_can_initialize_the_same_new_registry(self):
        new = Registry(self.source.with_name("new.sqlite3"))
        with ThreadPoolExecutor(2) as pool:
            for result in pool.map(new.initialize, (self.source, self.source)):
                self.assertIsNone(result)
        self.assertEqual(set(new.enabled()), {"passport01", "watcher01"})

    def test_create_preserves_existing_accounts_and_retries_uncertain_outcome_safely(self):
        data = {"password": "entry-password", "group_id": "home", "name": "备用对讲机"}
        self.broker.users["taken"] = "untouched"
        with self.assertRaises(Problem):
            self.action("create", "taken", **data)
        self.assertEqual(self.broker.users["taken"], "untouched")
        self.broker.fail_create = "before"
        with self.assertRaises(BrokerError):
            self.action("create", **data)
        self.assertEqual(self.device("spare01")["state"], "creating")
        self.assertNotIn("spare01", self.registry.enabled())
        self.broker.fail_create = "after"
        with self.assertRaises(BrokerError):
            self.action("create", password=data["password"])
        self.broker.fail_create = None
        with self.assertRaises(Problem):
            self.action("create", password="another-password")
        with self.assertRaises(Problem):
            self.action("cancel", confirm="spare01")
        self.assertEqual(self.broker.users["spare01"], data["password"])
        del self.broker.users["spare01"]  # Operator verified the outcome in EMQX.
        self.action("create", password=data["password"])
        self.assertEqual(self.device("spare01")["state"], "enabled")
        self.assertNotIn(data["password"], str(self.management.listing()))

    def test_disable_can_resume_after_broker_kick_failure(self):
        self.broker.fail_kick = True
        with self.assertRaises(BrokerError):
            self.action("disable", "passport01")
        device = self.device("passport01")
        self.assertEqual(device["state"], "disabling")
        self.assertTrue(device["mqtt_online"])
        self.assertFalse(device["voice_ready"])
        self.assertNotIn("passport01", self.broker.users)
        self.broker.fail_kick = False
        self.action("disable", "passport01")
        self.assertEqual(self.device("passport01")["state"], "disabled")
        self.action("enable", "passport01", password="re-enabled")
        self.action("reset", "passport01", password="reset-password")
        self.assertEqual(self.broker.users["passport01"], "reset-password")
        with self.assertRaises(Problem):
            self.action("delete", "passport01", confirm="wrong")
        self.action("delete", "passport01", confirm="passport01")
        self.assertNotIn("passport01", self.broker.users)

    def test_relay_readiness_is_independent_and_generation_scoped(self):
        self.assertTrue(self.device("passport01")["mqtt_online"])
        self.assertIsNone(self.device("passport01")["voice_ready"])
        self.registry.record_readiness({"passport01": self.registry.enabled()["passport01"][1]})
        self.management.perform("tester", "group", "create", {"id": "other", "name": "备用组"})
        self.action("edit", "passport01", name="Passport", group_id="home")
        self.assertTrue(self.device("passport01")["voice_ready"])
        self.action("edit", "passport01", name="Passport", group_id="other")
        self.assertFalse(self.device("passport01")["voice_ready"])
        self.assertTrue(self.device("passport01")["mqtt_online"])

    def start_admin(self, auth, **options):
        server = self.enterContext(AdminServer(("127.0.0.1", 0), auth, self.management, **options))
        address = f"127.0.0.1:{server.server_port}"

        def request(path, data=None, *, headers=None):
            method = "GET" if data is None else "POST"
            body = b"" if data is None else json.dumps(data).encode()
            request_headers = {"Host": address, "Content-Type": "application/json", **(headers or {})}
            with request_in_process(Handler, server, method, path, request_headers, body) as response:
                return response.status, response.headers, response.read()

        return request, {"Origin": f"http://{address}"}

    def test_public_https_origin_and_secure_session_cookie(self):
        for host, options in (
            ("admin.example.test:18084", {}),
            ("admin.example.test:18084", {"public_port": 18084}),
            ("admin.example.test", {"public_port": 443}),
        ):
            with self.subTest(host=host, options=options):
                self.assert_public_https_login(host, **options)

    def assert_public_https_login(self, host, **options):
        password = "test-admin-password"
        auth = Auth("tester", hash_password(password), self.registry)
        request, _ = self.start_admin(auth, public_host="admin.example.test", **options)
        login = {"user": "tester", "password": password}
        headers = {"Host": host, "X-Forwarded-Proto": "https", "Origin": f"https://{host}"}

        self.assertEqual(request("/", headers={"Host": host})[0], 403)
        self.assertEqual(request("/", headers={**headers, "Host": "unconfigured.example.test"})[0], 403)
        self.assertEqual(request("/")[0], 200)
        self.assertEqual(request("/", headers=headers)[0], 200)
        self.assertEqual(request("/api/overview", headers=headers)[0], 401)
        self.assertEqual(request("/api/login", login, headers={**headers, "Origin": f"http://{host}"})[0], 403)
        other_port_host = "admin.example.test" if ":" in host else "admin.example.test:18084"
        self.assertEqual(request("/", headers={**headers, "Host": other_port_host})[0], 403)
        self.assertEqual(request("/api/login", login, headers={**headers, "Origin": f"https://{other_port_host}"})[0], 403)
        code, response, body = request("/api/login", login, headers=headers)
        self.assertEqual(code, 200)
        self.assertIn("; Secure", response["Set-Cookie"])
        headers["Cookie"] = response["Set-Cookie"].split(";", 1)[0]
        self.assertEqual(request("/api/logout", {}, headers=headers)[0], 403)
        headers["X-CSRF-Token"] = json.loads(body)["csrf"]
        code, response, _ = request("/api/logout", {}, headers=headers)
        self.assertEqual(code, 200)
        self.assertIn("Max-Age=0; Secure", response["Set-Cookie"])

    def test_invalid_public_port_environment(self):
        for port in ("", "invalid", "0", "65536"):
            with self.subTest(port=port), patch.dict("os.environ", {"TALKER_ADMIN_PUBLIC_PORT": port}), \
                 patch("sys.argv", ["admin.py"]), redirect_stderr(StringIO()) as output:
                with self.assertRaises(SystemExit) as error:
                    main()
                self.assertEqual(error.exception.code, 2)
                self.assertIn("TALKER_ADMIN_PUBLIC_PORT", output.getvalue())

    def test_http_authentication_origin_and_csrf(self):
        password = "test-admin-password"
        request, headers = self.start_admin(Auth("tester", hash_password(password), self.registry))
        self.assertEqual(request("/")[0], 200)
        self.assertEqual(request("/app.js")[0], 200)
        self.assertEqual(request("/api/overview")[0], 401)
        self.assertEqual(request("/", headers={"Host": "external.test"})[0], 403)
        self.assertEqual(request("/api/login", {"user": "tester", "password": password})[0], 403)
        status, cookie, body = request("/api/login", {"user": "tester", "password": password}, headers=headers)
        self.assertEqual(status, 200)
        self.assertIn("HttpOnly; SameSite=Strict", cookie["Set-Cookie"])
        headers["Cookie"] = cookie["Set-Cookie"].split(";", 1)[0]
        self.assertEqual(request("/api/overview", headers=headers)[0], 200)
        self.assertEqual(request("/api/group/create", {"id": "x", "name": "X"}, headers=headers)[0], 403)
        headers["X-CSRF-Token"] = json.loads(body)["csrf"]
        self.assertEqual(request("/api/group/create", {"id": "x", "name": "X"}, headers=headers)[0], 200)
        self.assertEqual(request("/api/logout", {}, headers=headers)[0], 200)
        self.assertEqual(request("/api/overview", headers=headers)[0], 401)

    def test_password_change_requires_current_password_and_survives_restart(self):
        old, new = "test-admin-password", "246810"
        initial_hash = hash_password(old)
        request, origin = self.start_admin(Auth("tester", initial_hash, self.registry))
        data = {"current_password": old, "new_password": new, "confirm_password": new}
        self.assertEqual(request("/api/password", data, headers=origin)[0], 401)

        def sign_in():
            status, headers, body = request("/api/login", {"user": "tester", "password": old}, headers=origin)
            self.assertEqual(status, 200)
            return {**origin, "Cookie": headers["Set-Cookie"].split(";", 1)[0],
                    "X-CSRF-Token": json.loads(body)["csrf"]}

        first, second = sign_in(), sign_in()
        self.assertEqual(request("/api/password", data, headers={**first, "X-CSRF-Token": ""})[0], 403)
        for invalid in ({"current_password": "wrong"}, {"confirm_password": "mismatch"},
                        {"new_password": "12345", "confirm_password": "12345"},
                        {"new_password": "a" * 257, "confirm_password": "a" * 257}):
            self.assertEqual(request("/api/password", {**data, **invalid}, headers=first)[0], 400)
        with patch.object(self.registry, "set_admin_password_hash", side_effect=sqlite3.OperationalError):
            self.assertEqual(request("/api/password", data, headers=first)[0], 503)
        self.assertIsNone(self.registry.admin_password_hash("tester"))
        self.assertEqual(request("/api/session", headers=first)[0], 200)

        status, headers, _ = request("/api/password", data, headers=first)
        self.assertEqual(status, 200)
        self.assertIn("Max-Age=0", headers["Set-Cookie"])
        for session in (first, second):
            self.assertEqual(request("/api/session", headers=session)[0], 401)
        self.assertEqual(request("/api/login", {"user": "tester", "password": old}, headers=origin)[0], 401)
        self.assertEqual(request("/api/login", {"user": "tester", "password": new}, headers=origin)[0], 200)

        registry = Registry(self.registry.path)
        registry.initialize(self.source)
        restarted, origin = self.start_admin(Auth("tester", initial_hash, registry))
        self.assertEqual(restarted("/api/login", {"user": "tester", "password": old}, headers=origin)[0], 401)
        self.assertEqual(restarted("/api/login", {"user": "tester", "password": new}, headers=origin)[0], 200)

    def test_initial_password_command_accepts_six_characters(self):
        password = "135790"
        with patch("sys.argv", ["admin.py", "--hash-password"]), \
                patch("admin.getpass", side_effect=[password, password]), redirect_stdout(StringIO()) as output:
            main()
        key, value = output.getvalue().strip().split("=", 1)
        self.assertEqual(key, "TALKER_ADMIN_PASSWORD_HASH")
        Auth("admin", value.strip("'"), self.registry).login("admin", password)
        with patch("sys.argv", ["admin.py", "--hash-password"]), \
                patch("admin.getpass", return_value="12345"), redirect_stderr(StringIO()):
            with self.assertRaises(SystemExit):
                main()
