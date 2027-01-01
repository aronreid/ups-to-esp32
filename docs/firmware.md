# My UPS Pal firmware reference

## Architecture

| Component | What it does |
|---|---|
| `main/` | startup order and wiring only |
| `components/board/` | pin maps, VBUS load switch, fault line, button, status LEDs |
| `components/ups_hid/` | USB host, descriptor parsing, feature-report polling |
| `components/nut_server/` | TCP 3493, NUT protocol |
| `components/snmp/` | SNMP v2c agent (UDP 161, UPS-MIB) and trap sender |
| `components/outputs/` | the expansion header's four outputs: switches and buttons |
| `components/mqttlink/` | MQTT with Home Assistant discovery: readings and outputs |
| `components/webui/` | HTTP setup + status + OTA, embedded single page, /metrics |
| `components/netmgr/` | Wi-Fi STA, provisioning SoftAP, reconnect forever, mDNS, names |
| `components/auth/` | the login: hashing, tokens, lockout |
| `components/tlscert/` | the board's own HTTPS certificate (Rev B) |
| `components/ota/` | release checks, download, signature and name checks, rollback |
| `components/fleet/` | the check-in, and the channel it brings back |
| `components/crashlog/` | what a crash leaves for the next check-in |
| `components/history/` | readings history (Rev B) |
| `components/outagelog/` | the outage log on its own flash partition (Rev B) |
| `components/tailnet/` | Tailscale, over the vendored microlink/ and wireguard_lwip/ (Rev B) |
| `components/display/` | optional SSD1306, compiled out when not fitted |

`ups_data_t` is the only shared state. `ups_hid` writes it under a mutex;
`nut_server` and `webui` read snapshots. GPIO numbers appear only in
`components/board` (`board.h`). One board serves one UPS.

**Absent is not zero.** A value the UPS does not report is `null` in JSON,
has no `VAR` line in NUT, is missing from `/metrics` and is `noSuchInstance`
in SNMP. It is never `0`.

## USB HID acquisition

The board is the USB host and supplies VBUS to the UPS. Per attach:

1. `board_vbus_set(true)`, settle 500ms.
2. Enumerate, read string descriptors into `mfr` / `model` / `serial`.
3. `GET_DESCRIPTOR(Report)` and walk it with `hid_parse_report_descriptor`.
4. `hid_apply_quirks` for known vendor descriptor bugs.
5. Poll on a 2s interval.

Most values arrive only via `GET_REPORT(Feature)` control transfers, which
`ups_hid` issues directly against `usb_host`. After `FAILURES_BEFORE_RESET` (5)
consecutive failed polls, `ups_hid_recover` drops VBUS for 2s and
re-enumerates, once per wedge.

Every Power Device and Battery System field in the descriptor is parsed. A
usage's meaning depends on its enclosing collection (`Voltage` 0x84:0x30
appears under `Input`, `Battery` and `PowerSummary`), so the parser records
the nearest significant collection with each field and `hid_find_in` does the
lookup. `ups_varmap.c` holds the usage+collection to NUT name table.

| Channel | What it carries |
|---|---|
| NUT (3493) | Standard NUT variable names, plus `ups.status` flags |
| `/api/status` | The same, as JSON, for the web UI |
| `/api/vars` | Every NUT variable the UPS provides, as JSON |
| `/api/descriptor` | The UPS's USB report descriptor, byte for byte |

### UPS profiles

A UPS with no profile is expected to work. `components/ups_hid/ups_profiles.c`
is a table keyed on VID and PID that patches models observed reporting a value
incorrectly, with a `fixup` and a `note`. Matching is exact `vid`+`pid`, then
`vid` + `UPS_PID_ANY`, then `NULL` for the generic path; the matched profile
name is logged and shown in `/api/status`.

Several CyberPower models declare a wrong unit exponent for `output.voltage`,
giving 1230 or 12.3 where the real value is 123. `hid_apply_quirks` corrects
this, keyed on VID and usage, as NUT's `cps-hid` subdriver does.

## HID usage to NUT variable mapping

Confirmed against an APC Back-UPS RS 1000G capture (`captures/051d-0002-*`).

