#!/usr/bin/env python3
"""RS485 <-> TCP 브리지를 실제 보드로 시험하는 스크립트.

두 TCP 포트에 클라이언트로 접속하고, 두 RS485 버스에는 USB-RS485 변환기로 접속합니다.
통신 설정과 TCP 포트는 보드에서 읽습니다.

주의: 임의의 데이터를 버스로 보냅니다. 월패드 같은 실제 기기가 연결된 버스에서는 실행하지 마세요.

    python tests/rs485_tcp_test.py --host 192.168.4.1 --ch1 /dev/ttyUSB0 --ch2 /dev/ttyUSB1

pyserial이 필요합니다 (ESP-IDF의 파이썬 환경에 들어 있음).
"""

import argparse
import json
import random
import socket
import statistics
import sys
import threading
import time
import urllib.request

import serial

PARITY = {"none": serial.PARITY_NONE, "even": serial.PARITY_EVEN, "odd": serial.PARITY_ODD}


class Channel:
    """시험할 채널 하나. RS485 쪽은 USB 변환기로, TCP 쪽은 클라이언트로 접속함"""
    def __init__(self, number, host, device, cfg):
        """number: 채널 번호 (1, 2)
        host: 컨버터 주소
        device: USB-RS485 변환기의 장치 이름
        cfg: 컨버터에서 읽은 채널 설정. USB 변환기를 같은 값으로 설정함
        """
        self.name = f"CH{number}"
        self.host = host
        self.port = cfg["tcp_port"]
        self.mask = 0x7F if cfg["data_bits"] == 7 else 0xFF
        bits = 1 + cfg["data_bits"] + (cfg["parity"] != "none") + cfg["stop_bits"]
        self.byte_time = bits / cfg["baudrate"]
        self.serial = serial.Serial(device, cfg["baudrate"], bytesize=cfg["data_bits"], parity=PARITY[cfg["parity"]],
                                    stopbits=cfg["stop_bits"], timeout=0.02, exclusive=True)
        self.tcp = self.connect()
        self.label = f"{self.name} (TCP {self.port} <-> {device}, {cfg['baudrate']} " \
                     f"{cfg['data_bits']}{cfg['parity'][0].upper()}{cfg['stop_bits']})"

    def connect(self):
        """TCP 클라이언트로 접속한 소켓을 돌려줌"""
        sock = socket.create_connection((self.host, self.port), 5)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(0.02)
        return sock

    def data(self, size):
        """임의의 데이터. 데이터 비트가 7이면 최상위 비트를 뺌"""
        return bytes(random.randrange(256) & self.mask for _ in range(size))

    def timeout(self, size):
        """이만큼의 데이터를 기다릴 시간 (초). 전송 시간에 1초의 여유를 더함"""
        return size * self.byte_time * 1.2 + 1.0

    def read_serial(self, size, timeout=None):
        """RS485 쪽에서 size바이트를 읽음. 시간이 지나면 그때까지 읽은 데이터를 돌려줌"""
        return read(self.serial.read, size, timeout or self.timeout(size))

    def read_tcp(self, size, sock=None, timeout=None):
        """TCP 쪽에서 size바이트를 읽음. sock을 주면 다른 클라이언트의 소켓에서 읽음"""
        return read((sock or self.tcp).recv, size, timeout or self.timeout(size))

    def drain(self):
        """아직 들어오고 있는 데이터를 모두 읽음. 정상이라면 비어 있음"""
        return self.read_serial(4096, 0.15) + self.read_tcp(4096, timeout=0.15)

    def close(self):
        """장치와 소켓을 닫음"""
        self.serial.close()
        self.tcp.close()


def read(receive, size, timeout):
    """size바이트를 모으거나 시간이 지날 때까지 receive를 반복해서 호출"""
    data = b""
    end = time.monotonic() + timeout
    while len(data) < size and time.monotonic() < end:
        try:
            data += receive(size - len(data))
        except socket.timeout:
            pass
    return data


def compare(sent, received):
    """보낸 데이터와 받은 데이터를 비교. 같으면 None, 다르면 처음 달라진 위치를 설명하는 문장"""
    if sent == received:
        return None
    if not received:
        return f"nothing received, {len(sent)} bytes sent"
    pos = next((i for i, (a, b) in enumerate(zip(sent, received)) if a != b), min(len(sent), len(received)))
    return f"{len(received)}/{len(sent)} bytes, first difference at {pos}: " \
           f"sent {sent[pos:pos + 8].hex(' ')}, received {received[pos:pos + 8].hex(' ')}"


def payloads(ch):
    """시험할 데이터: 가장 짧은 것, 일반적인 프레임, 모든 바이트 값, 버퍼보다 긴 것"""
    return {
        "1 byte": b"\x55",
        "Modbus frame": bytes(b & ch.mask for b in b"\x01\x03\x00\x00\x00\x0a\xc5\xcd"),
        "all values": bytes(range(ch.mask + 1)),
        "1000 bytes": ch.data(1000),
    }


def test_tcp_to_rs485(ch, _):
    """TCP로 보낸 데이터가 RS485에 그대로 나오는지 확인

    모든 시험 함수는 (시험할 채널, 다른 채널)을 받고, 성공하면 None, 실패하면 이유를 돌려줌
    """
    for name, data in payloads(ch).items():
        ch.tcp.sendall(data)
        error = compare(data, ch.read_serial(len(data)))
        if error:
            return f"{name}: {error}"


