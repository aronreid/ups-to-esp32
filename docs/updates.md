# Firmware updates

A board updates itself over the network from this repository's
[Releases](../../../releases), with no cable or computer.

## What a release contains

| File | Board | Use |
|---|---|---|
| `ups-adaptor-reva.bin` | Rev A | what a Rev A board downloads when it updates |
| `ups-adaptor-reva-oled.bin` | Rev A with the OLED fitted | the same, for that build |
| `ups-adaptor-revb.bin` | Rev B | what a Rev B board downloads when it updates |
| `ups-adaptor-*-full.bin` | each board | bootloader, partition table and application, for a first flash at offset 0 |

Plus `SHA256SUMS.txt`. Each image names its board in its header, and a board
refuses an image that is not its own.

## How an update happens

1. The board checks the release list every twelve hours, unless you turn the
   check off. The Firmware group in the page's Board section shows the newest
   release for its channel with its notes; **check now** checks at once.
2. **Install** downloads the image into the spare application slot, checks its
   signature and board name, and asks for a restart. The UPS is read
   throughout.
3. After the restart the new firmware runs on trial. Once it has stayed up for
   five minutes and answered a few requests, it is kept. If it does not come
   back, the bootloader starts the previous firmware. Wi-Fi details, login and
   settings live outside the application slots and survive either way.

During the trial, any restart or power cut returns the board to the previous
firmware; the Firmware group shows how long is left. **Keep this version**
makes the new firmware permanent once it has run for two minutes. A setting
that restarts the board (a new address, IPv6, the board's names, another Wi-Fi
network) asks to keep it as part of the save.

A board updated from a release that had no login must have one set right
after; see [`getting-started.md`](getting-started.md#the-login).

## A board with no internet access

Download your board's application image from the releases page (for example
`ups-adaptor-revb.bin`, not the `-full` image). On the board's page open Board,
and under Firmware press **install from file**. It needs the login.

The file is checked like a download: it must be built for this board, and a
board running a release takes only files signed with the project's key. A file
that fails is refused before anything runs, and the page says why. Otherwise
the board restarts and runs on trial as above.

## Signed updates

Release images are signed with the project's key, and a board running a
release refuses an update that is unsigned, signed with another key, or changed
after signing. The page says so and the board keeps what it has. The check is
in the firmware, not burned into the chip, so a USB cable can always flash
anything.

If you build your own firmware:

- A build without `sdkconfig.defaults.signed` accepts updates by board name
  only.
- A board running a project release accepts only signed updates. To run your
  own build on it, flash it over USB.
- Installing a project release on a board that ran your own build switches it
  to signed updates only, until it is flashed by cable again.

## Channels

The project's fleet server sets each board's channel when it checks in. A
board that has never checked in is on `production`.

| Channel | Offers | Installs |
|---|---|---|
| `production` | full releases only, plus release candidates if you turn on **run release candidates** | when you press Install; by itself with **run release candidates** on |
| `debug` | the release named for that board, otherwise the latest full release | by itself |
| `dev` | the newest release of any kind, including release candidates | by itself |

Boards sold to customers are on `production`. A board is put on the other two
only on purpose, so release candidates run on real hardware before a release.

## Release candidates

A release candidate (`vX.Y-rcN`) is a pre-release. A production board is
offered one only if its owner turns on **run release candidates** on the
Board page. With it on, the board installs each newer version by itself, the
full release that follows included, and restarts into it. Candidates are removed from the
release list once their release is published.

## Flashing over USB

For a first flash, or to recover a board, write the full image at offset 0
with `esptool.py`:

```sh
esptool.py --chip esp32s3 write_flash 0x0 ups-adaptor-reva-full.bin
```

This erases the board's settings. To keep them, write the application image
alone at `0x20000`; see [`../firmware/README.md`](../firmware/README.md).
