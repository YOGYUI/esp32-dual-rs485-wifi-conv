#!/usr/bin/env python3
"""Settings page without a board.

Serves main/web/index.html with a simulated converter. The page is read from the file
for every request: edit it and reload the browser. Settings are kept until this script ends.

    python scripts/web_preview.py                   # http://localhost:8000, admin / admin
    python scripts/web_preview.py --softap          # not connected to a router
    python scripts/web_preview.py --host 0.0.0.0    # also from a phone in the same network

Only the Python standard library is needed. The rules here follow
main/src/network/web_server.cpp and settings_json.cpp, change them together.
"""

import argparse
import copy
import json
import random
import secrets
import time
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PAGE = Path(__file__).resolve().parent.parent / "main/web/index.html"

NUMBERS = {
    "baudrate": (300, 5000000), "data_bits": (7, 8), "stop_bits": (1, 2),
    "buffer_size": (16, 2048), "gap_time": (0, 1000), "tcp_port": (1, 65535),
    "max_clients": (1, 8),
}
NAMES = {
    "parity": ("none", "even", "odd"), "flow_control": ("none", "half", "full"), "protocol": ("none", "modbus"),
    "when_full": ("reject", "replace"),
}
NETWORKS = [
    {"ssid": "HomeRouter_5G", "rssi": -48, "secure": True},
    {"ssid": "사무실 와이파이", "rssi": -63, "secure": True},
    {"ssid": "<b>Guest</b>", "rssi": -71, "secure": False},
    {"ssid": "A_very_long_network_name_32bytes", "rssi": -84, "secure": True},
]


PROJECT = b"esp32-dual-rs485-conv"
MAX_BODY = 4096
MAX_FIRMWARE = 0x300000


class Error(Exception):
    def __init__(self, code, status=400):
        self.code, self.status = code, status