| Page | Usage | `ups_data_t` field | NUT variable | Unit |
|---|---|---|---|---|
| 0x85 Battery | 0x66 RemainingCapacity | `battery_charge` | `battery.charge` | % |
| 0x85 Battery | 0x68 RunTimeToEmpty | `battery_runtime` | `battery.runtime` | s |
| 0x84 Power | 0x30 Voltage (battery path) | `battery_voltage` | `battery.voltage` | V |
| 0x84 Power | 0x30 Voltage (input path) | `input_voltage` | `input.voltage` | V |
| 0x84 Power | 0x32 Frequency | `input_frequency` | `input.frequency` | Hz |
| 0x84 Power | 0x30 Voltage (output path) | `output_voltage` | `output.voltage` | V |
| 0x84 Power | 0x35 PercentLoad | `ups_load` | `ups.load` | % |
| 0x84 Power | 0x44 ConfigActivePower | `ups_realpower_nom` | `ups.realpower.nominal` | W |

Other standard variables (`input.transfer.low`/`.high`, `battery.capacity`,
`battery.charge.low`, `ups.delay.shutdown`, `ups.beeper.status`,
`ups.test.result` and the rest) are mapped in `ups_varmap.c`.

### Scaling

A field's real value is `raw * 10^(unit_exponent - unit_offset)`, where
`unit_offset = 2*length_exp + 3*mass_exp` from the HID Unit field (HID's SI
Linear system uses centimetres and grams). That gives 7 for volts and watts
and 0 for amps, seconds, hertz and dimensionless values.

### Status bits

Assembled into `ups.status`:

| Page | Usage | Bit | NUT flag |
|---|---|---|---|
| 0x85 | 0xD0 ACPresent | `UPS_STATUS_ONLINE` | `OL` |
| 0x85 | 0x45 Discharging | `UPS_STATUS_ONBATT` / `UPS_STATUS_DISCHARGE` | `OB` / `DISCHRG` |
| 0x85 | 0x42 BelowRemainingCapacityLimit | `UPS_STATUS_LOWBATT` | `LB` |
| 0x85 | 0x44 Charging | `UPS_STATUS_CHARGING` | `CHRG` |
| 0x85 | 0x4B NeedReplacement | `UPS_STATUS_REPLACEBATT` | `RB` |
| 0x84 | 0x65 Overload | `UPS_STATUS_OVERLOAD` | `OVER` |
| 0x84 | 0x69 ShutdownImminent | - | drives `LB` as a fallback |
| 0x84 | 0x73 CommunicationLost | - | marks the snapshot stale |
| 0x85 | 0xD1 BatteryPresent | - | absent battery is a fault |
| 0x85 | 0xDB VoltageNotRegulated | - | informational |

Where `ACPresent` is absent, `OL` is derived as "not Discharging". A UPS
reporting neither yields `OFF`. `LB` follows the UPS's own
`BelowRemainingCapacityLimit` flag; the firmware does not compute it, so it
can arrive at a charge above `battery.charge.low`.

### Power, runtime and battery dates

`battery.runtime` is the UPS's own `RunTimeToEmpty` estimate at present load.
`ups.realpower` is the UPS's measured value when it gives one. Otherwise
`ups_power_watts` derives `PercentLoad% × ConfigActivePower`, which appears in
`/api/status` as `power` with `power_est` true (`realpower` is the measured
value only), on the page with a `~`, and in MQTT marked estimated. Load is
whole percent, so it moves in steps of 1% of the rating (6 W on a 600 W UPS)
and is weak at light loads. It returns `UPS_VALUE_ABSENT` when neither route
exists, or the rating is 0. NUT sends the estimate as `ups.realpower` too,
since NUT has no name for an estimated value and Home Assistant makes a power
sensor from that variable alone. **NUT** under Advanced on the Board page
(`POST /api/nut {"estimate":false}`) turns that off, and `ups.realpower` is
then left out unless measured. SNMP and Prometheus' `ups.realpower` series never
carry that estimate. An APC read over Modbus is the exception to "measured":
its `ups.realpower` is load times rating, as in NUT's own driver, and is not
marked.

`battery.date` is when the battery was fitted and `battery.date.maintenance`
when it is due for replacement. A UPS that stores a fitted date keeps it;
otherwise the board stores it against that UPS's USB IDs, model and serial,
for up to eight UPSes. Replacement is due a number of years after fitting
(three unless changed, 1 to 10) or on a fixed date. From then `ups.alarm`
carries "Battery replacement due!", after any alarm the UPS raises itself. The
board never sets `RB` for this. Without a set clock nothing is due.

### Serial UPS (experimental)

A UPS with only an RS-232 port can be read through a USB-to-serial adapter in
the UPS port. **Serial UPS** under Advanced on the Board page
(`POST /api/serial {"on":true}`) turns it on; it is off by default, and then
the board recognises an adapter but sends it nothing.
`CONFIG_UPSA_SERIAL_EXPERIMENTAL` builds it in.

