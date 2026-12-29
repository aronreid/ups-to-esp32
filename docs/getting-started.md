# Getting started

## Quick install

You need a USB-connected UPS, a 5 V USB-C phone charger, and a phone or laptop with Wi-Fi.

1. Plug the UPS's USB cable into the board's **USB-A** port.
2. Power the board from its **USB-C** port, with the charger in a **battery-backed**
   outlet on the UPS. On unprotected mains the board goes dark at the moment it has
   something to report.
3. Join the **`ups-esp32-XXXX`** Wi-Fi network, open **http://192.168.4.1/** if the setup
   page does not appear, pick your network and choose a username and password for the board.
4. Open the address the page shows, or `http://ups-esp32-XXXX.local/`. You should see the
   battery gauge and live readings.
5. Point your software at NUT port **3493**, UPS name **`ups`**, no credentials. The
   README's *Works with* table has the settings for each client.

A board that arrived flashed needs nothing else. The sections below cover flashing,
the login, naming, addresses and recovery.

## Home Assistant

Home Assistant offers a new NUT device by itself only while it has no NUT device set up
and no other one waiting to be added. If this board is not offered, or it is your second,
use **Add to Home Assistant** on the Board page, or in Home Assistant choose Settings,
Devices & services, Add integration, NUT. Enter the board's address and port 3493 and
leave the username and password empty.

With MQTT on and its Home Assistant discovery ticked (Board page, Advanced, MQTT), every
board appears by itself, however many you have.

On a UPS that reports its load and rating but not watts, the board works the watts out
and sends them over NUT as `ups.realpower`. Home Assistant keeps that sensor disabled:
open the UPS's device page and enable it there. If the board was in Home Assistant before
it sent watts, reload the NUT integration first, or the sensor is not listed. It is an estimate that moves in steps of
1% of the rating.

## Flashing

Download `ups-adaptor-<board>-full.bin` from [Releases](../../../releases): `reva` for
Rev A, `reva-oled` for Rev A with the display, `revb` for Rev B. Write it to offset 0
over the USB-C port:

```sh
esptool.py --chip esp32s3 write_flash 0x0 ups-adaptor-revb-full.bin
```

The board enters the bootloader by itself; no button is needed.

## The login

The page and every change need the login, including UPS commands over NUT
(`upscmd -u`). Reading the UPS never does: Home Assistant, a NAS and Prometheus read it
with no setup.

On Rev A the login is over plain HTTP: it keeps people out of the settings but encrypts
nothing. Rev B can also serve its page over HTTPS. See
[`firmware.md`](firmware.md#the-login).

A board with no login can be claimed by the first device on your network that asks.
That is the state after the serial `clear-login` command, and after an update from a
release that had no login. Set one right away.

## Names

The Names row on the Board page can give the board its own name (`garage-ups.local`)
and the UPS a name other than `ups`. Both are optional. The board still answers to
`ups-esp32-XXXX.local`; a renamed UPS has to be renamed in each NUT client too.

## A fixed address

Set a fixed IPv4 address in setup ("Fixed IPv4 address (advanced)")
or later on the Fixed address row, under Advanced on the Board page. The board checks that your router answers
from it. If not, it uses an automatic address until it restarts and says so on its page,
so a typo cannot lose it.

## IPv6

The IPv6 row, under Advanced on the Board page, is "IPv4 only" (the default) or "IPv4 + IPv6". With IPv6
on, the board takes addresses from your router's announcements (SLAAC) and lists them on
the card. DNS servers from the router or stateless DHCPv6 are used after the IPv4 one,
never in its place.

NUT, the page and SNMP answer over IPv6 only to your own network: link-local and unique
local addresses, and the board's own /64. A device on another subnet is refused with a
short message (the page) or `ERR ACCESS-DENIED` (NUT); use the IPv4 address, the `.local`
name or the `fd...` address instead. There is no IPv6-only mode and no fixed IPv6
address: updates come from GitHub, which has no IPv6 address, so IPv4 stays on. The
HTTPS certificate names the IPv4 address and `.local` names, so for HTTPS over IPv6 open
`https://<name>.local/`.

**Answer IPv6 from other networks** (off by default) lets other subnets reach the board
over IPv6, for a network split into VLANs. Turn it on only if your router blocks incoming
IPv6 from the internet, as most do. Otherwise anyone on the internet can read your UPS
over NUT and `/metrics` (no password), over SNMP with its community, and can try to
guess your login. Enough wrong guesses lock the web login for everyone for a minute at a
time; browsers already logged in keep working. Plain http, your password included, is
not encrypted.

The setting needs a login and does nothing without one. Turning IPv6 off or removing
the login turns it off, and NUT clients from other networks are dropped at their next
command. The first login can only be created from the board's own network.

## Recovery

| Situation | What to do |
|---|---|
| No readings | Reseat the UPS's USB cable and check the UPS is on. The board recovers by itself. |
| New Wi-Fi, old one still on | On the board's page, open Board, then Wi-Fi, and enter the new network. If the board cannot join it, it comes back on the old one |
| Moved house or changed Wi-Fi | Connect the board to a computer and open https://myupspal.com/flash in Chrome or Edge, or press BOOT five times within four seconds: the setup access point returns |
| Forgot the login | Type `clear-login` on the USB-C serial console (115200 baud), which removes only the login, or press BOOT five times, which also clears Wi-Fi |
| Page unreachable after an update | Wait: the board rolls back a version that does not come up within minutes |
| Nothing responds | Flash the `-full` image over USB (see Flashing); this erases the settings |
| UPS not supported | See [tested-ups.md](tested-ups.md). The page has a button to send your UPS's details to the developer. |
| Giving the board away | Press BOOT five times first: it clears Wi-Fi, the login, the HTTPS keys and, on Rev B, the Tailscale identity |

Updates are offered on the board's page and never install until you press Install.
Channels and signed images: [`updates.md`](updates.md).
