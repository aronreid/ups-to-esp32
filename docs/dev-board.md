# Running the firmware on an ESP32-S3 dev board

The firmware also builds for a generic ESP32-S3 dev board. You build and flash it
yourself; these builds are not released and do not update over the air. To update,
pull the code and build again.

## What you need

- An ESP32-S3 board that brings out GPIO19 and GPIO20, the native USB pins. On
  boards with two USB ports, the native one is marked "USB" or "OTG" and the serial
  one "UART" or "COM". The UPS goes on the native one. A classic ESP32, C3 or C6
  has no USB host and cannot do this.
- A cable from that port to the UPS: USB-C to USB-B if the native port is USB-C,
  otherwise a USB-A socket on those pins (an OTG adapter or a wired cable) and a
  USB-A to USB-B cable.
- 5 V out to the UPS on that port. The UPS's USB port takes no power of its own
  and never connects without it, and many dev boards do not supply it by default.
  Check the schematic: some have a solder jumper (on the ESP32-S3-DevKitC-1 and its
  clones, the "USB-OTG" pad on the underside), others need 5 V wired to the
  socket's VBUS pin.

## Pick the build

| Your board | Build | What you get |
|---|---|---|
| Any S3, with or without PSRAM | `dev-s3` | NUT, the web page, Home Assistant, Prometheus, battery tests |
| An S3 on an N16R8 module (16 MB flash, 8 MB octal PSRAM) | `dev-s3-psram` | All of the above, plus Tailscale, HTTPS, the outage log and long history |

The module name is printed on its metal shield, for example `ESP32-S3-WROOM-1-N16R8`.
An N8R8 or N8R2 takes the `dev-s3` build.

## Build

Install ESP-IDF 5.5.6 as described in [`../firmware/README.md`](../firmware/README.md), then:

```sh
cd firmware

# dev-s3
idf.py -B build-dev-s3 -DSDKCONFIG=build-dev-s3/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.dev-s3" \
    -DUPSA_IMAGE_NAME=ups-adaptor-dev-s3 build

# dev-s3-psram
idf.py -B build-dev-s3-psram -DSDKCONFIG=build-dev-s3-psram/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.revb;sdkconfig.defaults.dev-s3-psram;sdkconfig.defaults.tailscale" \
    -DUPSA_IMAGE_NAME=ups-adaptor-dev-s3-psram build
```

Keep the defaults files in that order: the PSRAM build takes the Rev B settings,
then changes what differs on a dev board.

## Flash

Flash over the board's serial port (the "UART" or "COM" one), not the port the UPS
uses:

```sh
# dev-s3
idf.py -B build-dev-s3 -p /dev/cu.usbserial-XXXX flash monitor

# dev-s3-psram
idf.py -B build-dev-s3-psram -p /dev/cu.usbserial-XXXX flash monitor
```

To flash from a browser on a computer without ESP-IDF, merge the build into one
file and write it with ESPHome's web flasher, https://web.esphome.io, in Chrome or
Edge (Connect, Install, choose the file):

```sh
# dev-s3
idf.py -B build-dev-s3 merge-bin -o dev-s3-full.bin

# dev-s3-psram
idf.py -B build-dev-s3-psram merge-bin -o dev-s3-psram-full.bin
```

The merged file covers the settings area too, so the board starts over. The
installer at https://myupspal.com/flash writes only signed releases for My UPS Pal
boards, not your own builds.

On first boot the board starts its setup network. Join it and open
`http://192.168.4.1/` to enter your Wi-Fi details and a login.

## What is different from a My UPS Pal board

- No switch on the UPS's USB power. When a UPS stops answering, the board
  reconnects to it, but cannot power-cycle its USB the way a My UPS Pal board can.
  If the UPS stays stuck, unplug its USB cable and plug it back in.
- No status lights or display. The web page shows everything.
- No updates over the air. The update check finds no image for this board.
- Tested less. Every release is tested on Rev A and Rev B; the dev builds run the
  same code and are checked to compile, but not every release is tried on one.

## Check-in

Like a My UPS Pal board, a dev board sends a short check-in by default: a hardware
ID, which build it runs (`ups-adaptor-dev-s3` or `ups-adaptor-dev-s3-psram`), the
firmware version, uptime, why it last restarted, and which optional features are
switched on (on or off only). It tells the project how many people use these builds. One click on the page turns it off; see
[`privacy.md`](privacy.md).

If it does not find your UPS, open an issue with the board you used and the UPS
model.
