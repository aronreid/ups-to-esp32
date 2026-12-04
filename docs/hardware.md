# My UPS Pal Rev A hardware

Rev A is an open-hardware board that sits between a USB-only UPS and a Wi-Fi
network: 36 x 58 mm, two layers, an ESP32-S3-WROOM-1-N4 module, published
under CERN-OHL-S v2. Its schematic, layout, bill of materials and case are in
this repository, and it receives every firmware release.

A second board, Rev B, uses the ESP32-S3-WROOM-1-N16R8 module and has more memory; its hardware design is not published. Everything below describes Rev A.

<p align="center">
  <img src="img/reva-board.jpg" width="300" alt="A Rev A board, powered and running, with a UPS cable in its USB-A port">
  &nbsp;&nbsp;
  <img src="img/reva-case.jpg" width="420" alt="The same board in its printed case">
</p>

![top view](img/board-top.png)

The photos are a real board, running, and the same board in its printed case.
The other views on this page are renders of the design.

Every net and pin: [`hardware-schematic.md`](hardware-schematic.md). Parts and
ordering: [`BOM.md`](BOM.md). Schematic: [`schematic.pdf`](schematic.pdf).

## Specification

| | |
|---|---|
| Size | 36 x 58 mm, two-layer FR-4, no mounting holes |
| Module | ESP32-S3-WROOM-1-N4, 4 MB flash, no PSRAM |
| Power | 5 V on USB-C; any 1 A USB charger. Worst-case draw about 500 mA |
| UPS port | USB-A host, full speed (12 Mbps), switched and current-limited VBUS |
| Console | USB-C through a CH340C, with auto-reset for flashing |
| Protection | ESD arrays on both USB ports, 2 A hold resettable fuse |
| Display | optional 0.96" SSD1306 128x64 I2C OLED on J3 |
| Expansion | 7-pin header J5: 3V3, 5V, GND, GPIO10 to GPIO13 |
| Indicators | yellow status and red fault LEDs; RESET and BOOT buttons |
| Assembly | every part on the top side (JLCPCB Economic PCBA) |

Not part of Rev A: onboard battery backup, a second UPS port, Ethernet and
wide-input DC.

**The UPS's USB port sources no power.** It is a device port, so the board
supplies 5 V on VBUS. A build that leaves VBUS unpowered never enumerates.

## Circuit

```
USB-C --+-- 5V -- F1 polyfuse --+-- AP2114H-3.3 -- 3V3: module, CH340C, J3, LEDs, J5
        |                       +-- J5 pin 2
        |                       +-- AP2171W -- VBUS_A -- USBLC6 -- USB-A -- UPS
        |                            EN <- IO4, FLG -> IO5
        +-- D+/D- -- USBLC6 -- CH340C -- UART0 (IO43/44) -- ESP32-S3-WROOM-1-N4
                                DTR/RTS -- Q1/Q2 -- EN, IO0

ESP32-S3: IO19/20 -> USB-A D-/D+   IO8/9 -> J3 (I2C)   IO47/48 -> LEDs   IO10-13 -> J5
```

The 5.1 k pull-downs on CC1 and CC2 (R9, R10) make a USB-C charger supply
5 V; without them it supplies nothing. The CH340C runs at 3.3 V, so TXD/RXD
need no level shifting, and its `V3` pin ties to `VCC` (at 5 V it would need a
capacitor instead). Q1 and Q2 are the `esptool` auto-reset: both stay off when
DTR and RTS match, so a serial monitor does not reset the board. The two
USBLC6-2SC6 ESD arrays sit on the connector side of each USB pair. Order the
AP2114**H**-3.3: the HA's pinout puts VIN on ground.

## Power tree

USB-C VBUS enters through F1, a 2 A hold / 3.5 A trip polyfuse, onto the 5 V
rail. The rail feeds the AP2114H-3.3 (U3), which makes the 3.3 V rail, and the
AP2171W load switch (U4), whose output is VBUS on the USB-A port.