- **Adapters** (`serial_adapter.h`), by USB ID: Prolific PL2303, FTDI, Silicon
  Labs CP2101 to CP2104, WCH CH340 and CH341. Opened at 2400 8N1, no flow
  control, DTR and RTS low.
- **UPSes**: CyberPower's text protocol (`powerpanel.c`) and APC's Smart
  signalling (`apc_smart.c`). Until one identifies itself, only each protocol's
  identity request is sent, every 10 seconds. After that only requests that
  read a value are sent: no test, beeper or shutdown command. APC's Microlink
  (Smart-UPS SMT and SMX) is not supported over serial.
- **Cable**: APC's 9-pin ports are not wired as RS-232 usually is, and an
  ordinary cable can switch the UPS off. Use APC's 940-0024C or the same wiring.

`/api/status` has it as `ups.serial`: `on`, `maker`, and `state`, 0 no adapter,
1 found but turned off, 2 no answer, 3 an unknown answer, 4 the board's own
bytes came back, 5 a UPS answered, 6 adapter not supported, 7 adapter failed.

## NUT

| Command | Behaviour |
|---|---|
| `VER` | `My UPS Pal <version>` |
| `NETVER` / `PROTVER` | `1.3` |
| `HELP` | the command list |
| `LIST UPS` | one entry, `ups` unless the owner renamed it on the Names row, with a description |
| `LIST VAR ups` | every populated variable |
| `LIST RW ups` | the writable variables |
| `LIST CMD ups` | the commands the attached UPS implements |
| `LIST CLIENT ups` | the address of each client that has sent `LOGIN` |
| `GET VAR ups <var>` | one variable, or `ERR VAR-NOT-SUPPORTED` |
| `GET DESC ups <var>` | short description |
| `GET UPSDESC ups` / `GET CMDDESC ups <cmd>` | descriptions |
| `GET NUMLOGINS ups` | how many connections have sent `LOGIN` |
| `USERNAME` / `PASSWORD` / `LOGIN` / `LOGOUT` | accepted; credentials are checked at a write |
| `FSD ups` | needs the login; `ups.status` starts with `FSD`, which tells every client to shut down |
| `INSTCMD ups <cmd>` / `SET VAR ups <var> <value>` | need the login |
| `STARTTLS` | `OK STARTTLS` and a TLS handshake on the same socket when the board has a certificate; otherwise `ERR FEATURE-NOT-CONFIGURED` |
| anything else | `ERR UNKNOWN-COMMAND` |

Errors use NUT's own vocabulary: `ERR UNKNOWN-UPS`, `ERR VAR-NOT-SUPPORTED`,
`ERR CMD-NOT-SUPPORTED`. `GET VAR` is answered from the same string `LIST VAR`
builds, so the two always agree.

A primary `upsmon` waits for the other machines to log out before it shuts
down, up to its `HOSTSYNC`, and sends `FSD` so they go at once. Without a login
on the board, or with a different one in `upsmon.conf`, `FSD` is refused and
each secondary shuts down by itself after its own `HOSTSYNC` (15 s by default)
on a low battery. `FSD` ends when the UPS is on mains, at the earliest 60
seconds after it was set, so machines that start again stay up.

Reads need no login. `INSTCMD` and `SET VAR` are refused without it, in
`upsd`'s words and order: `ERR USERNAME-REQUIRED`, `ERR PASSWORD-REQUIRED`,
`ERR ACCESS-DENIED`. The login is checked before the UPS or command name. A
monitor that sends credentials and only reads (Synology sends
`monuser`/`secret`) is never refused.

    upscmd -u admin -p yourpassword ups@ups-esp32-XXXX.local load.off

### Commands

`/api/cmd` and NUT's `INSTCMD` take the same names: `test.battery.start.quick`,
`test.battery.start.deep`, `test.battery.stop`, `beeper.disable`,
`beeper.enable`, `beeper.mute`, `load.off` (arg = seconds), plus
`battery.charge.low` (arg = percent) and `battery.date`, which NUT models as
read-write variables.

| Command | Usage | Page |
|---|---|---|
| `test.*` | `Test` 0x58 | Power Device |
| `beeper.*` | `AudibleAlarmControl` 0x5A | Power Device |
| `lowbatt.limit` | `RemainingCapacityLimit` 0x29 | Battery System |
| `load.off` | `DelayBeforeShutdown` 0x57 | Power Device |