class Converter:
    def __init__(self, softap, restart_time):
        self.restart_time = restart_time
        self.defaults()
        if not softap:
            self.wifi = {"ssid": "HomeRouter_5G", "password": "password"}
        self.sessions = set()
        self.failures = 0
        self.locked_until = self.scan_end = self.offline_until = 0
        self.started = time.time()
        self.version = "0.2.0"

    def defaults(self):
        self.wifi = {"ssid": "", "password": ""}
        self.ap_password = "yogyui1234"
        self.channels = [
            {"baudrate": 9600, "data_bits": 8, "parity": "none", "stop_bits": 1, "buffer_size": 512, "gap_time": 0,
             "flow_control": "half", "protocol": "none", "tcp_port": port, "max_clients": 3, "when_full": "reject"} for port in (8081, 8082)
        ]
        self.time = {"ntp_server": "pool.ntp.org", "utc_offset": 540}
        self.user, self.password = "admin", "admin"

    def restart(self):
        self.offline_until = time.time() + 1 + self.restart_time
        self.started = self.offline_until - 2
        return {"ok": True, "restart": True}

    def config(self):
        return {
            "time": self.time,
            "wifi": {"ssid": self.wifi["ssid"], "has_password": bool(self.wifi["password"])},
            "channels": self.channels,
            "account": {"user": self.user, "is_default": (self.user, self.password) == ("admin", "admin")},
        }

    def export(self, body):
        self.check_password(self.user, body.get("current_password", ""))
        config = self.config()
        config["wifi"]["password"] = self.wifi["password"]
        return config | {"ap": {"password": self.ap_password}}

    def status(self):
        uptime = time.time() - self.started
        connected = bool(self.wifi["ssid"])

        def traffic(received, sent, failed=0):
            return {"received_bytes": received * 21, "received_frames": received, "sent_bytes": sent * 8, "sent_frames": sent,
                    "failed_bytes": failed * 3, "failed_frames": failed}

        def tcp(received, sent, *clients):
            return traffic(received, sent) | {
                "accepted": len(clients), "refused": 0, "replaced": 0,
                "clients": [{"ip": ip, "port": port, "seconds": int(uptime)} for ip, port in clients]}

        frames = int(uptime * 4)
        status = {
            "name": "YOG-RS485-123456", "host": "yog-rs485-123456", "version": self.version, "built": "preview", "build_id": "00000000",
            "sdk": "v5.5.7", "mac": "00:00:00:12:34:56", "uptime": int(uptime),
            "time": int(time.time()) if connected and self.time["ntp_server"] else 0,
            "time_age": int(uptime) if connected and self.time["ntp_server"] else -1,
            "heap_free": 146000 + random.randrange(500), "heap_min": 120320, "heap_total": 320000,
            "ap_active": not connected, "connected": connected,
            "ip": "192.168.0.50" if connected else "192.168.4.1", "netmask": "255.255.255.0",
            "gateway": "192.168.0.1" if connected else "", "dns": "192.168.0.1" if connected else "",
            "channels": [
                {"serial": traffic(frames, frames // 3, 2),
                 "tcp": tcp(frames // 3, frames * 2, ("192.168.0.10", 51234), ("192.168.0.11", 40022))},
                {"serial": traffic(0, 0), "tcp": tcp(0, 0)}],
        }
        if connected:
            status |= {"ssid": self.wifi["ssid"], "rssi": random.randrange(-60, -50), "wifi_channel": 36}
        return status

    def install(self, image):
        # esp_image_header_t (24 bytes), segment header (8), esp_app_desc_t: magic, version at 16, name at 48
        app = image[32:288]
        if not 4096 <= len(image) <= MAX_FIRMWARE or image[0] != 0xE9 or app[:4] != bytes.fromhex("3254cdab") \
                or app[48:80].rstrip(b"\0") != PROJECT:
            raise Error("firmware_type")
        self.version = app[16:48].rstrip(b"\0").decode()
        return self.restart()

    def check_password(self, user, password):
        if time.time() < self.locked_until:
            raise Error("locked", 429)
        if (user, password) == (self.user, self.password):
            self.failures = 0
            return
        self.failures += 1
        if self.failures >= 5:
            self.failures, self.locked_until = 0, time.time() + 30
        raise Error("login", 403)

    def set_account(self, body):
        self.check_password(self.user, body.get("current_password", ""))
        user, password = body.get("user", ""), body.get("new_password", "")
        if not 1 <= len(user.encode()) <= 32:
            raise Error("user")
        if not 4 <= len(password.encode()) <= 64:
            raise Error("new_password")
        self.user, self.password = user, password
        self.sessions.clear()

    def set_config(self, body):
        if not isinstance(body, dict) or not {"wifi", "ap", "time", "channels"} & set(body):
            raise Error("json")
        wifi, channels = dict(self.wifi), copy.deepcopy(self.channels)
        if "wifi" in body:
            new = body["wifi"]
            if not isinstance(new, dict) or not isinstance(new.get("ssid"), str) or len(new["ssid"].encode()) > 32:
                raise Error("ssid")
            password = new.get("password", wifi["password"] if new["ssid"] == wifi["ssid"] else "")
            raw_key = isinstance(password, str) and len(password) == 64 and not set(password) - set("0123456789abcdefABCDEF")
            if not isinstance(password, str) or (password and not 8 <= len(password.encode()) <= 63 and not raw_key):
                raise Error("password")
            wifi = {"ssid": new["ssid"], "password": password}
        ap_password = self.ap_password
        if "ap" in body:
            ap_password = body["ap"].get("password") if isinstance(body["ap"], dict) else None
            if not isinstance(ap_password, str) or not 8 <= len(ap_password.encode()) <= 63:
                raise Error("ap_password")
        clock = dict(self.time)
        if "time" in body:
            if not isinstance(body["time"], dict):
                raise Error("time")
            clock |= {name: body["time"][name] for name in clock if name in body["time"]}
            server, offset = clock["ntp_server"], clock["utc_offset"]
            if not isinstance(server, str) or len(server.encode()) > 63 or set(server) & set(" /:"):
                raise Error("ntp_server")
            if isinstance(offset, bool) or not isinstance(offset, (int, float)) or not -720 <= offset <= 840 or offset != int(offset):
                raise Error("utc_offset")
        if "channels" in body:
            if not isinstance(body["channels"], list) or len(body["channels"]) != 2:
                raise Error("channels")
            for channel, new in zip(channels, body["channels"]):
                self.set_channel(channel, new)
        if channels[0]["tcp_port"] == channels[1]["tcp_port"]:
            raise Error("same_port")
        restart = (wifi, ap_password) != (self.wifi, self.ap_password)
        self.wifi, self.channels, self.ap_password, self.time = wifi, channels, ap_password, clock
        return self.restart() if restart else {"ok": True, "restart": False}

    @staticmethod
    def set_channel(channel, new):
        if not isinstance(new, dict):
            raise Error("channels")
        for name, (low, high) in NUMBERS.items():
            value = new.get(name, channel[name])
            if isinstance(value, bool) or not isinstance(value, (int, float)) or not low <= value <= high or value != int(value):
                raise Error(name)
            channel[name] = int(value)
        for name, names in NAMES.items():
            if new.get(name, channel[name]) not in names:
                raise Error(name)
            channel[name] = new.get(name, channel[name])
        if channel["tcp_port"] == 80:
            raise Error("tcp_port")
        if channel["protocol"] == "modbus" and channel["data_bits"] != 8:
            raise Error("modbus_data_bits")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    converter = None

    def reply(self, body, status=200, content_type="application/json", cookie=None):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        if cookie:
            self.send_header("Set-Cookie", f"preview_session={cookie}; Path=/; HttpOnly; SameSite=Strict")
        self.end_headers()
        self.wfile.write(data)

    def token(self):
        cookie = SimpleCookie(self.headers.get("Cookie", "")).get("preview_session")
        return cookie.value if cookie else None

    def login(self):
        token = secrets.token_hex(16)
        self.converter.sessions.add(token)
        self.reply({"ok": True}, cookie=token)

    def handle_request(self, method):
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        converter = self.converter
        if time.time() < converter.offline_until and time.time() > converter.offline_until - converter.restart_time:
            self.close_connection = True  # restarting: no answer
            return
        route = (method, self.path.split("?")[0])
        try:
            if route == ("GET", "/"):
                return self.reply(PAGE.read_bytes(), content_type="text/html; charset=utf-8")
            if route not in ROUTES:
                raise Error("not_found", 404)
            if route[1] not in ("/api/login", "/api/logout") and self.token() not in converter.sessions:
                raise Error("unauthorized", 401)
            if route[1] in ("/api/login", "/api/account", "/api/config", "/api/export", "/api/restart") and method == "POST":
                if not self.headers.get("Content-Type", "").startswith("application/json"):
                    raise Error("type", 415)
                if not 0 < len(body) <= MAX_BODY:
                    raise Error("size")
                try:
                    body = json.loads(body)
                except ValueError:
                    raise Error("json") from None
            ROUTES[route](self, body)
        except Error as error:
            self.reply({"error": error.code}, error.status)

    def do_GET(self):
        self.handle_request("GET")

    def do_POST(self):
        self.handle_request("POST")

    def post_login(self, body):
        self.converter.check_password(body.get("user", ""), body.get("password", ""))
        self.login()

    def post_logout(self, _):
        self.converter.sessions.discard(self.token())
        self.reply({"ok": True})

    def post_account(self, body):
        self.converter.set_account(body)
        self.login()

    def post_config(self, body):
        self.reply(self.converter.set_config(body))

    def post_restart(self, body):
        wanted = {name for name in ("system", "serial", "network") if body.get(name) is True}
        if not wanted:
            raise Error("restart")
        self.reply(self.converter.restart() if "system" in wanted else {"ok": True, "restart": False})

    def post_firmware(self, body):
        if self.headers.get("Content-Type") != "application/octet-stream":
            raise Error("type", 415)
        self.reply(self.converter.install(body))

    def post_scan(self, _):
        self.converter.scan_end = time.time() + 4
        self.reply({})

    def get_scan(self, _):
        running = time.time() < self.converter.scan_end
        self.reply({"running": running, "networks": NETWORKS if self.converter.scan_end and not running else []})

    def post_reset(self, _):
        self.converter.defaults()
        self.converter.sessions.clear()
        self.reply(self.converter.restart())


ROUTES = {
    ("POST", "/api/login"): Handler.post_login,
    ("POST", "/api/logout"): Handler.post_logout,
    ("POST", "/api/account"): Handler.post_account,
    ("GET", "/api/config"): lambda self, _: self.reply(self.converter.config()),
    ("POST", "/api/config"): Handler.post_config,
    ("GET", "/api/status"): lambda self, _: self.reply(self.converter.status()),
    ("GET", "/api/scan"): Handler.get_scan,
    ("POST", "/api/scan"): Handler.post_scan,
    ("POST", "/api/export"): lambda self, body: self.reply(self.converter.export(body)),
    ("POST", "/api/restart"): Handler.post_restart,
    ("POST", "/api/firmware"): Handler.post_firmware,
    ("POST", "/api/reset"): Handler.post_reset,
}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--softap", action="store_true", help="start without a configured router")
    parser.add_argument("--restart-time", type=float, default=5, metavar="SECONDS")
    args = parser.parse_args()

    Handler.converter = Converter(args.softap, args.restart_time)
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"http://localhost:{args.port}  (admin / admin)", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