Worst-case 5 V draw is about 500 mA: S3 350 mA Wi-Fi transmit peak, CH340C
20 mA, OLED 20 mA when fitted, LEDs 10 mA, UPS interface under 100 mA. The
regulator dissipates about 0.2 W average and runs 40 to 50 °C.

**Regulator.** About 4.5 V reaches the regulator from a 4.75 V USB port, and
the AP2114H's 450 mV dropout leaves about 760 mV of headroom. An AMS1117 in
the same package and pinout drops 1200 mV and falls out of regulation on every
Wi-Fi transmit burst, which shows up as random resets. Do not substitute it.
Its recommended input maximum is 6 V; the AP2171W on the same rail is limited
to 6.5 V absolute maximum.

**Load switch.** The AP2171W limits at 1.5 A typical (1.1 A minimum, 1.9 A
maximum), with no ILIM pin: a fault limit, far above what a UPS interface
draws. It blocks reverse current, so no backfeed Schottky (which would cost
0.3 to 0.4 V) is fitted.

**Polyfuse.** A shorted UPS puts the switch's limit through F1 on top of the
board's own 400 mA: about 1.9 A at the typical limit, inside the 2 A hold. At
the worst-case limit there is no margin on paper, but into a dead short the
AP2171W thermally cycles within milliseconds, and a polyfuse needs seconds
above hold to trip. F1 still trips near 4 A on a short of the 5 V rail.

**C7**, the 100 µF on the switched VBUS, must stay between about 90 and
180 µF. Below that, hot-plugging a UPS with the 10 µF the USB specification
allows drags VBUS under the 4.4 V a host must hold. Above that, charging C7
through the switch's 0.6 ms rise trips its current limit and flags a fault at
every power-on.

## Pin assignment

| Signal | GPIO | Notes |
|---|---|---|
| USB host D- | 19 | Fixed by silicon. To USB-A via USBLC6. |
| USB host D+ | 20 | Fixed by silicon. To USB-A via USBLC6. |
| UART0 TX | 43 | To CH340C RXD |
| UART0 RX | 44 | To CH340C TXD |
| BOOT | 0 | Strapping pin. Tact switch to GND, 10k pull-up. |
| RESET | EN | Tact switch to GND, 10k pull-up, 1 µF to GND |
| I2C SDA (OLED) | 8 | 4.7k pull-up |
| I2C SCL (OLED) | 9 | 4.7k pull-up |
| Status LED (yellow) | 48 | Plain LED, 1k series, active high |
| Fault LED (red) | 47 | Plain LED, 1k series, active high |
| VBUS enable | 4 | AP2171W EN, active high, **100k pull-down to GND** |
| VBUS fault | 5 | AP2171W FLG, open drain, active low, **10k pull-up to 3V3** |
| Expansion | 10, 11, 12, 13 | J5 pins 4 to 7 |

GPIO26 to GPIO32 belong to the module's SPI flash and are not brought out.
GPIO3, GPIO45 and GPIO46 are strapping pins left unconnected, so their
internal pull-downs select 3.3 V `VDD_SPI` and normal boot. GPIO0 is pulled up
with no capacitor on it. `EN` carries Espressif's recommended 10 kΩ and 1 µF.
GPIO35 to GPIO38 are free on the N4, which has no PSRAM, and are unconnected.

The 100k pull-down on GPIO4 keeps VBUS off until firmware turns it on, which
also covers the power-up glitches Espressif warns of on GPIO17 to GPIO20.
**The enable is active high.** The AP2161W has the same package and pinout
with an active-low enable: fitted instead, it would turn VBUS off when
firmware turns it on, and the UPS would never enumerate.

The status LED is yellow (591 nm). A green LED's forward voltage is about
3.3 V, the rail driving it, so green lights on some boards and not others.

## Expansion header J5

Male 7-pin 2.54 mm header on the left edge.

| J5 pin | Signal |
|---|---|
| 1 | 3V3 |
| 2 | 5V |
| 3 | GND |
| 4 | GPIO10 |
| 5 | GPIO11 |
| 6 | GPIO12 |
| 7 | GPIO13 |

