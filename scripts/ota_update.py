#!/usr/bin/env python3
"""USB 연결 없이 Wi-Fi로 펌웨어를 업데이트하는 스크립트.

    idf.py build
    python scripts/ota_update.py --host 192.168.0.50

관리자 비밀번호를 물어봅니다. 환경 변수 CONVERTER_PASSWORD에 넣어 두면 묻지 않습니다.
파이썬 표준 라이브러리만 사용합니다.
"""

import argparse
import getpass
import json
import os
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

# 기본 펌웨어 파일: idf.py build의 결과
IMAGE = Path(__file__).resolve().parent.parent / "build/esp32-dual-rs485-conv.bin"
# 결과를 기다리는 시간 (초). 연결하지 못한 새 펌웨어는 3분 뒤 이전 펌웨어로 돌아가므로 그보다 길어야 함
WAIT_TIME = 240


class Converter:
    """컨버터의 웹 API에 접속하는 클라이언트. 로그인 쿠키를 기억함"""
    def __init__(self, host):
        """host: IP 주소 또는 <Host Name>.local"""
        self.url, self.cookie = f"http://{host}", None

    def request(self, path, body=None, content_type="application/json", timeout=5):
        """API를 호출하고 응답 JSON을 돌려줌

        path: API 경로
        body: 보낼 값. 있으면 POST, 없으면 GET. bytes이면 그대로, 아니면 JSON으로 보냄
        content_type: 본문의 형식
        timeout: 응답을 기다리는 시간 (초)
        실패하면 urllib.error.HTTPError(컨버터가 거부) 또는 OSError(연결 실패)가 발생함
        """
        headers = {"Cookie": self.cookie} if self.cookie else {}
        if body is not None:
            headers["Content-Type"] = content_type
            body = body if isinstance(body, bytes) else json.dumps(body).encode()
        with urllib.request.urlopen(urllib.request.Request(self.url + path, body, headers), timeout=timeout) as response:
            if response.headers.get("Set-Cookie"):
                self.cookie = response.headers["Set-Cookie"].split(";")[0]
            return json.load(response)

    def login(self, user, password):
        """로그인. 이후의 request()는 이 세션을 사용함"""
        self.request("/api/login", {"user": user, "password": password})


def build_id(image):
    """펌웨어 파일의 빌드 번호를 읽음. 컨버터의 /api/status가 알려 주는 build_id와 같은 값

    이미지 헤더(24바이트)와 세그먼트 헤더(8바이트) 뒤에 있는 esp_app_desc_t에서 ELF 해시의 앞 4바이트를 읽음
    """
    if image[32:36] != bytes.fromhex("3254cdab"):
        sys.exit("This is not an ESP-IDF firmware file.")
    return image[32 + 144:32 + 148].hex()


def main():
    """펌웨어를 보내고, 다시 시작한 뒤 새 펌웨어가 실행되는지 확인

    빌드 번호를 비교해 이미 같은 펌웨어이면 보내지 않고, 이전 펌웨어로 돌아갔으면 실패로 알림.
    실패하면 종료 코드가 1이므로 다른 스크립트에서도 사용할 수 있음
    """
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", required=True, help="IP address or <host name>.local")
    parser.add_argument("--user", default="admin")
    parser.add_argument("image", nargs="?", type=Path, default=IMAGE, help="default: %(default)s")
    args = parser.parse_args()

    image = args.image.read_bytes()
    wanted = build_id(image)
    password = os.environ.get("CONVERTER_PASSWORD") or getpass.getpass(f"Password of {args.user}: ")
    converter = Converter(args.host)
    try:
        converter.login(args.user, password)
        running = converter.request("/api/status")
        print(f"{running['name']}: {running['version']} ({running['build_id']}) -> {wanted}, {len(image) // 1024} KB", flush=True)
        if running["build_id"] == wanted:
            print("This firmware is already running.")
            return
        converter.request("/api/firmware", image, "application/octet-stream", timeout=90)
    except urllib.error.HTTPError as error:
        sys.exit(f"Refused: {json.loads(error.read() or b'{}').get('error', error.code)}")
    except OSError as error:
        sys.exit(f"No connection: {error}")

    print("Transferred, waiting for the restart", flush=True)
    end = time.time() + WAIT_TIME
    time.sleep(4)
    while time.time() < end:
        try:
            converter.login(args.user, password)  # 오류로 다시 시작하면 세션이 모두 지워지므로 매번 로그인
            running = converter.request("/api/status")
        except OSError:
            time.sleep(1)
            continue
        if running["build_id"] != wanted:
            sys.exit(f"The new firmware did not work, {running['build_id']} is running again.")
        print(f"Updated: {running['version']} ({running['build_id']}) at http://{running['ip']}")
        return
    sys.exit("The converter does not answer. Its IP address may have changed: look it up in the router.")


if __name__ == "__main__":
    main()
