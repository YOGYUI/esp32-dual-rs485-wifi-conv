#!/usr/bin/env python3
"""보드 없이 설정 페이지를 열어 보는 서버.

main/web/index.html을 가짜 컨버터와 함께 제공합니다. 요청할 때마다 파일을 새로 읽으므로
페이지를 고치고 브라우저를 새로고침하면 됩니다. 설정은 이 스크립트를 끝낼 때까지만 유지됩니다.

    python scripts/web_preview.py                   # http://localhost:8000, admin / admin
    python scripts/web_preview.py --softap          # 공유기에 연결되지 않은 상태
    python scripts/web_preview.py --host 0.0.0.0    # 같은 네트워크의 휴대폰에서도 접속

파이썬 표준 라이브러리만 사용합니다. 입력 규칙은 main/src/network/web_server.cpp,
settings_json.cpp와 같아야 하므로 함께 고쳐야 합니다.
"""

import argparse
import copy
import ipaddress
import json
import random
import re
import secrets
import time
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PAGE = Path(__file__).resolve().parent.parent / "main/web/index.html"

# 숫자 항목의 허용 범위. config.h, settings_json.cpp와 같아야 함
NUMBERS = {
    "baudrate": (300, 5000000), "data_bits": (7, 8), "stop_bits": (1, 2),
    "buffer_size": (16, 2048), "gap_time": (0, 1000), "tcp_port": (1, 65535),
    "max_clients": (1, 8), "keep_alive": (0, 7200), "tcp_timeout": (0, 36000),
}
# 이름으로 된 항목의 허용 값. settings_json.cpp와 같아야 함
NAMES = {
    "parity": ("none", "even", "odd"), "flow_control": ("none", "half", "full"), "protocol": ("none", "modbus"),
    "when_full": ("reject", "replace"),
}
# 가짜 Wi-Fi 검색 결과. 한글, 태그, 가장 긴 이름이 제대로 표시되는지 확인하기 위한 값
NETWORKS = [
    {"ssid": "HomeRouter_5G", "rssi": -48, "secure": True},
    {"ssid": "사무실 와이파이", "rssi": -63, "secure": True},
    {"ssid": "<b>Guest</b>", "rssi": -71, "secure": False},
    {"ssid": "A_very_long_network_name_32bytes", "rssi": -84, "secure": True},
]


PROJECT = b"esp32-dual-rs485-conv"
# JSON 본문과 펌웨어의 최대 크기 (바이트)
MAX_BODY = 4096
MAX_FIRMWARE = 0x300000


class Error(Exception):
    """API 오류. 응답은 {"error": code}와 HTTP 상태 status가 됨"""
    def __init__(self, code, status=400):
        self.code, self.status = code, status


