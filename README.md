# esp32-dual-rs485-wifi-conv

Dual RS485 to Wi-Fi converter firmware for ESP32-C5 (ESP32-C5-WROOM-1U-N8R8).

Prepare SDK
---
ESP-IDF v5.5.7 is included as a git submodule (`esp-idf`).

1. Install system packages, the submodule and the ESP32-C5 toolchain (once)
    ```shell
    $ bash scripts/install_sdk.sh
    ```

2. Set build environment (every new shell)
    ```shell
    $ source scripts/prepare_sdk.sh
    ```

Build and flash
---
The target (`esp32c5`) is set in `sdkconfig.defaults`.

`sdkconfig` is created by the first build from `sdkconfig.defaults` and the defaults of ESP-IDF, and is not part of the
repository. Settings that the firmware needs belong into `sdkconfig.defaults`. An existing `sdkconfig` does not follow later
changes there: compare, or delete it to create it again (this also discards your own `menuconfig` changes).

```shell
$ idf.py menuconfig   # optional: "RS485 WiFi Converter"
$ idf.py build
$ idf.py -p /dev/ttyACM0 flash monitor
```

Pin map (`main/include/hardware.h`)
---
| Function | GPIO | TCP port |
|---|---|---|
| Channel 1 TXD / RXD / RTS | 11 / 12 / 24 | 8081 |
| Channel 2 TXD / RXD / RTS | 0 / 1 / 23 | 8082 |
| Status LED | 25 | |
| RS485 activity LED | 26 | |
| Factory reset button (hold 5 s) | 28 | |

Channel 1 TXD is also the log output of the boot ROM. The firmware turns this log off and keeps both transceivers
in receive mode during a restart. When the power is switched on, the 10k pull-down resistors on DE (RTS) do this.

Status LED: on = connected to the router, slow blink = connecting, double flash = SoftAP, fast blink = factory reset

Settings page
---
1. Connect to the `YOG-RS485-XXXXXX` Wi-Fi (default password: `yogyui1234`) and open `http://192.168.4.1`
2. Log in with `admin` / `admin` and change the password in the system settings
3. Set the router, SoftAP password and TCP ports (network settings) and RS485 (serial settings). Only Wi-Fi, SoftAP
   and host name changes restart the board, everything else is applied at once.
4. Once connected to the router the SoftAP is turned off, unless it is set to always on in the network settings. Open `http://YOG-RS485-XXXXXX.local`,
   or the host name set in the network settings

The page uses HTTP without encryption: use it only in a trusted network. The TCP ports have no login,
but can be limited to a list of IP addresses.
A forgotten password can only be cleared with the factory reset button.

The page is available in Korean and English. Its status tab shows the system, and the traffic of the RS485 and TCP side
since start.

Settings of a channel

| Setting | Meaning |
|---|---|
| Maximum clients | TCP clients at the same time, 1 to 8, default 3 |
| Keep alive | Seconds until a silent TCP client is checked, default 30, 0: off. Without an answer it is disconnected about 15 s later |
| Timeout | Disconnect a TCP client after this many seconds without data in both directions, default 0: never |
| Allowed IP addresses | Optional, for both channels: only these addresses or ranges (`192.168.0.0/24`) may connect to the TCP ports. The settings page stays reachable. Not a protection against somebody who takes over an allowed address |
| When the maximum is reached | Refuse the new client (default), or disconnect the oldest one |
| Protocol | None: data is passed on unchanged. Modbus: Modbus TCP server for Modbus RTU devices, answers with exception 0x0B when a device does not respond within 1 s |
| Buffer size | Upper limit of one bundle, not a fill level to wait for. Data goes to TCP as soon as reception pauses (gap time) |
| Gap time | Idle time that ends a frame, 0: about 4 characters (4.2 ms at 9600 bps) |
| Flow control | Half-Duplex: wait until the bus is free before sending. None: send at once. Full-Duplex: same as None, DE and /RE are tied together on this board |

System log
---
The log tab shows restarts and their reason, Wi-Fi and TCP connections, logins and firmware updates. The latest 256 system and Wi-Fi
entries and 256 client and login entries are kept in memory that survives a restart or crash, but not a power loss or the reset
button. A firmware update can also clear it when the memory layout changes. The time is known after the first NTP answer.

System functions of the page
---
- **Time**: from an NTP server. An empty server name turns it off.
- **Export / import**: the settings as a JSON file, without the administrator account. The Wi-Fi passwords are only
  included on request, unencrypted, and after entering the administrator password.
- **Firmware update**: upload `build/esp32-dual-rs485-conv.bin`. Damaged files and firmware of other projects are refused.
  A new firmware that crashes within about 10 seconds after its start, or does not reach the router within 3 minutes, is
  replaced by the previous one. From the command line: `python3 scripts/ota_update.py --host <address>`. The rollback needs the bootloader of
  version 0.2.0 or later: flash once with `idf.py flash` before the first update.
- **Restart**: the whole system, only the serial ports (TCP clients stay connected) or only the network.

Work on the settings page without a board
---
```shell
$ python3 scripts/web_preview.py
```

Open `http://localhost:8000` (`admin` / `admin`). It serves `main/web/index.html` with a simulated converter:
edit the file and reload the browser. `--softap` starts without a router, `--host 0.0.0.0` allows access from a phone.

Bluetooth provisioning
---
While no router is configured, the router can also be set with Espressif's "ESP BLE Provisioning" app
(Android, iOS). The app only lists names that start with `PROV_`: change the prefix in
its settings to `YOG`. Select `YOG-RS485-XXXXXX` and enter the code `yogyui`. The settings are stored and the
board restarts only after the router accepted the connection. Bluetooth is turned off when unused for
10 minutes and starts again after a restart.

Hardware test
---
Connect a USB-RS485 converter to each channel, join the board's network and run:

```shell
$ python tests/rs485_tcp_test.py --host 192.168.4.1 --ch1 /dev/ttyUSB0 --ch2 /dev/ttyUSB1
```