- A command is offered only if its usage is in the UPS's descriptor
  (`discover_caps` sets bits in `ups_data_t.caps`). Otherwise it returns
  `ESP_ERR_NOT_SUPPORTED` and the page shows no button.
- Writes are read-modify-write, so other fields in the same report are kept.
- Commands are queued and run on the polling task between polls.
- `Test` is written 1/2/3 for quick/deep/abort and read as 0 "No test",
  1 "Done and passed", 2 "Done and warning", 3 "Done and error", 4 "Aborted",
  5 "In progress", 6 "No test initiated", matching `usbhid-ups`.
- What a deep test does is the UPS's choice; some run their quick test.
  `DEEP_KNOWN` in `index.html` lists known models. A deep test is refused
  unless the battery reads 100 % (`test_guard.h`; NUT clients get
  `ERR INSTCMD-FAILED`). `test.battery.start.deep` stays in `LIST CMD`.
- A brief all-zero status is held over while the UPS is attached; past five
  minutes the UPS's USB is power-cycled (`status_hold.h`).
- `load.off` cuts power to everything the UPS feeds, possibly including the
  board. The page keeps the button disabled until someone types `OFF`.

## Web API

One embedded page with no CDN or framework. Every POST is refused if a browser
sent it from another page (its `Origin` names a different host); scripts send
no `Origin` and are unaffected. Where a login is needed, send the page's token
in `X-Auth-Token`, or the username and password as HTTP Basic:

    curl -u admin:pass -X POST http://ups-esp32-XXXX.local/api/reboot

| Method | Path | Login | What it does |
|---|---|---|---|
| GET | `/` | no | status + setup page |
| GET | `/metrics` | no | Prometheus metrics |
| GET | `/api/status` | yes | JSON snapshot, polled every 3s |
| GET | `/api/scan` | yes | visible APs for the setup form |
| POST | `/api/wifi` | yes | store credentials, reconnect |
| POST | `/api/ups/reset` | yes | power-cycle the UPS USB interface |
| POST | `/api/cmd` | yes | `{cmd, arg}`: run a UPS command |
| POST | `/api/ota/check` | yes | ask GitHub what the latest release is |
| POST | `/api/ota/install` | yes | download and write it |
| POST | `/api/ota/upload` | yes | body: an application image (the release `.bin`, not `-full`), sent as raw bytes; same checks as a download |
| POST | `/api/ota/auto` | yes | `{enabled}`: permit the twelve-hourly check; or `{rc}`: run release candidates, installed automatically |
| GET | `/api/ota/notes` | yes | the offered release's notes |
| POST | `/api/battery` | yes | `{fitted, years, due}`, each optional: fitted date (kept by the board only for a UPS that has none), replace every N years, or a fixed replace-by date; `""` clears a date |
| POST | `/api/reboot` | yes | restart the board |
| POST | `/api/auth/login` | no | `{user, pass}` → `{token}` |
| POST | `/api/auth/logout` | no | forget this browser's token |
| POST | `/api/auth/set` | yes, except the first time | `{user, pass}` creates or changes the login |
| GET | `/api/snmp` | yes | SNMP settings and counters; never the community |
| POST | `/api/snmp` | yes | `{agent, traps, community, trap_host, trap_port, location, contact}`, every field optional; an empty community keeps the saved one |
| POST | `/api/snmp/test` | yes | send a warmStart trap to the saved receiver |
| GET | `/api/outputs` | yes | each output's settings and state, and the log of recent changes |
| POST | `/api/outputs` | yes | settings: `{mqtt_control, outputs: [{n, mode, name, active_low, restore, pulse_ms}]}`, every field optional; or an action: `{n, on}` for a Switch, `{n, press: true}` for a Button |
| GET | `/api/mqtt` | yes | MQTT settings and connection state; never the password |
| POST | `/api/mqtt` | yes | `{enabled, discovery, host, port, user, pass, clear_pass}`, every field optional; an empty password keeps the saved one, unless the user name is empty too |
| GET, POST | `/api/names` | yes | the board's name and the UPS's name |
| GET, POST | `/api/network` | yes | the fixed IPv4 address; GET also gives `ip6`, `ip6_routed`, `ip6_routed_active` and `ip6_addrs` (`{addr, scope}` each) |
| POST | `/api/ipv6` | yes | `{ip6: true}` for IPv4 + IPv6, `false` for IPv4 only (restarts); `{routed: true}` answers IPv6 clients from other networks (needs IPv6 on; no restart) |
| GET | `/api/vars` | yes | every NUT variable, as JSON |
| GET | `/api/descriptor` | yes | the UPS's report descriptor, byte for byte |
| GET | `/api/modbus` | yes | the last exchanges with an APC Smart-UPS over Modbus |
| GET | `/api/debug` | yes | uptime, reset reason, last crash, task stacks, network details, fleet tier (the Debug card behind `?debug`) |
| POST | `/api/fleet` | yes | `{enabled, stats}`: the check-in switches |
| POST | `/api/fleet/descriptor` | yes | send the UPS info to the developer |
| POST | `/api/tailscale` | yes | Rev B: `{enabled, key, forget}`, see `components/tailnet/README.md` |
| POST, GET | `/api/tls`, `/api/tls/ca` | yes | Rev B: `{require}` for HTTPS only, and the board's CA certificate |
| GET | `/api/history` | yes | Rev B: the readings history |
| GET, GET, POST | `/api/outages`, `/api/outages/samples`, `/api/outages/clear` | yes | Rev B: the outage log |

