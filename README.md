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

```shell
$ idf.py menuconfig   # optional: "RS485 WiFi Converter"
$ idf.py build
$ idf.py -p /dev/ttyACM0 flash monitor
```

Default pin map (`menuconfig` > RS485 WiFi Converter > Pin map)
---
| Function | GPIO | TCP port |
|---|---|---|
| Channel 1 TXD / RXD / RTS | 11 / 12 / 24 | 8081 |
| Channel 2 TXD / RXD / RTS | 0 / 1 / 23 | 8082 |
| Status LED | 25 | |
| RS485 activity LED | 26 | |
| Factory reset button (hold 5 s) | 28 | |

Status LED: on = connected to the router, slow blink = connecting, double flash = SoftAP, fast blink = factory reset

Settings page
---
1. Connect to the `RS485-CONV-XXXXXX` Wi-Fi (default password: `rs485conv`) and open `http://192.168.4.1`
2. Set the router, RS485 and TCP port. The board restarts after saving.
3. Once connected to the router the SoftAP is turned off. Open `http://rs485-conv-xxxxxx.local`

The page has no login: anyone on the same network can change the settings.

Bluetooth provisioning
---
While no router is configured, the router can also be set with Espressif's "ESP BLE Provisioning" app
(Android, iOS). Select `PROV_RS485_XXXXXX` and enter the code `rs485conv`. The settings are stored and the
board restarts only after the router accepted the connection. Bluetooth is turned off when unused for
10 minutes and starts again after a restart.

Hardware test
---
Connect a USB-RS485 converter to each channel, join the board's network and run:

```shell
$ python tests/rs485_tcp_test.py --host 192.168.4.1 --ch1 /dev/ttyUSB0 --ch2 /dev/ttyUSB1
```
