#!/usr/bin/env python3
"""Hardware test of the RS485 <-> TCP bridge.

Connects to both TCP ports as a client and to both RS485 buses through
USB-RS485 converters. Serial settings and TCP ports are read from the board.

    python tests/rs485_tcp_test.py --host 192.168.4.1 --ch1 /dev/ttyUSB0 --ch2 /dev/ttyUSB1

Requires pyserial (included in the ESP-IDF Python environment).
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
    def __init__(self, number, host, device, cfg):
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
        sock = socket.create_connection((self.host, self.port), 5)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(0.02)
        return sock

    def data(self, size):
        return bytes(random.randrange(256) & self.mask for _ in range(size))

    def timeout(self, size):
        return size * self.byte_time * 1.2 + 1.0

    def read_serial(self, size, timeout=None):
        return read(self.serial.read, size, timeout or self.timeout(size))

    def read_tcp(self, size, sock=None, timeout=None):
        return read((sock or self.tcp).recv, size, timeout or self.timeout(size))

    def drain(self):
        """Everything still arriving, normally nothing"""
        return self.read_serial(4096, 0.15) + self.read_tcp(4096, timeout=0.15)

    def close(self):
        self.serial.close()
        self.tcp.close()


def read(receive, size, timeout):
    data = b""
    end = time.monotonic() + timeout
    while len(data) < size and time.monotonic() < end:
        try:
            data += receive(size - len(data))
        except socket.timeout:
            pass
    return data


def compare(sent, received):
    if sent == received:
        return None
    if not received:
        return f"nothing received, {len(sent)} bytes sent"
    pos = next((i for i, (a, b) in enumerate(zip(sent, received)) if a != b), min(len(sent), len(received)))
    return f"{len(received)}/{len(sent)} bytes, first difference at {pos}: " \
           f"sent {sent[pos:pos + 8].hex(' ')}, received {received[pos:pos + 8].hex(' ')}"


def payloads(ch):
    return {
        "1 byte": b"\x55",
        "Modbus frame": bytes(b & ch.mask for b in b"\x01\x03\x00\x00\x00\x0a\xc5\xcd"),
        "all values": bytes(range(ch.mask + 1)),
        "1000 bytes": ch.data(1000),
    }


def test_tcp_to_rs485(ch, _):
    for name, data in payloads(ch).items():
        ch.tcp.sendall(data)
        error = compare(data, ch.read_serial(len(data)))
        if error:
            return f"{name}: {error}"


def test_rs485_to_tcp(ch, _):
    for name, data in payloads(ch).items():
        ch.serial.write(data)
        error = compare(data, ch.read_tcp(len(data)))
        if error:
            return f"{name}: {error}"


def test_request_response(ch, _, count=50):
    """TCP client as Modbus style master, the RS485 device answers"""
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
    data = ch.data(20)
    ch.tcp.sendall(data)
    error = compare(data, ch.read_serial(len(data)))
    ch.serial.write(data)
    error = error or compare(data, ch.read_tcp(len(data)))
    leaked = other.drain()
    return error or (f"{len(leaked)} bytes appeared on {other.name}" if leaked else None)


def test_simultaneous(ch, other):
    """Both channels at once, in opposite directions"""
    errors = []

    def transfer(channel, to_rs485):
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


TESTS = [
    ("TCP -> RS485", test_tcp_to_rs485),
    ("RS485 -> TCP", test_rs485_to_tcp),
    ("request / response", test_request_response),
    ("two TCP clients", test_two_clients),
    ("no crosstalk", test_isolation),
    ("both channels at once", test_simultaneous),
]


def read_config(host, user, password):
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor())
    login = json.dumps({"user": user, "password": password}).encode()
    opener.open(urllib.request.Request(f"http://{host}/api/login", login, {"Content-Type": "application/json"}), timeout=5)
    with opener.open(f"http://{host}/api/config", timeout=5) as response:
        return json.load(response)


def main():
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