### The login

Setup creates a username and password (at least 8 characters). Until one
exists the board refuses every change except creating it, and the first host
to call `/api/auth/set` owns the board. The login cannot be turned off.

- Stored salted and hashed (4096 rounds of SHA-256).
- Five wrong passwords in a row from one address lock that address out for a
  minute, web and NUT together; 25 in a row from anywhere lock the board for a
  minute.
- A web login lasts until 12 hours idle, a restart, or a login change.
- Plain HTTP and NUT without `STARTTLS` are not encrypted.
- To clear a forgotten login, type `clear-login` on the serial console
  (115200) over the board's USB-C port. Only the login is removed.

### Limits

Receive timeouts are 2 s, request headers are capped at 2048 bytes, a request
body must arrive within 4 s, and a TLS handshake within 3 s. The page is served
by one task, so a client trickling bytes can hold port 80 for up to about an
hour, one connection at a time; NUT and the update check run on their own
tasks. NUT connections get 20 s to send a first command, and one address may
hold four (Synology DSM uses three at once). A fifth from that address is
held for up to 2 s until one of its four ends, then refused.

### Setup and recovery

With no stored credentials the board brings up an open SoftAP
`ups-esp32-XXXX` at 192.168.4.1, whose DNS answers every name with that address
so phones show the setup page. Credentials and the login cross that network
unencrypted. NUT and `/metrics` do not answer on the setup AP.

