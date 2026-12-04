# Bill of materials and ordering

Rev A, per board, and how to order it from JLCPCB. The upload files are
`hardware/bom/bom.csv` and `hardware/bom/cpl.csv`. Prices are LCSC's at
quantity 10 and they move: treat them as an order of magnitude, not a quote.

## Parts

| Ref | Part | LCSC | Qty 10 | Ext |
|---|---|---|---|---|
| U1 | ESP32-S3-WROOM-1-**N4** | `C2913197` | $2.93 | $2.93 |
| U2 | CH340C, WCH (`C7464026` is the same part under a newer listing if `C84681` shows as discontinued) | `C84681` | $0.50 | $0.50 |
| U3 | **AP2114H**-3.3TRG1 SOT-223, 450 mV dropout | `C150716` | $0.062 | $0.06 |
| U4 | **AP2171W**G-7 SOT-23-5, active-high enable | `C110466` | $0.092 | $0.09 |
| D1, D2 | USBLC6-2SC6 SOT-23-6, ST | `C7519` | $0.176 | $0.35 |
| J1 | HRO TYPE-C-31-M-12, USB-C 16P | `C165948` | $0.097 | $0.10 |
| J2 | XKB U231-091N-4BLRA00-S, USB-A right-angle (USB 3.0 9P, used as 2.0) | `C2880618` | $0.14 | $0.14 |
| Q1, Q2 | MMBT3904 SOT-23 | `C20526` | ~$0.01 | $0.02 |
| SW1, SW2 | XKB TS-1187A-B-A-B tact switch | `C318884` | Basic | ~$0.04 |
| D3 | KENTO KT-0603**Y** yellow | `C2287` | ~$0.01 | ~$0.01 |
| D4 | KENTO KT-0603R red | `C2286` | Basic | ~$0.01 |
| F1 | PTTC SMD1206P200TF, 2 A hold / 3.5 A trip | `C545216` | $0.038 | $0.04 |
| J3 | 4-pin 2.54 mm socket, through-hole | | | |
| J5 | 7-pin 2.54 mm header, through-hole | | | |

### Passives