class Converter:
    """가짜 컨버터. 설정과 로그인 상태를 메모리에 보관하고 펌웨어와 같은 규칙으로 처리"""
    def __init__(self, softap, restart_time):
        """softap: 공유기가 설정되지 않은 상태로 시작할지
        restart_time: 다시 시작할 때 응답하지 않는 시간 (초)
        """
        self.restart_time = restart_time
        self.defaults()
        if not softap:
            self.wifi = {"ssid": "HomeRouter_5G", "password": "password"}
        self.sessions = set()
        self.failures = 0
        self.locked_until = self.scan_end = self.offline_until = 0
        self.started = time.time()
        self.version = "0.2.0"
        self.clear_log()
        now = int(time.time())
        phone, server = 0xC0A8000B, 0xC0A8000A
        for ago, *entry in ((90000, "boot", 0, 1, 0xA1B2C3D4), (89990, "ap_started"), (89000, "settings_saved"), (88999, "restart", 0, 0),
                            (88990, "boot", 0, 3, 0xA1B2C3D4), (88985, "wifi_connected", 0, 52, 0xC0A80032),
                            (80000, "client_connected", 1, 51234, server), (70000, "client_closed", 1, 51234, server),
                            (60000, "client_blocked", 2, 0, phone), (60000, "client_blocked", 2, 0, phone),
                            (5000, "wifi_disconnected", 0, 200), (4990, "wifi_disconnected", 0, 201), (4980, "wifi_disconnected", 0, 201),
                            (4000, "wifi_connected", 0, 55, 0xC0A80032), (3000, "login_failed", 0, 0, phone),
                            (2000, "firmware_rolled_back", 0, 0, 0xDEADBEEF), (1000, "boot", 0, 4, 0xA1B2C3D4)):
            self.log(*entry, at=now - ago)
        self.log("client_connected", 1, 40022, server, at=12)  # 시각을 모를 때의 표시

    def defaults(self):
        """모든 설정과 계정을 기본값으로 되돌림. config.cpp의 defaults()와 같은 값"""
        self.wifi = {"ssid": "", "password": ""}
        self.ap_password, self.ap_always = "yogyui1234", False
        self.channels = [
            {"baudrate": 9600, "data_bits": 8, "parity": "none", "stop_bits": 1, "buffer_size": 512, "gap_time": 0,
             "flow_control": "half", "protocol": "none", "tcp_port": port, "max_clients": 3, "when_full": "reject",
             "keep_alive": 30, "tcp_timeout": 0} for port in (8081, 8082)
        ]
        self.time = {"ntp_server": "pool.ntp.org", "utc_offset": 540}
        self.host_name = ""
        self.access = {"enabled": False, "allowed": []}
        self.user, self.password = "admin", "admin"

    def clear_log(self):
        """시스템 로그를 지우고 새 묶음 번호를 붙임"""
        self.log_id, self.log_seq, self.entries = random.randrange(1, 2**32), 0, []

    def log(self, name, channel=0, value=0, data=0, at=None):
        """시스템 로그에 기록을 추가. 바로 앞과 같으면 횟수만 늘림

        보드와 달리 한 묶음으로 보관함. 형식은 web_server.cpp의 get_log()와 같음
        """
        self.log_seq += 1
        entry = [self.log_seq, int(time.time()) if at is None else at, name, channel, value, data, 1]
        if self.entries and self.entries[-1][2:6] == entry[2:6]:
            entry[6] = self.entries.pop()[6] + 1
        self.entries = self.entries[-511:] + [entry]

    def restart(self):
        """다시 시작을 흉내 냄. 1초 뒤부터 restart_time초 동안 응답하지 않고 작동 시간이 0부터 다시 시작함"""
        self.offline_until = time.time() + 1 + self.restart_time
        self.started = self.offline_until - 2
        self.log("restart", 0, 1)
        self.log("boot", 0, 3, 0)
        return {"ok": True, "restart": True}

    def config(self):
        """GET /api/config의 응답"""
        return {
            "device": {"host_name": self.host_name},
            "ap": {"always": self.ap_always},
            "time": self.time,
            "access": self.access,
            "wifi": {"ssid": self.wifi["ssid"], "has_password": bool(self.wifi["password"])},
            "channels": self.channels,
            "account": {"user": self.user, "is_default": (self.user, self.password) == ("admin", "admin")},
        }

    def export(self, body):
        """POST /api/export의 응답. 비밀번호를 포함함"""
        self.check_password(self.user, body.get("current_password", ""))
        config = self.config()
        config["wifi"]["password"] = self.wifi["password"]
        config["ap"]["password"] = self.ap_password
        return config

    def status(self):
        """GET /api/status의 응답. CH1은 통신 중, CH2는 통신이 없는 것처럼 만듦"""
        uptime = time.time() - self.started
        connected = bool(self.wifi["ssid"])

        def traffic(received, sent, failed=0):
            return {"received_bytes": received * 21, "received_frames": received, "sent_bytes": sent * 8, "sent_frames": sent,
                    "failed_bytes": failed * 3, "failed_frames": failed}

        def tcp(received, sent, *clients):
            return traffic(received, sent) | {
                "accepted": len(clients), "refused": 0, "blocked": 0, "replaced": 0,
                "clients": [{"ip": ip, "port": port, "seconds": int(uptime)} for ip, port in clients]}

        frames = int(uptime * 4)
        status = {
            "name": "YOG-RS485-123456", "host": self.host_name or "YOG-RS485-123456", "version": self.version, "built": "preview", "build_id": "00000000",
            "sdk": "v5.5.7", "mac": "00:00:00:12:34:56", "uptime": int(uptime),
            "time": int(time.time()) if connected and self.time["ntp_server"] else 0,
            "time_age": int(uptime) if connected and self.time["ntp_server"] else -1,
            "heap_free": 146000 + random.randrange(500), "heap_min": 120320, "heap_total": 320000,
            "ap_active": not connected or self.ap_always, "connected": connected,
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
        """펌웨어 파일의 종류를 확인하고, 파일에 적힌 버전으로 바뀐 것처럼 다시 시작

        실제 보드와 달리 이미지의 해시는 확인하지 않음
        """
        # 이미지 헤더 24바이트, 세그먼트 헤더 8바이트, 그 뒤가 esp_app_desc_t (버전은 16, 프로젝트 이름은 48번째 바이트)
        app = image[32:288]
        if not 4096 <= len(image) <= MAX_FIRMWARE or image[0] != 0xE9 or app[:4] != bytes.fromhex("3254cdab") \
                or app[48:80].rstrip(b"\0") != PROJECT:
            raise Error("firmware_type")
        self.version = app[16:48].rstrip(b"\0").decode()
        return self.restart()

    def check_password(self, user, password):
        """계정을 확인. 5번 틀리면 30초 동안 막음"""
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
        """계정을 변경하고 모든 세션을 끝냄"""
        self.check_password(self.user, body.get("current_password", ""))
        user, password = body.get("user", ""), body.get("new_password", "")
        if not 1 <= len(user.encode()) <= 32:
            raise Error("user")
        if not 4 <= len(password.encode()) <= 64:
            raise Error("new_password")
        self.user, self.password = user, password
        self.sessions.clear()

    def set_config(self, body):
        """받은 설정을 확인하고 적용. settings_json.cpp의 from_json()과 web_server.cpp의 apply_config()에 해당

        모든 항목을 확인한 뒤에 한꺼번에 바꾸므로, 오류가 있으면 아무것도 바뀌지 않음
        """
        if not isinstance(body, dict) or not {"wifi", "ap", "device", "time", "access", "channels"} & set(body):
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
        ap_password, ap_always = self.ap_password, self.ap_always
        if "ap" in body:
            if not isinstance(body["ap"], dict) or not isinstance(body["ap"].get("always", False), bool):
                raise Error("ap")
            ap_always = body["ap"].get("always", ap_always)
            ap_password = body["ap"].get("password", ap_password)
            if not isinstance(ap_password, str) or not 8 <= len(ap_password.encode()) <= 63:
                raise Error("ap_password")
        host_name = self.host_name
        if "device" in body:
            host_name = body["device"].get("host_name") if isinstance(body["device"], dict) else None
            if not isinstance(host_name, str) or len(host_name) > 32 \
                    or not re.fullmatch(r"([A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?)?", host_name):
                raise Error("host_name")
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
        access = self.get_access(body["access"]) if "access" in body else self.access
        if "channels" in body:
            if not isinstance(body["channels"], list) or len(body["channels"]) != 2:
                raise Error("channels")
            for channel, new in zip(channels, body["channels"]):
                self.set_channel(channel, new)
        if channels[0]["tcp_port"] == channels[1]["tcp_port"]:
            raise Error("same_port")
        restart = (wifi, ap_password, host_name) != (self.wifi, self.ap_password, self.host_name)
        self.ap_always = ap_always
        self.wifi, self.channels, self.ap_password, self.time = wifi, channels, ap_password, clock
        self.access, self.host_name = access, host_name
        return self.restart() if restart else {"ok": True, "restart": False}

    def get_access(self, new):
        """허용 IP 설정을 확인하고 새 값을 돌려줌. settings_json.cpp의 access_from_json()에 해당"""
        if not isinstance(new, dict) or not isinstance(new.get("enabled", False), bool):
            raise Error("access")
        access = self.access | {name: new[name] for name in ("enabled", "allowed") if name in new}
        if not isinstance(access["allowed"], list) or len(access["allowed"]) > 16:
            raise Error("allowed_ips")
        try:
            for text in access["allowed"]:
                address, _, prefix = text.partition("/")
                ipaddress.IPv4Address(address)
                if "/" in text and (not prefix.isdigit() or prefix != str(int(prefix)) or not 1 <= int(prefix) <= 32):
                    raise ValueError
        except (ValueError, AttributeError):
            raise Error("allowed_ips") from None
        access["allowed"] = [text.removesuffix("/32") for text in access["allowed"]]
        if access["enabled"] and not access["allowed"]:
            raise Error("allowed_empty")
        return access

    @staticmethod
    def set_channel(channel, new):
        """채널 설정을 확인하고 channel에 반영. settings_json.cpp의 channel_from_json()에 해당"""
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
    """HTTP 요청 처리. 접속마다 새로 만들어지므로 상태는 모두 converter에 둠"""
    protocol_version = "HTTP/1.1"
    converter = None

    def reply(self, body, status=200, content_type="application/json", cookie=None):
        """응답을 보냄

        body: bytes이면 그대로, 아니면 JSON으로 보냄
        cookie: 있으면 세션 토큰으로 저장하게 함
        """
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
        """쿠키의 세션 토큰. 없으면 None"""
        cookie = SimpleCookie(self.headers.get("Cookie", "")).get("preview_session")
        return cookie.value if cookie else None

    def login(self):
        """새 세션을 만들고 쿠키를 보냄"""
        token = secrets.token_hex(16)
        self.converter.sessions.add(token)
        self.reply({"ok": True}, cookie=token)

    def handle_request(self, method):
        """모든 요청의 공통 처리: 다시 시작 중인지, 경로, 로그인, 본문의 형식을 확인한 뒤 ROUTES의 함수를 호출"""
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        converter = self.converter
        if time.time() < converter.offline_until and time.time() > converter.offline_until - converter.restart_time:
            self.close_connection = True  # 다시 시작하는 중: 응답하지 않음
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
        address = int(ipaddress.IPv4Address(self.client_address[0]))
        try:
            self.converter.check_password(body.get("user", ""), body.get("password", ""))
        except Error:
            self.converter.log("login_failed", data=address)
            raise
        self.converter.log("login", data=address)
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

    def get_log(self, _):
        since = re.search(r"[?&]since=(\d+)", self.path)
        since = int(since[1]) if since else 0
        self.reply({"id": self.converter.log_id, "entries": [entry for entry in self.converter.entries if entry[0] > since]})

    def post_log_clear(self, _):
        self.converter.clear_log()
        self.reply({"ok": True})

    def post_reset(self, _):
        self.converter.defaults()
        self.converter.sessions.clear()
        self.reply(self.converter.restart())


# API 경로와 처리 함수. 새 API를 추가하면 web_server.cpp의 handlers와 함께 고침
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
    ("GET", "/api/log"): Handler.get_log,
    ("POST", "/api/log/clear"): Handler.post_log_clear,
}


def main():
    """명령줄 인자를 읽고 서버를 실행. Ctrl+C로 끝냄"""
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