The browser installer can set the Wi-Fi over the USB-C cable instead, with
[Improv Wi-Fi](https://www.improv-wifi.com/serial/) on the serial console. The
login is then created the first time the board's page is opened.

A board that already has a network restarts 1.2 s after replying and tries the
new one with the old one still stored. The new one is stored once it gives an
address (with a fixed address, once the gateway answers from it). If that does
not happen within 30 seconds, or the password is refused, the board restarts
onto the old network and the Wi-Fi card says why.

Pressing BOOT five times within four seconds clears Wi-Fi, the login and the
settings in NVS namespace `upsa`, and restarts into setup. There is no
factory-reset route over the network. On a board whose BOOT pin cannot be read
while it runs (`BOARD_HAS_FACTORY_BTN 0`), `factory-reset` typed on the serial
console does the same.

A board on wired Ethernet (`UPSA_NET_ETHERNET`) has no setup access point: it
takes an address from DHCP and the login is created on the page.

## Prometheus metrics

`GET /metrics` is a Prometheus scrape target in the text exposition format,
rendered by `components/webui/metrics.c`. It needs no login.

UPS readings use nut_exporter's names: every NUT variable as
`network_ups_tools_<name, dots as underscores>` with a `ups` label, the status
as `network_ups_tools_ups_status{flag="OL"}` with each flag as 0 or 1 (OL, OB,
LB, RB, CHRG, DISCHRG, OVER), and `network_ups_tools_device_info` carrying
mfr, model, serial and USB IDs.

Board health is under `ups_esp32_`: `ups_attached`, `build_info`,
`uptime_seconds`, `crashes_total`, `heap_free_bytes`, `heap_min_free_bytes`,
`wifi_rssi_dbm`, `nut_clients`, `power_estimated_watts` (load times the UPS's
rating, only on a UPS that does not measure watts), and once a replace-by date is known,
`battery_replace_due` (1 once it has passed) and `battery_replace_days` (days to
it, negative when overdue).

```yaml
scrape_configs:
  - job_name: ups
    static_configs:
      - targets: ["ups-esp32-XXXX.local:80"]
```

## SNMP

`components/snmp` is an SNMP v2c agent on UDP 161 and a trap sender. Both are
off until turned on in the SNMP row under Advanced on the Board page, and both
need a community the owner sets (there is no default `public`). Read only: a
SET gets `notWritable` (`noSuchName` to v1). SNMPv1 GET and GETNEXT are
answered; SNMPv3 is not.

It answers the MIB-2 system group (`sysDescr` names the board and firmware,
`sysObjectID` is the UPS-MIB, `sysName` the hostname, `sysLocation` and
`sysContact` from the page) and the RFC 1628 UPS-MIB:

| Group | Objects |
|---|---|
| `upsIdent` | manufacturer, model, UPS firmware (`ups.firmware`), board firmware, name |
| `upsBattery` | status, seconds on battery, minutes remaining, charge, voltage, temperature |
| `upsInput` | line bads (transfers to battery since start-up), one input line: frequency, voltage, current |
| `upsOutput` | source, frequency, one output line: voltage, current, power, load |
| `upsAlarm` | alarms present, and the alarm table |
| `upsTest` | test id (only "no tests initiated"), spin lock, results summary and detail, start time, elapsed time |
| `upsConfig` | nominal input voltage and frequency, nominal output voltage and frequency, rated VA, rated power, low battery time, audible alarm, low and high transfer voltages |

Values come from the same snapshot as NUT. `upsOutputPower` is the measured
figure only. While the UPS cannot be read, readings are absent,
`upsBatteryStatus` is `unknown`, and the last alarms stay in the table
alongside `upsAlarmCommunicationsLost`. `upsEstimatedMinutesRemaining` is at
least 1.

| `ups.status` / reading | Alarm (`upsWellKnownAlarms`) |
|---|---|
| `OB` | `upsAlarmOnBattery` (2) |
| `LB` | `upsAlarmLowBattery` (3) |
| `RB` | `upsAlarmBatteryBad` (1) |
| `OVER` | `upsAlarmOutputOverload` (8) |
| `BYPASS` | `upsAlarmOnBypass` (9) |
| `OFF` | `upsAlarmUpsOutputOff` (14) |
| `CAL`, or a test running | `upsAlarmTestInProgress` (24) |
| last test failed | `upsAlarmDiagnosticTestFailed` (19) |
| cannot read the UPS | `upsAlarmCommunicationsLost` (20), after a 90 s start-up grace |
| `ups.alarm` "Temperature too high!" | `upsAlarmTempBad` (5) |
| `ups.alarm` "Battery charger fail!" | `upsAlarmChargerFailed` (13) |
| `ups.alarm` "Fan failure!" | `upsAlarmFanFailure` (16) |
| `ups.alarm` "Internal UPS fault!" | `upsAlarmGeneralFault` (18) |
| `ups.alarm` "Awaiting power!" | `upsAlarmAwaitingPower` (21) |
| `ups.alarm` "Shutdown imminent!" | `upsAlarmShutdownImminent` (23) |
| `ups.alarm` "Battery voltage too low!" or "too high!" | `upsAlarmBatteryBad` (1) |
| battery depleted | `upsAlarmDepletedBattery` (4), and `upsBatteryStatus` `batteryDepleted` |

An alarm's row index is its well-known number.

Traps are SNMPv2-Trap PDUs to one IPv4 receiver (port 162 unless changed),
with `sysUpTime.0` and `snmpTrapOID.0` first:

| Trap | When | Objects |
|---|---|---|
| `coldStart` | once after start-up, if traps were on then | `sysName.0` |
| `upsTrapOnBattery` (`.33.2.1`) | on battery, then every minute until it is not | minutes remaining, seconds on battery, low battery time |
| `upsTrapTestCompleted` (`.33.2.2`) | a self-test finished | test id, spin lock, results summary, detail, start time, elapsed time |
| `upsTrapAlarmEntryAdded` (`.33.2.3`) | any alarm above appears, except on battery and test in progress | `upsAlarmId`, `upsAlarmDescr` |
| `upsTrapAlarmEntryRemoved` (`.33.2.4`) | any alarm above clears, including on battery, except test in progress | `upsAlarmId`, `upsAlarmDescr` |
| `warmStart` | the page's *Send a test trap* | `sysName.0` |

Objects the UPS does not report are left out of a trap. No trap for one alarm
goes out within five seconds of the last; a change held back is sent once it
may be. A newly set receiver is told the standing alarms. Traps are not sent
while the board is off its network.

Nothing is answered or sent on the setup AP or before the board has an
address. Answers are limited to 20 a second (bursts of 40). A wrong community
gets no answer and is counted. A GETBULK answer is capped at one 1400-byte
datagram.

```sh
snmpwalk -v2c -c <community> ups-esp32-XXXX.local 1.3.6.1.2.1.33
snmptrapd -f -Lo     # with "authCommunity log <community>" in snmptrapd.conf
```

## Outputs

`components/outputs` drives the expansion header's four GPIOs (J5 pins 4 to 7,
GPIO10 to GPIO13), set up in the Outputs row under Advanced on the Board page:

| Kind | What it does |
|---|---|
| Off | not driven: the pin floats, as at power-up. The default. |
| Switch | stays on or off until changed. Optionally comes back on after a restart if it was on. |
| Button | on for a set time (0.1 to 10 seconds, 0.5 by default), then off, like pressing a wall button. |

- Each can be active low. They are operated from the Controls page, from
  `/api/outputs`, and over MQTT if allowed. Never from NUT, SNMP or the
  check-in.
- Driven pins are held through a software restart (`gpio_hold_en`). A Button
  is off after any restart; a Switch comes back off unless set to restore. At
  power-up the pins float for a few hundred milliseconds.
- An output changes at most twice a second. A Button cannot be pressed again
  mid-press. Changing kind or polarity turns it off. The last 50 changes and
  refusals are listed under Controls.
- The pins are 3.3 V logic and drive only a few milliamps. Use a relay module
  powered from J5 pin 2 (5 V, about 70 to 90 mA per relay) and J5 pin 3 (GND).
- Dev boards have no outputs.

## MQTT

`components/mqttlink` publishes readings and outputs to an MQTT broker with
Home Assistant discovery. It is off until turned on under Advanced on the Board
page (host name or IPv4 address, port 1883 by default, optional user name and
password). Plain MQTT only. Topics, under `myupspal/<host name>/`:

| Topic | |
|---|---|
| `status` | `online`, or `offline` (the will, sent by the broker if the board drops off) |
| `ups` | the readings as JSON, every 30 seconds and at once when the UPS's status changes: `status` (NUT's `ups.status`), `on_battery`, `low_battery`, `charge`, `runtime`, `load`, `power`, `input_voltage`, `output_voltage`, `battery_voltage`, `power_estimated`, `model`. A reading the UPS does not give is `null`, and with no UPS answering so are `status`, `on_battery` and `low_battery`. |
| `output/<n>` | `ON` or `OFF`, n = 1 to 4 |
| `output/<n>/set` | `ON` or `OFF` switches a Switch |
| `output/<n>/press` | `PRESS` presses a Button |

The `set` and `press` topics are obeyed only when "MQTT may operate the
outputs" is ticked (off by default). Retained commands are ignored.

### Home Assistant discovery

Discovery messages go under `homeassistant/`, retained, after every
connection, when Home Assistant publishes its `homeassistant/status` birth
message, and when an output's settings change. Each output is a `switch`, a
`button`, or a read-only `binary_sensor`. Unticking discovery, or turning MQTT
off while connected, removes the board's entities. A client that cannot start
is retried every 30 seconds.

```sh
mosquitto_sub -h <broker> -v -t 'myupspal/#'
mosquitto_pub -h <broker> -t myupspal/ups-esp32-xxxx/output/1/set -m ON
```

## Network names

`netmgr` advertises `ups-esp32-XXXX.local` over mDNS (the `XXXX` from the
last two bytes of the AP MAC), sends the same name as the DHCP hostname, and
advertises `_http._tcp` on 80 and `_nut._tcp` on 3493. The Names row
(`/api/names`) replaces that name for mDNS, DHCP, the HTTPS certificate,
SNMP's `sysName` and Tailscale, and names the UPS for NUT and the `ups` label
on `/metrics`. The default name still answers after a rename.

Wi-Fi reconnects indefinitely with backoff capped at 30s. Radio power save is
off.

## Status indication

| State | STATUS (yellow) | FAULT (red) | OLED text |
|---|---|---|---|
| Booting | solid | off | `STATUS BOOTING` |
| Provisioning AP up | fast blink | off | `STATUS SETUP` |
| Connecting or retrying | slow blink | off | `STATUS CONNECTING` |
| Online, UPS present | solid | off | `STATUS OK` |
| Online, no UPS | solid | slow blink | `STATUS NO UPS`, reversed |
| VBUS fault | off | solid | `STATUS VBUS FAULT`, reversed |

### Optional OLED