Pins 4 to 7 are the firmware's four Outputs: switches or buttons set up on the
board's page, for a relay module or anything else that takes a 3.3 V logic
input (see Outputs in [`firmware.md`](firmware.md)).

Pins 2 and 3 can feed the board with 5 V. Do not do that while USB-C is
plugged in: the two sources are in parallel with no ORing diode.

## OLED header J3

The OLED is optional. The web interface shows the same values, and mDNS
(`ups-esp32-XXXX.local`) finds the board without a screen.

![the board with an OLED fitted](img/board-oled.png)

J3 is placed so a 0.96" module sits flat over the board, inside the outline
and clear of the antenna end. (The 3D model is an Adafruit breakout standing
in for the generic modules most people buy.)

> [!CAUTION]
> **J3's four pins, from pin 1 (the square pad), are 3V3, GND, SDA, SCL.**
> Most 0.96" SSD1306 modules print `GND, VCC, SCL, SDA`. Seated directly, such
> a module gets 3V3 on its ground pin and is destroyed.
>
> Read the labels on the module in your hand before first power:
>
> - **`GND, VCC, SCL, SDA`** (the common case): do not seat it. Wire four
>   jumpers: module VCC to J3 pin 1, module GND to pin 2, SCL to pin 3, SDA to
>   pin 4. Only the power pair crosses.
> - **`VCC, GND, SCL, SDA`**: the power pins match J3, so it plugs straight
>   in. Listings reuse stock photos; check the photo of the actual pin labels
>   before ordering one.
> - **Anything else**: confirm the pinout from its datasheet or with a
>   continuity check first.
>
> Either way, flash the **`reva-oled`** build (`sdkconfig.defaults.reva-oled`;
> `ups-adaptor-reva-oled-full.bin` for the first flash over USB, after which
> the board updates itself). It swaps SDA and SCL in software to match. The
> plain Rev A build leaves the display off, because it cannot know which way
> round the module is wired.

| J3 pin | Signal |
|---|---|
| 1 | 3V3 |
| 2 | GND |
| 3 | SDA |
| 4 | SCL |

Firmware drives an **SSD1306, 128x64, I2C**, at address **0x3C** and 400 kHz.

- **1.3" modules are often SH1106.** Its 132-column RAM offsets the panel by
  2, so an SSD1306 driver draws it shifted and wrapped. The firmware is
  SSD1306-only.
- **Some modules are strapped for 0x3D**, by a jumper or resistor on the back.
  Firmware probes 0x3C and logs a warning if nothing answers, so a wrong
  address looks like an absent display.

J3 is a female socket, because modules ship with male pins. A fitted module
covers both LEDs, so firmware draws the LED state on the screen. Take the
display off where Wi-Fi range matters: it sits a few millimetres above the
antenna.

J3 and J5 are through-hole; JLCPCB fits them by hand for a fee, or solder
them yourself.

## Layout constraints

- **Antenna keep-out.** The WROOM-1's PCB antenna overhangs the board outline,
  with no copper on either layer beneath it and nothing metallic within about
  15 mm. The module sits at the antenna end and everything else is laid out
  around it.
- **Bulk capacitance.** The 100 µF bulk capacitor sits next to the module's
  3V3 pin. Wi-Fi transmit bursts are why ESP32 designs brown out.
- **USB routing.** Full speed needs no controlled impedance, but D+/D- run as
  a tight, matched pair on the top layer over continuous ground, with no
  stubs. Each USBLC6 sits on the connector side of its pair.
- **Thermal.** The regulator tab has at least 100 mm² of copper on the output
  rail, with vias to the bottom layer.

## Mechanical

The board has no mounting holes; a case holds it by its edges, so the outline
is the mechanical interface. A printed case wants about 0.3 mm of clearance
per side. Both USB connectors are on one short edge, away from the antenna, so
one wall carries both openings, and the expansion header
on the left long edge. Keep the antenna end of any case plastic and empty: no
screws, threaded inserts or metal clips within about 15 mm.

The USB-A receptacle is the XKB U231-091N-4BLRA00-S, a right-angle USB 3.0
9-contact Type-A used as USB 2.0: pins 1 to 4 are VBUS, D-, D+, GND, and the
five SuperSpeed pads are unconnected.