Every passive is JLC Basic, stocked in the millions, and **imperial** 0402
where the footprint says 0402. Each is pinned to an LCSC code (see
[Never leave a line blank](#never-leave-a-line-blank)).

| Ref | Value | LCSC | Part | Size |
|---|---|---|---|---|
| R1, R2, R7, R8 | 1 k ±1% | `C11702` | 0402WGF1001TCE | 0402 imperial |
| R3, R4, R12 | 10 k ±1% | `C25744` | 0402WGF1002TCE | 0402 imperial |
| R5, R6 | 4.7 k ±1% | `C25900` | 0402WGF4701TCE | 0402 imperial |
| R9, R10 | 5.1 k ±1% | `C25905` | 0402WGF5101TCE | 0402 imperial |
| R11 | 100 k ±1% | `C25741` | 0402WGF1003TCE | 0402 imperial |
| C3, C6, C9, **C8** | 100 nF 16 V X7R | `C1525` | CL05B104KO5NNNC | 0402 imperial |
| C1 | 1 µF **25 V** X5R | `C52923` | CL05A105KA5NQNC | 0402 imperial |
| C4, **C5** | 22 µF **25 V** X5R | `C45783` | CL21A226MAQNNNE | 0805 |
| C2, C7 | 100 µF 6.3 V X5R | `C15008` | CL31A107MQHNNNE | 1206 |

Three lines use one part for two specifications, which is one fewer unique
part on the order:

- **C8** is specified 100 nF 25 V but sits on VBUS_A, a 5 V rail. A 16 V X7R
  is 3.2x margin, so it shares C3/C6/C9's part.
- **C5** is specified 22 µF 6.3 V on +3V3 and **C4** 22 µF 16 V on +5V. One
  25 V part in the same 0805 covers both and holds more capacitance under DC
  bias than either.
- **C1** is specified 16 V; the Basic 0402 1 µF is 25 V.

R9 and R10, the 5.1 k resistors, are the USB-C CC1 and CC2 pull-downs. Without
them no charger supplies 5 V.

## Parts that must not be substituted

Each of these has a look-alike that shares the package and often the pinout,
and is stocked at LCSC, so a search by package or description reaches the
wrong one. Order by LCSC code.

| Order | Never | Why |
|---|---|---|
| **AP2171W** `C110466` | AP2161W `C176957` | Same package and pinout; the AP2161 has an active-**low** enable. With R11 pulling EN to ground it would sit switched on at power-up, and firmware driving the pin high to turn VBUS on would turn it off: the UPS never enumerates and the power-cycle recovery runs backwards. |
| **AP2114H**-3.3TRG1 `C150716` | AP2114**HA**-3.3TRG1 `C460314` | Same SOT-223; the HA has pin 1 VIN, pin 2 GND. Fitting it puts the input rail on ground. |
| **AP2114H**-3.3 `C150716` | AMS1117-3.3 (JLC Basic) | Same package and pinout; 1200 mV dropout against 450 mV. On a USB supply that can sit at 4.5 V at the regulator it falls out of regulation on every Wi-Fi transmit burst, which presents as random resets. |
| **KT-0603Y** yellow `C2287` | a green 0603 LED | A green LED's forward voltage is about 3.3 V, the rail driving it through 1 k. A green part lights on some boards and not others. |
| **CH340C** | CH340G | Same SOP-16; the G needs an external 12 MHz crystal on pins 7 and 8, which are unconnected on this board because the C has its own. |
| capacitors **with the voltage rating** in the value | the cheapest part at the capacitance | A value without a rating hands the choice to JLC's matcher, which on a 5 V rail reaches for a 6.3 V 1206. See below. |

## Capacitor voltage ratings

Every capacitor value carries its rating. A ceramic on a 5 V rail wants 16 V
or better, since cable inductance rings on top of USB's 5 V +5%. Class-II
ceramics also lose capacitance under DC bias: a 100 µF 6.3 V X5R is about
48 µF at 3.3 V and nearer 38 µF at 5 V.

**C7 is the one compromise.** It is the USB host port's bulk, and JLC's Basic
library has no 1206 above 6.3 V at this value; a 25 V part in the same package
is 22 µF, less than the 6.3 V part after derating. So C7 runs at 79% of its
rating, about 38 µF against the 120 µF USB nominally asks of a host port. The
inrush a device draws on insertion is bounded by the load switch's current
limit. If a UPS ever fails to enumerate on plug-in, try a second 100 µF in
parallel; there is room beside C7.

## Cost

Parts come to roughly **$4.70** a board, and the module is about 60% of that.
A 0.96" SSD1306 module adds about $2.

JLC's Economic assembly adds a setup fee, a stencil fee, a small fee per
solder joint, and about **$3 per distinct Extended part per order**; Basic and
Preferred Extended parts carry no fee. Rev A has nine Extended lines (U1, U2,
U3, U4, J1, J2, D1/D2, D3, F1), and none has a Basic or Preferred part that
fits. The fees are fixed per order, so the per-board price falls steeply up to
about ten boards and slowly after that. Ten is a sensible first order.

## PCB process: 2-layer FR-4, 1 oz

JLC's published limits
([PCB](https://jlcpcb.com/capabilities/pcb-capabilities),
[assembly](https://jlcpcb.com/capabilities/pcb-assembly-capabilities))
against the board's measured geometry. KiCad's DRC does not check silkscreen
line width or text height, so these are measured directly.

| Limit | JLC | This board |
|---|---|---|
| Track width | 0.10 mm | **0.20 mm** |
| Track clearance | 0.10 mm | **0.20 mm** (board rule) |
| Via hole | 0.15 mm | **0.30 mm** |
| Via pad | 0.25 mm | **0.60 mm** |
| Via annular ring | 0.05 mm | **0.15 mm** |
| Plated-hole annular ring | 0.18 mm absolute, 0.25 recommended | **0.20 mm** (J1 shield leg) |
| Via hole to via hole | 0.20 mm | **0.52 mm** |
| Plated hole to plated hole | 0.45 mm | **0.51 mm** |
| Copper to board edge | 0.20 mm | **0.90 mm** |
| Silkscreen line width | 0.15 mm | **0.15 mm** |
| Silkscreen text height | 1.00 mm | **1.00 mm** |

Everything has margin except the two silkscreen rows and J1's shield leg.
J1's 0.20 mm ring, on the stock USB-C footprint's shield legs, is above JLC's
absolute minimum and below their recommended 0.25 mm. It builds.

Order settings: JLC's defaults. 2 layers, 1.6 mm FR-4, 1 oz copper, HASL,
green with white silkscreen, tented vias. Tented matters: U1's thermal vias
have no back mask opening and the back silkscreen prints over them. JLC
prints its order number somewhere of its choosing; the back of this board is
artwork, so pay to remove it or accept it.

## Assembly: Economic PCBA

Every part is on the top side: Economic PCBA places one side only, and
Standard PCBA's minimum board is **70 x 70 mm**. Set the assembly side to
**top only**.

| Limit | JLC | This board |
|---|---|---|
| Board size | 10 x 10 mm to 470 x 500 mm | 36 x 58 mm |
| Smallest package | 0402 | 0402 |
| Minimum IC pin pitch | 0.40 mm | 1.27 mm (SOIC-16) |
| Edge rails | not required | none |
| Placement sides | **one** | one (top) |

J3 and J5 are the only through-hole parts, 11 joints, and are **not in
`cpl.csv`**. JLC fits them by hand at a labour fee per order plus a few cents
a joint, or solder them yourself; decide before ordering.

## Uploads

| Tab | File |
|---|---|
| PCB | `hardware/fab/ups-adaptor-gerbers.zip` |
| BOM | `hardware/bom/bom.csv` |
| Placement | `hardware/bom/cpl.csv` |

`hardware/fab/ups-adaptor-jlcpcb-order.zip` holds all three plus a
`README.txt` with the order settings, so an order can be placed without KiCad.
`hardware/fab/SOURCE.sha256` records the SHA-256 of the `.kicad_pcb` the
outputs were plotted from; if the board no longer hashes to it, the outputs
are stale ([`hardware.md`](hardware.md#opening-and-editing-the-design)).

**Do not upload KiCad's raw position export.** It carries anchors and KiCad's
own angles, and would fit seven parts the wrong way round and misplace three.

### Placement: centroids and rotations

JLC's assembly preview draws its own library model at the file's angle on top
of the gerbers. It is the authority on placement.

**Positions are pad centroids.** `kicad-cli pcb export pos` writes each
footprint's anchor, and a machine puts the part's centroid there. Where they
differ, the part lands off its pads by that much:

| Part | Anchor vs pad centroid | Why |
|---|---|---|
| **U1** ESP32-S3-WROOM-1 | **3.77 mm** | the anchor is the module body centre, and the antenna end carries no pads |
| **J2** XKB USB-A | **2.49 mm** | body centre vs pads at one end |
| **J1** HRO USB-C | **1.46 mm** | same |

Every other part agrees to better than 0.01 mm. `cpl.csv` carries pad
centroids.

**Angles are KiCad's, except seven the preview decided.** The community
reel-angle table often applied to KiCad exports is not used: it draws Q2
ninety degrees out and J1 upside down.

| Ref | CPL | What the preview shows |
|---|---|---|
| U2 SOIC-16 | **0** | body runs east-west, 8 pads north and 8 south |
| U3 SOT-223 | **180** | 3 leads west, tab east |
| U4 SOT-23-5 | **270** | 3 leads west, 2 east |
| D1, D2 SOT-23-6 | **270** | 3 leads west, 3 east |
| Q1 SOT-23 | **180** | 2 leads west, 1 east |
| Q2 SOT-23 | **270** | 2 leads south, 1 north |
| **J1 USB-C**, U1 | **KiCad's angle** | no correction |

Before paying: upload, open the Component Placements preview, zoom each
non-passive part and check the model's leads sit on the pads. Fix any that do
not in `cpl.csv` and upload again.

**Polarity on silk:** a dot marks pin 1. D3 and D4 carry a bar across the
cathode end instead (pin 1 is the cathode). Check D1 to D4 against the render.

### Never leave a line blank

Every line in `bom.csv` carries an LCSC code, including commodity passives.
KiCad's footprint `R_0402_1005Metric` means imperial 0402 (metric 1005); JLC's
matcher reads it as metric 0402, which is imperial **01005**: 0.4 x 0.2 mm, a
quarter the length of the pads and below Economic PCBA's floor. A blank line
resolves like this:

| Line | What the matcher chooses | What it is |
|---|---|---|
| R1,R2,R7,R8 1k | `C606165` RC0100FR-071KL | **01005**, out of stock |
| R3,R4,R12 10k | `C364373` RC0100FR-0710KL | **01005**, out of stock |
| R5,R6 4.7k | `C850286` RC0100FR-074K7L | **01005**, out of stock |
| R9,R10 5.1k | `C2766418` 0105WHJ0512TDE | **01005**, ±5%, out of stock |
| R11 100k | `C723496` RC0100FR-07100KL | **01005**, out of stock |
| C1, C3/C6/C9, C8 | nothing | lines "not selected" |

The substitution happens inside JLC's cart, where the design files cannot see
it. Pin the code, and check each passive's size against its footprint.

## Before ordering

1. Check stock on every line.
2. Confirm **Basic vs Extended** for every line in JLC's parts library (shown
   only in a browser).
3. Decide whether JLC fits J3 and J5.
4. Check the seven rotations and D1 to D4 polarity in the assembly preview.

KiCad reports three cosmetic warnings the board ships with, none a JLC rule
violation: `silk_overlap` (text crossing a part outline), `silk_over_copper`
(silk over a mask opening, which the fab clips) and `isolated_copper` (dead
pour islands, removed at fill time).