Enabled by `CONFIG_UPSA_HAVE_OLED` on boards whose header takes a standard
module (`UPSA_BOARD_OLED_OK`): Rev B, and the `reva-oled` target for Rev A
with a VCC, GND, SCL, SDA module. Plain Rev A firmware never drives a display.
SSD1306 at I2C address 0x3C (some modules are 0x3D). An absent panel is logged
and ignored.

Two pages alternate every 5 seconds. With a UPS attached and Wi-Fi connected,
the first is in double-size text, to be read from a few steps away:

| Line | Shows |
|---|---|
| Top, small | What the UPS is doing: `ON LINE`, `ON LINE  CHARGING`, `ON BATTERY`, `ON BATTERY  LOW`, `OVERLOAD`, `REPLACE BATTERY`, `LOW BATTERY`. Everything but on line is reversed. A VBUS fault takes this line, reversed, and takes turns with the UPS's own alarm if there are both |
| 1 | `BATT 97%` |
| 2 | `RUN 45 MIN` |
| 3 | Watts and load, `61W  9%`; `~54W  9%` when the watts are worked out from the load; `LOAD 9%` with no watts to show. A line with no room for the `%` leaves it out: `~1500W 100` |

The second page is small text with the detail:

| Row | Shows |
|---|---|
| 0 | UPS model, or `MY UPS PAL` with none attached |
| 1 | What the UPS is doing, or `UPS NOT FOUND` |
| 2 | The LED state, reversed when the red LED is lit |
| 3 | Battery, input and output voltage, `26.7V IN 120 OUT 121` |
| 4 | NUT clients and Wi-Fi signal, `NUT 2 CLIENTS -55DBM` |
| 5 | NUT status words, `FLAGS OL CHRG` |
| 6 | IP address |
| 7 | `FW <version>`, or `UPDATE <tag>` when one is available |

During setup, while Wi-Fi is connecting, or with no UPS attached, the first page
is small text too: rows 0-2 as above, then the readings, the IP address or the
setup AP's address, and the NUT clients.

After 5 minutes with no change of state the screen dims, and every 2 minutes
the text shifts one pixel (0-3 pixel cycle). A change of state restores full
brightness; nothing dims while an alarm shows. A BOOT press wakes a dimmed
screen or flips the page.

To have the first page in small text all the time, choose **small text** (Board
page, Settings, Screen). It shows the rows of the setup page above, with the
IP address, and the second page stays as it is. Large is the default. The
setting takes effect at once and is kept across restarts and updates
(`POST /api/oled {"small": true}`).

For a board mounted the other way up, **Rotate the screen 180°** (Board page,
Settings, Screen) turns the image. The panel does the turning, so the layout
is unchanged; the setting takes effect at once and is kept across restarts
(`POST /api/oled {"rot180": true}`).

## Flash layout

| Board | Table | Layout |
|---|---|---|
| Rev A (N4) | `partitions.csv` | 4MB, two 1.94MB app slots |
| Rev B (N16R8) | `partitions-revb.csv` | 16MB, two 3MB app slots, and `outagelog` (9.9MB from 0x620000) |

## Firmware update

Images come from this repository's GitHub releases. The board checks every
12 h unless the owner turns the check off; it never installs on its own. The
asset is `ups-adaptor-<target>.bin`, where target is `BOARD_OTA_TARGET`.

- The image's app descriptor project name (`ups-adaptor-reva`,
  `ups-adaptor-revb`, and so on) must match the running board's before
  anything is written. A refused tag is remembered until restart or an
  explicit check.
- A new image boots on trial and rolls back unless it reaches five minutes of
  uptime and serves three HTTP requests.
- Release images are signed (RSA-3072, ESP-IDF signed app verification
  without hardware secure boot, `firmware/sdkconfig.defaults.signed`).
  `esp_ota_end()` accepts an update only if it carries the same key as the
  running image and the signature verifies; otherwise
  `ESP_ERR_OTA_VALIDATE_FAILED` and the board keeps running. Nothing is
  burned into eFuses, so any image can still be written over USB. Builds
  without the overlay accept updates by name alone.

The update channels, the fleet check-in and what each sends are described in
`docs/updates.md` and `docs/privacy.md`. The check-in can be turned off on the
page (`/api/fleet`).

## Prior art

GPL-3.0. Code or protocol detail taken from other ESP32 NUT server projects is
attributed in the file header. NUT's `usbhid-ups` and `cps-hid` subdriver
(GPL-2.0-or-later) are the reference for HID interpretation.