## The case

Printable, no supports, no screws to close it: the board drops into the tray
and the cover snaps on and holds it down. Files are in
[`../hardware/enclosure/`](../hardware/enclosure/).

| File | What it is |
|---|---|
| `ups-adaptor-tray.stl` | the tray, for sitting on a shelf |
| `ups-adaptor-tray-wall.stl` | wall-mount tray: two countersunk holes for #6 / 3.5 mm flat-head wood screws, 23 mm apart on the centreline, hidden once the board is in |
| `ups-adaptor-cover.stl` | the cover, with light pipe guides over the LEDs and pinholes for RESET and BOOT |
| `ups-adaptor-lightpipes.stl` | two 3 mm light pipes, printed in clear PETG and pressed into the guides |
| `ups-adaptor-cover-labelled.3mf` | three-colour Bambu Studio / Orca project: labels inlaid in filament 2, light pipes printed in place in filament 3 |
| `ups-adaptor-cover-noname.stl`, `-noname-labelled.3mf` | the same cover without the name |
| `ups-adaptor-cover-blank.stl` | the cover with no words |
| `ups-adaptor-cover-oled*.stl`, `.3mf` | the same covers with a window for a display on J3 |

Either tray takes either cover. Print the cover upside down, as the file is
oriented, so the labels are the first layers and a multi-colour print changes
filament only there.

Both trays carry "Contains FCC ID: 2AC7Z-ESPS3WROOM1" and "Contains IC:
21098-ESPS3WROOM1" underneath, as the Wi-Fi module's certification requires.
They are not a compliance claim for the board itself.

## Schematic

[![the schematic, click for the PDF](img/schematic.svg)](schematic.pdf)

[PDF](schematic.pdf) · [SVG](img/schematic.svg) · KiCad source in
[`../hardware/kicad/`](../hardware/kicad/). Net-by-net detail is in
[`hardware-schematic.md`](hardware-schematic.md).

## Opening and editing the design

The design is a KiCad project in `hardware/kicad/`:

| File | What it is |
|---|---|
| `ups-adaptor.kicad_pro` | project: design rules, net classes |
| `ups-adaptor.kicad_sch` | schematic |
| `ups-adaptor.kicad_pcb` | board |

Open it in KiCad 10 or later. Only the standard KiCad symbol, footprint and 3D
libraries are used.

Outputs, all committed so an order can be placed without KiCad:

| Path | What it is for |
|---|---|
| `hardware/fab/ups-adaptor-gerbers.zip` | the PCB upload: copper, mask, paste and silkscreen for both sides, edge cuts, the job file and the two drill files |
| `hardware/fab/ups-adaptor-jlcpcb-order.zip` | the gerber zip, `bom.csv`, `cpl.csv` and a `README.txt` with the order settings, in one download |
| `hardware/fab/SOURCE.sha256` | SHA-256 of the `.kicad_pcb` the outputs were plotted from, so a stale output can be detected |
| `hardware/bom/bom.csv` | the assembly BOM upload, every line pinned to an LCSC code |
| `hardware/bom/cpl.csv` | the placement upload, pad centroids and checked rotations |
| `hardware/enclosure/` | the printable case |

To regenerate the gerbers, plot only the manufacturing layers and the PTH and
NPTH Excellon drill files:

```sh
kicad-cli pcb export gerbers --layers F.Cu,B.Cu,F.Mask,B.Mask,F.Paste,B.Paste,F.Silkscreen,B.Silkscreen,Edge.Cuts \
    -o gerber/ hardware/kicad/ups-adaptor.kicad_pcb
kicad-cli pcb export drill -o gerber/ hardware/kicad/ups-adaptor.kicad_pcb
```

A position file from `kicad-cli pcb export pos` needs two corrections before
it becomes `cpl.csv`: pad centroids instead of footprint anchors (three parts
differ by millimetres), and seven rotations decided by JLC's assembly preview.
Both are in [`BOM.md`, Placement](BOM.md#placement-centroids-and-rotations).
