# My UPS Pal: ESP32 NUT server for USB UPSes <img src="docs/img/flag-ca.svg" height="22" alt="Canadian flag">

[![Licence: GPL-3.0-or-later](https://img.shields.io/badge/firmware-GPL--3.0--or--later-blue)](LICENSE)
[![Latest release](https://img.shields.io/github/v/release/aronreid/ups-to-esp32?label=latest%20release)](../../releases)
[![Hardware: CERN-OHL-S v2](https://img.shields.io/badge/Rev%20A%20hardware-CERN--OHL--S%20v2-blue)](hardware/LICENSE)

**Put a USB-only UPS on your network. No Raspberry Pi, no SD card, no vendor network
card that costs more than the UPS.**

Plug it into the UPS's USB port and this ESP32-S3 board is a Network UPS Tools (NUT) server on TCP 3493. Home
Assistant, Synology, TrueNAS, unraid, Proxmox and `upsmon` connect to it the way they connect to
`upsd`, because that is what it is.

It runs on the [My UPS Pal board](https://myupspal.com/?utm_source=github&utm_medium=readme) or on any
ESP32-S3 with USB host that you already have: see [Dev boards](docs/dev-board.md).

<p align="center">
  <img src="docs/img/ui-desktop.png" width="720" alt="The board's web page: battery gauge, live readings and the UPS's controls">
</p>

## Features

| Rev B board | |
|---|---|
| Module | ESP32-S3-WROOM-1-N16R8: 16 MB flash, 8 MB PSRAM, rated to 65 °C |
| Size | 36 × 58 mm |
| Power | 5 V over USB-C, about 0.4 W, at most 0.5 A: any 1 A charger will do |
| Ports | USB-A to the UPS (switched, limited to 1 A); USB-C for power, flashing and console |
| Protection | ESD on both USB ports, 3 A resettable fuse |
| Wi-Fi | 2.4 GHz, 802.11 b/g/n |
| Extras | STATUS and FAULT LEDs, BOOT and RESET buttons, header for a 0.96-inch OLED |
| Case | prints without supports, snap-on cover, wall-mount holes for #6 / 3.5 mm screws |

- NUT on port 3493, UPS name `ups`, no login to read. It reports what the UPS's own HID
  descriptor provides and offers only the commands that UPS has (self-test, beeper,
  shutdown). Nothing is guessed.
- A web page with the readings, the UPS's controls and the NUT connection string. A login
  guards setup, changes and UPS commands; shutdown needs `OFF` typed to arm it.
- Browser setup through a Wi-Fi access point. The board is then at
  `ups-esp32-XXXX.local`, a name you choose, or a fixed IP.
- Signed over-the-air updates with automatic rollback.
- Reconnects on its own after a Wi-Fi drop or a UPS that stops answering.
- Prometheus `/metrics`, SNMP v2c with traps, and MQTT with Home Assistant discovery.
- Four header outputs: named switches or buttons for a relay module.
- Rev B adds HTTPS, Tailscale, a long readings history and an outage log.

## Works with

| Client | Configuration |
|---|---|
| Home Assistant | **NUT** integration, discovered if it is your first NUT device. Otherwise use **Add to Home Assistant** on the Board page. Host `ups-esp32-XXXX.local`, port `3493`, UPS `ups`, no credentials. |
| Synology DSM | Control Panel → Hardware & Power → UPS → *Enable UPS support*, type *Synology UPS server*, the board's IP. |
| TrueNAS / unraid | UPS service in "slave" or network mode, same address and port. |
| Linux / Proxmox | `upsmon`, or `upsc ups@ups-esp32-XXXX.local` |
| Prometheus | Scrape `/metrics`. Names follow `nut_exporter`, so its dashboards carry over. |
| MQTT | Board page → Advanced → MQTT: enter your broker. Home Assistant finds the UPS and outputs. |
| LibreNMS, PRTG, Zabbix | Board page → Advanced → SNMP: set an SNMP community. UPS-MIB (RFC 1628), plus traps for on-battery, low-battery and back-on-mains. |

Which UPSes work: [`docs/tested-ups.md`](docs/tested-ups.md), or search the
[full compatibility list](https://myupspal.com/compatibility?utm_source=github&utm_medium=readme).

## The boards

**Rev B** is the production board. Its hardware design is not published. Ready-made
boards, with or without the OLED, are sold at
[myupspal.com](https://myupspal.com/?utm_source=github&utm_medium=readme) and ship from Canada.

**Rev A** is open hardware under CERN-OHL-S v2, with less memory and a different
fuse rating. Its design files and case are in this repository and it gets every firmware
release: see [`docs/hardware.md`](docs/hardware.md).

Boards labelled "UPS to ESP32 Module" are the same product under its earlier name and
update as before.

## Quick start

1. Download `ups-adaptor-<board>-full.bin` from [Releases](../../releases) and flash it
   over USB: `esptool.py --chip esp32s3 write_flash 0x0 ups-adaptor-revb-full.bin`
2. Join the `ups-esp32-XXXX` access point, open `http://192.168.4.1/`, choose your
   network and set the login.
3. Point your NUT client at port 3493, UPS name `ups`.

## Documentation

- [Getting started](docs/getting-started.md): flashing, setup, login, fixed address, recovery
- [Tested UPSes](docs/tested-ups.md)
- [Updates](docs/updates.md): signed images and update channels
- [Firmware](docs/firmware.md): architecture, HID-to-NUT mapping, web API
- [Building from source](firmware/README.md)
- [Dev boards](docs/dev-board.md): running on a generic ESP32-S3, or a Waveshare ESP32-P4 board with Ethernet and PoE
- [Hardware](docs/hardware.md): Rev A board, case, spec, pin map, circuit
- [Schematic](docs/hardware-schematic.md): every Rev A net and pin
- [Bill of materials](docs/BOM.md): parts and ordering from JLCPCB
- [Privacy](docs/privacy.md) and [Security](SECURITY.md)
- [Changelog](docs/CHANGELOG.md)

## Security and privacy

Updates are signed and checked by the board before they install. Reading the UPS never
needs the login. The board sends a short check-in that you can turn off in one click; see
[`docs/privacy.md`](docs/privacy.md), and [`SECURITY.md`](SECURITY.md) for physical-access risks.

## Licence

Firmware is GPL-3.0-or-later ([`LICENSE`](LICENSE)); vendored code keeps its own licence
([`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)). Rev A hardware is CERN-OHL-S v2
([`hardware/LICENSE`](hardware/LICENSE)): make and sell boards freely, and publish your
sources if you distribute a modified version. If Rev B hardware is ever published it
will be CC BY-NC-SA 4.0, with a commercial licence needed to sell boards made from it.
The name and logo are trademarks covered by neither licence
([`TRADEMARKS.md`](TRADEMARKS.md)); photos of real boards are all rights reserved.
`tools/test/jlc_cpl_rotations.csv` is a verbatim copy from
[JLCKicadTools](https://github.com/matthewlai/JLCKicadTools), GPL-3.0-or-later.
Contributions need a sign-off: see [`CONTRIBUTING.md`](CONTRIBUTING.md).

Built with help from AI coding tools; the design, direction and review are the author's.

---

<p align="center"><img src="docs/img/flag-ca.svg" height="14" alt="">&nbsp; <b>Designed in Canada</b></p>
