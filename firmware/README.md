# Building the firmware

The firmware builds with **ESP-IDF 5.5.6**. `CMakeLists.txt` refuses any other
ESP-IDF line, so a build on 5.4 or 6.x stops at configure.

## Install ESP-IDF

```sh
git clone --branch v5.5.6 --depth 1 --recursive --shallow-submodules \
    https://github.com/espressif/esp-idf.git ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3
. ~/esp/esp-idf/export.sh        # in every shell, before idf.py
```

`export.sh` expects the `python3` first on `PATH` to be the version
`install.sh` ran with. If it cannot find its virtual environment, put that
Python first on `PATH` and run it again.

## Choose a board

The board is chosen at build time with `SDKCONFIG_DEFAULTS`. Give each target
its own build directory: ESP-IDF reads the defaults only when it first
generates `sdkconfig`, so a reused directory keeps the first board's settings.

| Board | `SDKCONFIG_DEFAULTS` | Image name |
|---|---|---|
| Rev A | `sdkconfig.defaults` | `ups-adaptor-reva` |
| Rev A with the OLED fitted | `sdkconfig.defaults;sdkconfig.defaults.reva-oled` | `ups-adaptor-reva-oled` |
| Rev B | `sdkconfig.defaults;sdkconfig.defaults.revb;sdkconfig.defaults.tailscale` | `ups-adaptor-revb` |
| ESP32-S3 dev board | `sdkconfig.defaults;sdkconfig.defaults.dev-s3` | `ups-adaptor-dev-s3` |
| ESP32-S3 dev board, N16R8 | `sdkconfig.defaults;sdkconfig.defaults.revb;sdkconfig.defaults.dev-s3-psram;sdkconfig.defaults.tailscale` | `ups-adaptor-dev-s3-psram` |
| Waveshare ESP32-P4-ETH, ESP32-P4-POE-ETH | `sdkconfig.defaults;sdkconfig.defaults.revb;sdkconfig.defaults.ws-p4-eth;sdkconfig.defaults.tailscale` | `ups-adaptor-ws-p4-eth` |

The P4 board also needs `-DIDF_TARGET=esp32p4`, and one more file on chips before
revision 3.0. The dev board builds get no updates over the air; see
[`../docs/dev-board.md`](../docs/dev-board.md).

```sh
cd firmware

# Rev A
idf.py -B build-reva -DSDKCONFIG=build-reva/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults" \
    -DUPSA_IMAGE_NAME=ups-adaptor-reva build

# Rev B
idf.py -B build-revb -DSDKCONFIG=build-revb/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.revb;sdkconfig.defaults.tailscale" \
    -DUPSA_IMAGE_NAME=ups-adaptor-revb build
```

`UPSA_IMAGE_NAME` goes into the image header, and a board installs an update
only if it matches its own. Pin maps and other board differences live in
`components/board`; application code contains no GPIO numbers.

Two more overlays:

- `sdkconfig.defaults.signed` adds the signed-update check that release images
  carry. A build with it refuses updates not signed with its own key, and must
  itself be signed before it runs. Leave it out unless you manage your own key;
  see [`../docs/updates.md`](../docs/updates.md).
- `sdkconfig.defaults.tailscale` adds Tailscale. It is in every Rev B build and
  does not fit on Rev A.

## Flash and watch the console

Over the board's USB-C port; auto-reset enters the bootloader, so no button is
needed:

```sh
idf.py -B build-reva -p /dev/cu.wchusbserial-XXXX -b 460800 flash monitor
```

To keep a set-up board's Wi-Fi details and login, write only the application:

```sh
esptool.py --chip esp32s3 -p /dev/cu.wchusbserial-XXXX -b 460800 \
    write_flash 0x20000 build-reva/ups-adaptor-reva.bin
```

The console runs at 115200 baud. Opening the port does not reset the board; to
see the log from power-on, pulse RTS (EN) low and high.

After the first flash, join the `ups-esp32-XXXX` access point and open
`http://192.168.4.1/` to set up the rest.

## Where things are

| Path | What it holds |
|---|---|
| `main/` | start-up and the task layout |
| `components/board` | per-board pin maps and board names |
| `components/ups_hid` | the USB host and HID Power Device reader |
| `components/nut_server` | the NUT protocol server on TCP 3493 |
| `components/snmp` | the SNMP v2c agent and trap sender |
| `components/webui` | the web page, its JSON API and `/metrics` |
| `components/netmgr` | Wi-Fi or wired Ethernet, the setup access point, the fixed address, names |
| `components/ota` | update checks, download, verification and rollback |
| `components/auth`, `tlscert` | the login and the board's HTTPS certificate |
| `components/history`, `outagelog` | Rev B's history and outage log |
| `components/tailnet`, `microlink`, `wireguard_lwip` | Tailscale (Rev B) |
| `components/display` | the optional OLED |
| `components/fleet` | the check-in |
| `components/crashlog` | what is kept about a crash for the next check-in |

Architecture and behaviour: [`../docs/firmware.md`](../docs/firmware.md).