def test_rs485_to_tcp(ch, _):
    """RS485로 보낸 데이터가 TCP에 그대로 나오는지 확인"""
    for name, data in payloads(ch).items():
        ch.serial.write(data)
        error = compare(data, ch.read_tcp(len(data)))
        if error:
            return f"{name}: {error}"


def test_request_response(ch, _, count=50):
    """TCP에서 요청하고 RS485 기기가 응답하는 통신을 반복하고, 전송 시간을 뺀 지연을 출력"""
    times = []
    for i in range(count):
        request, response = ch.data(8), ch.data(25)
        start = time.monotonic()
        ch.tcp.sendall(request)
        error = compare(request, ch.read_serial(len(request)))
        if error:
            return f"request {i + 1}: {error}"
        ch.serial.write(response)
        error = compare(response, ch.read_tcp(len(response)))
        if error:
            return f"response {i + 1}: {error}"
        times.append((time.monotonic() - start - 33 * ch.byte_time) * 1000)
    print(f"       {count} exchanges, delay without line time: median {statistics.median(times):.0f} ms, "
          f"max {max(times):.0f} ms")


def test_two_clients(ch, _):
    """RS485 데이터가 두 클라이언트 모두에게 가고, 두 번째 클라이언트도 보낼 수 있는지 확인"""
    with ch.connect() as second:
        time.sleep(0.3)
        data = ch.data(50)
        ch.serial.write(data)
        error = compare(data, ch.read_tcp(len(data))) or compare(data, ch.read_tcp(len(data), second))
        if error:
            return f"RS485 to both clients: {error}"
        second.sendall(data)
        return compare(data, ch.read_serial(len(data)))


def test_isolation(ch, other):
    """한 채널의 데이터가 다른 채널로 새지 않는지 확인"""
    data = ch.data(20)
    ch.tcp.sendall(data)
    error = compare(data, ch.read_serial(len(data)))
    ch.serial.write(data)
    error = error or compare(data, ch.read_tcp(len(data)))
    leaked = other.drain()
    return error or (f"{len(leaked)} bytes appeared on {other.name}" if leaked else None)


def test_simultaneous(ch, other):
    """두 채널을 동시에, 서로 반대 방향으로 사용해도 데이터가 맞는지 확인"""
    errors = []

    def transfer(channel, to_rs485):
        """한 방향으로 500바이트씩 네 번 보내고 확인"""
        for _ in range(4):
            data = channel.data(500)
            if to_rs485:
                channel.tcp.sendall(data)
                error = compare(data, channel.read_serial(len(data)))
            else:
                channel.serial.write(data)
                error = compare(data, channel.read_tcp(len(data)))
            if error:
                errors.append(f"{channel.name}: {error}")
                return

    threads = [threading.Thread(target=transfer, args=args) for args in ((ch, True), (other, False))]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    return "; ".join(errors) or None


# 실행할 시험. 새 시험은 여기에 추가
TESTS = [
    ("TCP -> RS485", test_tcp_to_rs485),
    ("RS485 -> TCP", test_rs485_to_tcp),
    ("request / response", test_request_response),
    ("two TCP clients", test_two_clients),
    ("no crosstalk", test_isolation),
    ("both channels at once", test_simultaneous),
]


def read_config(host, user, password):
    """컨버터에 로그인해 현재 설정을 읽음"""
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor())
    login = json.dumps({"user": user, "password": password}).encode()
    opener.open(urllib.request.Request(f"http://{host}/api/login", login, {"Content-Type": "application/json"}), timeout=5)
    with opener.open(f"http://{host}/api/config", timeout=5) as response:
        return json.load(response)


def main():
    """채널마다 모든 시험을 실행. 하나라도 실패하면 1을 돌려줌"""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="192.168.4.1")
    parser.add_argument("--ch1", default="/dev/ttyUSB0")
    parser.add_argument("--ch2", default="/dev/ttyUSB1")
    parser.add_argument("--user", default="admin", help="login of the settings page")
    parser.add_argument("--password", default="admin")
    args = parser.parse_args()

    config = read_config(args.host, args.user, args.password)["channels"]
    if any(cfg["protocol"] != "none" for cfg in config):
        sys.exit("This test needs the protocol None on both channels")
    channels = [Channel(i + 1, args.host, device, config[i]) for i, device in enumerate((args.ch1, args.ch2))]
    time.sleep(0.5)

    failed = 0
    for ch, other in (channels, channels[::-1]):
        print(ch.label)
        for name, test in TESTS:
            for channel in channels:
                channel.drain()
            start = time.monotonic()
            error = test(ch, other)
            if not error and (extra := ch.drain()):
                error = f"{len(extra)} unexpected bytes: {extra[:16].hex(' ')}"
            failed += bool(error)
            print(f"  {'FAIL' if error else 'PASS'} {name} ({time.monotonic() - start:.1f} s)"
                  f"{': ' + error if error else ''}", flush=True)
    for channel in channels:
        channel.close()
    print(f"{failed} failed" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
