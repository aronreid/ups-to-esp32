# Changelog

What changed in each release, newest first. Changes that are not yet in a
release are listed under Unreleased.

## Unreleased

- Dev boards: the firmware can be built for the Waveshare ESP32-P4-ETH and ESP32-P4-POE-ETH, on wired Ethernet with optional PoE. Build from source only, like the ESP32-S3 dev boards; see `docs/dev-board.md`.
- Serial UPS (experimental, off by default): the board can read a UPS that has only an RS-232 serial port, through a USB-to-serial adapter in its UPS port. Turn it on under **Serial UPS** in Advanced on the Board page. It speaks CyberPower's text protocol and the Smart signalling of older APC Smart-UPS, Matrix-UPS and Back-UPS Pro, and finds out by itself which one is there. It only reads the UPS and sends it no commands. Adapters with Prolific PL2303, FTDI, Silicon Labs CP210x and WCH CH340 chips are recognised, and the page says what the adapter is doing: turned off, no UPS answering, not supported. It has not been confirmed with a UPS yet, so reports are welcome. **For an APC, use APC's own serial cable** (940-0024C or the same wiring): an ordinary one can switch the UPS off. Newer APC Smart-UPS (SMT, SMX) use another protocol on their serial port; connect those by USB. With the switch off nothing changes, and a UPS on USB works the same either way.
- Page: Power now shows watts on a UPS that does not measure them, worked out from its load and its rating. Such a figure is marked `~` and "estimated". A UPS that measures watts is shown as before.
- NUT: `ups.realpower` is now sent for a UPS that does not measure watts, worked out from its load and its rating, so Home Assistant can show power without a template. The sensor is disabled in Home Assistant until you enable it; if the board is already set up there, reload its NUT integration first so the sensor is listed. To send measured watts only, untick it under **NUT** in Advanced on the Board page.
- Prometheus: `ups_esp32_power_estimated_watts` carries the same estimate. `network_ups_tools_ups_realpower` stays measured only.
- Page: every password field, the login's included, has a **Show** button inside its box, so a password can be checked while it is typed. It is hidden again when you save.
- Page: **Add to Home Assistant** on the Board page opens Home Assistant's NUT setup, with the host and port to enter beside it.
- Screen: battery, runtime, watts and load are now in text twice the size. The IP address, voltages, NUT clients and Wi-Fi signal are on the second page, which alternates with it every 5 seconds. An alarm is still shown reversed on both. To go back to small text on the first page, choose it under **Screen** on the Board page.
- Eaton and MGE units are named as NUT names them. An Eaton 5S reports itself over USB as "Ellipse PRO" and was shown under that name; it is now "Eaton 5S1600" (or 5S1200, 5S1500), and other Eaton and MGE models show their size after the range, such as "Ellipse ECO 1600" or "Eaton 3S 700". The name comes from a second string the UPS carries and NUT's own model table. For the series where NUT reads it (5P, 5PX, 5SC, 5S, 9E, 9SX, 9PX, Evolution, Pulsar M), the board now also reports the battery voltage. `ups.model` changes on these units, so Home Assistant may show the UPS as a new device once after the update. (GitHub #34)
- Wi-Fi straight from the browser installer: after installing over USB from the /flash page, the installer offers to connect the board to your Wi-Fi, lists the networks it can see, and opens the board's page once it has joined. There is no setup network to join first. A board already on Wi-Fi shows as connected, with a link to its page, and the installer's Change Wi-Fi option moves it to another network. This uses Improv Wi-Fi over the USB-C serial port, so it needs the cable and works with any Improv tool.
- Moving a board to another Wi-Fi network, from its page or the browser installer, no longer loses it if the new network does not work. The board keeps the old network stored, tries the new one, and saves it only once it has an address. With a wrong password, or a network out of range, it is back on the old network in about a minute and the Wi-Fi card says why. Before, the new details were saved first, and a mistake left the board unreachable for half an hour.
- Memory: the board uses less of its RAM and the update image is about 40 KB smaller, with no feature removed. A Rev B with Tailscale on keeps more of its fast internal RAM free, and one with Tailscale off no longer sets memory aside for it.
- Settings: when the board's storage is full, a Wi-Fi network, fixed address, name or Tailscale key that could not be stored is now reported as not saved. It said it had saved, and could keep a new network's name with the old one's password.
- HTTPS (Rev B): a brief shortage of memory at start can no longer make the board replace its own certificate authority, which browsers told to trust the old one would then refuse. It keeps the one it has and tries again.
- The crash counter counts every crash. One was missed when nobody opened the page or read `/metrics` before the next restart.
- Tailscale (Rev B): a machine whose Tailscale address changes can reach the board at once, without waiting for the connection to be rebuilt.
- Diagnostic log (boards running release candidates): a log that could not be sent is sent at the next check-in, not a day later.

## v0.20.10 -- 2026-12-24

- NUT: `LIST CLIENT` now lists the address of each client that is logged in. It was always an empty list. Thanks to platima for the fix (#32).
- Page: **Keep this version** now looks greyed out for the first two minutes after an update, while it cannot be used yet. It looked ready, and pressing it did nothing. Thanks to platima for the fix (#33).

## v0.20.9 -- 2026-12-24

- USB: a rare restart in the USB driver no longer happens. When a finished transfer from the UPS did not read back the way the driver expects, the driver stopped the board (an assert in its interrupt handler), most often seen during an update. The board now drops that one transfer, asks for the next report as usual, and records what it read, and a board running release candidates sends its log so the cause can be found.
- UPS support updated to Network UPS Tools as of 20 December 2026: Fenice Power BK 1000 (3876:ffff) gets its own table. A UPS that no table claims now also reads `battery.charge.low` and `battery.capacity.full` when it reports them.
- NUT: with several machines on one UPS, a primary `upsmon` now waits for the others to log out before it shuts down. The board always answered `GET NUMLOGINS` with 1, so the primary never waited. It also takes `FSD`, the primary's order to shut down now, which it refused as unknown. `FSD` needs the board's login, the same one in `upsmon.conf`, and it ends by itself once the UPS is back on mains.
- Diagnostic log (boards running release candidates): it now says why the board last restarted, and after a crash it is sent before an automatic update can restart the board and lose it.

## v0.20.8 -- 2026-12-19

- Check-in: the board now also tells the project which optional features are switched on (a login, a fixed address, IPv6, SNMP and its traps, MQTT and Home Assistant discovery, the outputs, Tailscale, Require HTTPS, a rotated screen, a board or UPS name of your own), so the project can see what is used. Each is sent as on or off only, never the setting itself: no name, address, username, password or key. It is part of the check-in, so turning "check in" off stops it. The Check-in card's "what is sent" and `docs/privacy.md` list it.
- Page: the Board section is shorter. Everyday settings come first (Wi-Fi, Names, Firmware, Login, Screen, and a Help group with the support file). Fixed address, MQTT, SNMP, Outputs, Tailscale, HTTPS and Debug sit in one Advanced group that starts closed, and its row names what is switched on inside, for example "MQTT and Tailscale on". A status bar row or an address ending in a card's name, such as `#mqtt-card`, opens the group and the card. Address is now two cards, Fixed address and IPv6, each showing its state before it is opened. The fixed address is set in one place: the Wi-Fi card offers it only during first setup and points to Advanced afterwards, so a board that moves to another network joins with an automatic address. During first setup the fixed-address option was hidden by a styling mistake and is shown again. Each card now says what it is for in a sentence or two, with the rest behind a "more" link; the warnings about SNMP's community, IPv6 from other networks and outputs over MQTT stay in view. The NUT details card is titled "Home Assistant or a NAS" and the expansion header card "Outputs". "Not reading right?" moved from Power to the Help group, and Power links to it. A wrong-firmware or weak Wi-Fi problem is now said once, in the status bar, and no longer repeated in the Overview bubble. The Outputs card under Controls and the Outputs settings link to each other. In dark mode the red "Cut the outlets" button has dark text, which is readable on its fill. No setting changed what it does.
- Page: when the board has the wrong firmware and weak Wi-Fi at once, the status bar names the wrong firmware first. The Screen row says "normal" when the screen is not rotated, where it said nothing. The "Battery replacement due" line now links straight to the fitted date box under Controls.
- APC Back-UPS BX...MI (for example BX1600MI, BX2200MI): the board now leaves a millisecond between the UPS's own status report and its next request, as NUT does. These units ignore a request sent less than about half a millisecond after one of their reports, which could leave the UPS reading as gone quiet until the board recovered the link.
- NUT: Synology DSM showed "Cannot connect to the network UPS server" when set up with the board, though the board counted it as a connected client and DSM's monitoring did connect. DSM keeps one connection open and its UPS settings page opens up to two more at once, one per reading; the board allowed two connections from one address and closed the third without an answer. One address may now hold four, and a connection beyond that waits up to two seconds for one from the same address to end instead of being closed, so DSM and Home Assistant running on the same NAS both connect. Rev A now serves five NUT clients at once instead of three. Rev B still serves six. Thanks to ryanalden for the fix (#29).
- Eaton 3S Gen2 (0463:ffff): the page no longer says "No UPS" with this unit attached. It takes more than two seconds to send its report descriptor, and the board gave up after one. The board now waits up to 15 seconds for that one request (NUT waits 5).
- UGREEN US2000 and US3000 (2b89:ffff): on mains the board no longer shows a runtime of about 18 hours (65535 seconds, which these units send for "unknown"); a runtime is shown while on battery, when the unit estimates one. A US3000 on mains no longer reads "OL DISCHRG": its discharging flag now counts only while on battery, as NUT reads it.

## v0.20.7 -- 2026-12-17

- Screen: boards with a screen can turn it 180 degrees, for a board mounted the other way up (Board page, Settings, Screen). The screen turns as soon as the box is ticked, and stays turned after a restart (#28).
- Memory: Rev A keeps about 25 KB more RAM free, its lowest point (during an update check or a check-in) is about 60 KB higher, and its update image is 40 KB smaller. Rev B keeps about 5 KB more RAM free, with a higher lowest point and a 38 KB smaller image. The update check and the diagnostic log are read and sent as they stream instead of being held whole, the UPS's parsed report map keeps only the fields that UPS has, several reply buffers share one block, and task stacks are sized from measurement. Wi-Fi keeps fewer idle receive buffers, and TLS and Wi-Fi features no server the board talks to uses are left out of the build (old elliptic curves, RSA key exchange, renegotiation, WPA3-Enterprise and OWE, MQTT over TLS or WebSockets). WPA3-Personal, HTTPS and NUT over TLS on Rev B are unchanged.
- NUT: a login from a NUT client built from current NUT source (`upsmon`, `upscmd`; the change will be in NUT's next release) now works when the password or user name contains `#`, `\` or `"`. Those clients send such a value without quotes, escaped, and the board did not read the escapes.
- CyberPower (0764:0501): the board now leaves at least 100 microseconds between the UPS's answer and its next request, as NUT does. Some of these units refuse a request sent too soon, and after several refusals stop answering until they are reset.
- UPS support updated to Network UPS Tools as of December 2026: more readings on some Liebert/PowerWalker units (power, real power and its rating) and on units no maker table claims (device name, model and serial, design capacity), and Vertiv, Microdowell and UGREEN units each get their own table instead of a neighbour's.
- Vertiv Liebert GXT5: runtime is now in seconds (the UPS sends minutes, so it read 36 s instead of 36 minutes), battery and line voltages read in volts instead of a hundredth of that, and the temperature it sends when it has no sensor is no longer shown.
- APC: the firmware version an APC puts on the end of its model name ("Back-UPS ES 650G1 FW:906.W1 .D") is now published as `ups.firmware`, and `ups.model` is the model alone, as NUT does. Longer APC names were cut short before.
- GoldenMate LiFePO4 battery packs: the pack's "good" and "shutdown imminent" flags are now read, so a pack about to shut down shows low battery and a pack that is off shows OFF, as NUT reads them.
- Updates: the **offer release candidates** switch on the Board page is now **run release candidates**, and a board with it on installs each newer version by itself and restarts into it, the full release that follows a candidate included. A new version still runs on trial and the board goes back to the previous one by itself if it fails. Before, the candidate was only offered and waited for Install. A board with the switch off is unchanged and never installs by itself. With **check daily** off the board does not look for new versions, so nothing is installed.
- UPS link: before the board pauses UPS traffic to write its own storage (an update, the history and outage logs), a request the UPS has not answered is now cancelled and taken back first, so nothing is in flight while it writes. A UPS that leaves requests unanswered could make the board restart while an update downloaded.
- Wi-Fi: on a network with several access points under one name (a mesh, or roaming access points), the board now joins the one with the strongest signal. Before, it joined the first one it found, often a distant one, and stayed there while the link held. Joining takes about two seconds longer. Thanks to brusarp for the fix (#27).
- Crash reports: if an update crashes while it is on trial and the board goes back to the previous version, the crash is still reported. From this version on, the crash records stay where earlier versions look for them, and a board that restarts after a crash with no readable record now says so instead of showing an older crash as the last one.
- USB: a rare fault in the USB driver, where a finished transfer's record lost its pointer to the transfer while the driver read it, no longer restarts the board. The driver now reads that pointer once and keeps its own copy; if the record changes underneath it and the copy is still that transfer, the record is put back and the board carries on. Each time, the Debug card counts it, the board logs the USB driver's recent events, and a board running release candidates sends its log, so the cause can be found. The diagnostics also count interrupt reports that took more than one USB packet.
- Crash reports: after a crash in the USB stack, the next boot logs the stack's last 48 events, and a board that sends diagnostic logs includes them, so a rare USB crash can be traced from one report.

## v0.20.6 -- 2026-12-02

- Every reply from the board's web server, the API's included, now tells the browser not to guess its type (`X-Content-Type-Options: nosniff`) and not to send the board's address on to other sites (`Referrer-Policy: no-referrer`). Before, only the page itself had these protections.
- NUT: a command or setting change sent without the login is now refused for the missing login whatever UPS, command or setting it names. Before, a made-up name was answered "not supported" first, which security scanners misread as the login not being checked. Nothing could be changed without the login either way.
- Release candidates send diagnostic logs: a board set to offer release candidates now sends its recent log lines, with passwords and keys removed, to the project after a crash, when the UPS still fails to connect over USB 30 seconds after a failed try, once a day and when asked, so bugs in a test version can be fixed without copying logs by hand. The checkbox says so, the Debug card shows whether logs are sent and when the last one went, and `docs/privacy.md` lists what is in them. Boards on full releases send nothing new.
- A UPS that fails USB setup no longer looks unplugged. The board now records each USB connection and, when setup fails, which step failed and why, in the UPS link log of the Debug card and the support file.
- A crash in the USB stack now records the state of the USB transfer that caused it, so the crash report says more than where it happened.
- Minuteman UPSes with USB ID 05dd:a0a0 (Entrust ETR1500LCD, PRO1500RT2U) now show their input, output and battery voltages, frequencies and output current. They read 0.0 V before.
- A UPS that labels an on/off status flag with a unit (seen on a Legrand) no longer reads as on battery while on mains.
- Security fixes: the firmware is now built with ESP-IDF 5.5.6, which carries Espressif's fixes to TLS (mbedTLS 3.6.7), the network stack, Wi-Fi (WPA3) joining, DHCP and the certificate check behind updates.
- Security fixes in the network stack: a crafted TCP connection could make the board restart, and with IPv6 on, a crafted IPv6 message could stop the board's networking until it restarted. Malformed TCP options and an out-of-window handshake are also handled safely.
- Security fixes: the board no longer trusts the four eMudhra emSign root certificates, which web browsers have stopped trusting, for its HTTPS connections (updates, the check-in and Tailscale). The servers the board uses do not rely on them.
- Tailscale (Rev B): security fixes from the upstream Tailscale client the board uses. A device on the tailnet could make the board restart by giving it a tailnet address as its own network address; such addresses are now refused. Someone who could watch the board's Tailscale traffic could also redirect it with a forged or replayed packet; that is fixed, and a tailnet device that acts as an exit node can no longer send traffic in the name of another device. A direct connection to another device is now only used once that device has answered from that exact address. A malformed reply while connecting to the Tailscale control server can no longer make the board restart, and a stalled connection to it is given up on after a minute or so instead of hours. When a tailnet device gets a new key, the board stops accepting its old one at once.
- Tailscale (Rev B): the board now follows your tailnet's access controls. A device the tailnet policy does not allow to reach the board can no longer open a connection to it over Tailscale (the NUT server, the web page or anything else), the same as on a computer running Tailscale. The default policy, which allows every device, works as before.
- Status bar: a bar pinned to the top of every section of the board's page shows, at a glance, whether the UPS is on mains, its battery charge, whether the UPS is answering over USB, the Wi-Fi signal, whether the firmware is up to date, and Tailscale when it is turned on. Each item is green when fine; one worth a look gets a yellow "!" and a problem a red "x", and the worst is said in words under the bar. Tap the bar for each item explained, problems first, with a link to where to fix it, and how many NUT clients are reading the board. The bar dims when the page loses contact with the board.
- Overview: the weak Wi-Fi line now says that anything reading the board (Home Assistant, a NAS, upsmon or another NUT client) may lose its connection, not only Home Assistant and NUT.
- Fixed: a Rev B board could restart, repeatedly, when a NUT client listed a UPS's variables before the board had loaded that UPS's battery dates, for example straight after the board started or a UPS was plugged in.

- Self-test: after Run self-test, the Controls card no longer shows the UPS's stored result from an earlier test as this test's. It says "starting…" until the UPS is seen running the test or reports a new result, and after a minute with no sign of one it says it could not confirm the test ran. A command the UPS refuses is no longer followed by "starting…". The board also no longer power-cycles its USB link to the UPS the moment a test starts, which may have stopped some UPSes (reported on a Tripp Lite SMART1500LCDT) from running the test at all. It now waits at least 15 seconds, and until the UPS is back on mains with its status settled.

- Updates: while new firmware is on trial, the Board page now says how long is left and offers **Keep this version**, available two minutes after it starts, to make it permanent at once. A restart during the trial goes back to the previous version, so a setting that restarts the board (a new address, IPv6, the board's names, another Wi-Fi network) first asks to keep the new version, and keeps it only if the setting is accepted. Once kept, the firmware no longer goes back by itself.

- Board page: a new **Download support file** button, on every board, saves the board's firmware, memory, restart and crash details and how its link to the UPS has been doing, as one file to attach to a problem report. It has no passwords and leaves out the Wi-Fi network's name. Before, these details were only on a Debug card that most owners could not see.

- Overview: a weak Wi-Fi signal (-80 dBm or weaker, held for a few seconds) is now said on the overview, with the signal strength. A weak signal makes readings drop out in Home Assistant or NUT, which can look like a problem with the UPS.

- UPS link: after the board reconnects to a UPS (when it went quiet and the board reset the link), a USB name or serial number the UPS failed to send this time is kept from the last connection, as long as it is the same UPS. Before, a missing serial or model changed what NUT clients saw, and Home Assistant could add the UPS again as a new device with the default name. A missing model could also change which readings the board asked the UPS for.

- IPv6: turning off Answer IPv6 from other networks, or removing the login, now also disconnects NUT clients from other networks that were already connected. Turning IPv6 off turns that switch off too, so it does not come back on by itself.

- Updates: with release candidates offered, an older release candidate published again after its full release is no longer offered, and when the newest release candidate has no image for this board, the board looks at the latest full release instead of failing the check. A scheduled check that finds the board offline tries again in a few minutes instead of waiting for the next one.

- MQTT: unticking Home Assistant discovery, or turning MQTT off, removes the board's entities from Home Assistant. A connection to the broker that could not start is tried again every 30 seconds.

- Outputs: a Button the board cannot time is refused and logged, instead of being left pressed.

- NUT: a login with a quote or backslash in it now works from clients that quote it. A variable whose line would be too long is left out whole instead of being cut.

- SNMP: a trap that fails to send is sent again. "On battery" traps no longer repeat while the UPS cannot be read.

- Board page: polling no longer stacks up on a slow connection, so the page stops flashing "lost contact". A login asked for by a button press is no longer lost, a value selected for copying stays selected, and setup no longer says "Nothing was saved" when the login was kept.

- HTTPS (Rev B): a certificate that failed to load is tried again without a restart.

- Display: a screen that stops answering is brought back without a restart, and a display fault at start-up no longer stops the board starting.

- UPS link: a USB request the UPS does not answer is now given up on after a few seconds, before the board power-cycles the UPS's USB link, instead of after 20 seconds. A reading the UPS ignores twice in a row is no longer requested until the UPS reconnects, and the Debug card says so. Fixed: a USB error at the moment the board stops a request could freeze the UPS link until the board restarted (GitHub #5).

- UPS commands: a command (for example load.off) that was reported as timed out is no longer carried out afterwards. A very long load.off delay can no longer reach the UPS as a negative number.

- UPS link: a UPS whose USB side is powered by the board, and that stays silent, is no longer power-cycled every 15 seconds for ever; the retries back off.

- Readings: battery.current now shows while the UPS is discharging. CyberPower: battery.voltage now appears even when the UPS reports no nominal battery voltage. Older Tripp Lite models: an output switched off, bypass and calibration now show in NUT's status instead of the UPS reading as stale. Megatec Q1 (beta): the model name is no longer missing its last character. APC Smart-UPS (Modbus): values the UPS marks as not available are left out instead of showing as 1023.98 V or 2047.97 A.

- Tailscale: the board now reports its Tailscale version, so the admin console can change the board's tailnet address (GitHub #8).

- Tailscale: when the board's node key expires, or the board is deleted from the tailnet, the page asks for a new auth key and the board registers again with it, without Forget key. The page warns two weeks before the node key expires. A refused auth key shows as "key refused", and a tailnet too large for the board as "tailnet too large", instead of "connecting" for ever; both are retried every few minutes instead of every few seconds.

- Tailscale: a device that has left the tailnet no longer gets connection attempts from the board every few seconds for ever. Fewer relay reconnects under load, and much less logging while the relay cannot be reached. Turning Tailscale off and on, or a rebuild while the internet is down, no longer loses memory each time.

## v0.20.5 -- 2026-11-21

- IPv6: a new switch, Answer IPv6 from other networks, lets devices on other subnets reach the board over IPv6, for networks split into VLANs. It is off by default, needs a login, and says plainly what it exposes if the router lets IPv6 in from the internet. The first login can now only be created from the board's own network, and wrong-password lockouts count a client from another network by its whole /64, so it cannot dodge them by changing address.
- Debug card: a new "UPS stuck requests" row lists the USB requests a UPS never answered, which report each one asked for, how many requests it had answered before, how close it came to the previous request and to the UPS's own reports, and whether it ever came back. It is kept apart from the UPS link log, so the recovery attempts that follow cannot push it out. This is for UPSes that stop answering a few minutes after they start.
- UPS link: a UPS that stops answering one USB request for good, while still sending its own status reports, no longer stays stale until it is unplugged. After 20 seconds the board gives up on that request and sends the next one, so readings resume, and the port power cycle and the reconnect that need the request out of the way can run again. The board's USB host stack carries a small patch to make this possible (`firmware/patches/`). If the USB stack cannot give the request back, the board restarts. The Debug card's link log and stuck-request list show each request the board gave up on.
- Updates: a new switch on the Board page, **offer release candidates**, lets an owner be offered test versions before a full release. They are signed like every release, nothing installs until Install is pressed, and turning the switch off goes back to full releases. The board tells the project's check-in that the switch is on, so release candidate testers can be seen.
- UPS link: fixed a restart inside the USB driver. A stray signal from the USB hardware, arriving when no transfer was running, could upset the driver's record of its transfers and restart the board, sometimes minutes after an update and sometimes after many hours. The board's USB host stack now ignores such a signal and counts it (a second small patch in `firmware/patches/`). After an error on the UPS's interrupt endpoint, the board also no longer clears the endpoint and listens again at once: for most UPSes it stops listening there until the UPS is reconnected and keeps reading by polling, as it did before v0.20.3, and for an APC Smart-UPS read over Modbus it waits a second or more before trying again. The Debug card's UPS link row shows the interrupt endpoint errors and the stray signals ignored.
- Outputs: the four free pins on the expansion header (J5 pins 4 to 7) can now be used as switches or buttons. Set each one up on the Board page under Outputs: give it a name, make it a Switch (stays on or off) or a Button (on for a moment, 0.1 to 10 seconds), and choose whether it is active low for relay modules that switch on with a low input. Operate them from the Controls page. A restart or an update never makes an output click, a Button is always off after one, and a Switch comes back on only if you ask it to. The pins are 3.3 V logic: use a relay module with its own transistor, powered from the header's 5 V pin. Rev A and Rev B.
- MQTT: the board can publish the UPS's readings and the Outputs to an MQTT broker, such as Home Assistant's Mosquitto add-on, with Home Assistant discovery, so the UPS and each output appear in Home Assistant by themselves. Turn it on under Connect on the Board page. Operating the outputs over MQTT is a separate setting, off by default, because anyone who can publish to the broker could then switch them. NUT is unchanged and is still what a NAS or upsmon should use.
- UPS link: a UPS that does not come back after the board power-cycles its USB port is no longer left as "not detected" until someone restarts the board. A UPS normally reconnects a second or two after that power cycle. If it has not within 30 seconds, the board restarts itself, which brings the USB port up from scratch. Before, an empty port after the board's own power cycle was treated like a UPS that had been unplugged, and nothing tried again.
- UPS link: when the board gives up on a USB request and the cancelled request is slow to be collected, for example during an update, the board no longer restarts as if the USB stack were stuck. A restart for a USB request that cannot be cancelled now counts toward the protection that stops a UPS restarting the board over and over.
- APC Smart-UPS (Modbus): an error on the interrupt endpoint followed within seconds by a recovery or an update no longer leaves the UPS without its voltage, load and other Modbus readings until it is plugged in again.
- MQTT: a command left on the broker with the retain flag is no longer run again each time the board reconnects. The broker hands a retained message to the board at every reconnect, so one retained ON or PRESS switched the output again after every restart, update, Wi-Fi drop or broker restart. The board now ignores a command the broker marks as retained.
- MQTT: with no UPS answering, On battery and Low battery are sent as unknown. They were sent as off, which reads as "mains is fine" to a Home Assistant automation.
- MQTT: switching or pressing an output no longer sends every Home Assistant discovery message again ahead of the new state. Discovery is sent again only when an output's settings change.
- MQTT: saving with the user name and password both empty forgets the saved password, for a broker with no login. The page had no way to clear it.
- Outputs: a Switch that is not set to come back after a restart no longer writes to flash each time it changes.
- Updates: the **check daily** and **offer release candidates** switches now also show on the "Firmware update available" card. With a release candidate on offer the switches were hidden, so it could not be turned away from the page. Turning the release candidates switch on or off no longer reports "failed" when it was in fact saved.
- IPv6, with Answer IPv6 from other networks on: NUT clients from other networks now share one wrong-password count, so a sender with many subnets cannot keep guessing the login through NUT. NUT's limit of two connections per client now counts each address on another network on its own, so three devices on one other subnet are no longer refused as one.

## v0.20.4 -- 2026-11-15

- Firmware for the wrong board is now reported. A board installed over USB with firmware built for another board (Rev A firmware on a Rev B) says so in red on its page, names the right firmware to install from myupspal.com/flash, and adds "Wrong firmware for this board!" to NUT's `ups.alarm`. Before, it ran on the wrong pins with no sign of why.
- Battery replacement reminder. Under Controls, the battery's fitted date can be set for every UPS: a UPS that stores one keeps it as before, and for any other UPS the board keeps it. Replace battery sets when it is due, every few years from the fitted date (three unless changed) or on a fixed date. From then on the page says so on the overview and under Power, and NUT reports `ups.alarm` "Battery replacement due!", so Home Assistant and other monitors can alert on it. NUT also gets `battery.date` and `battery.date.maintenance`, and `/metrics` gets `ups_esp32_battery_replace_due` and `ups_esp32_battery_replace_days`.
## v0.20.3 -- 2026-11-15

- Updates: a board with no internet access can be updated from a file. On the page, Board, Firmware, **install from file** takes the release's `.bin` for the board. It needs the login, and the file gets the same checks as a download: it must be built for this board and, on a board running a release, signed with the project's key.
- Tailscale (Rev B): the board now keeps up to 64 other devices at a time, up from 16, and a tailnet larger than that no longer locks devices out. Up to 256 more are remembered, and one gets a place as soon as it contacts the board, taking it from a device that is offline or has been idle for 10 minutes. Devices in use are never moved out. Before, the first 16 devices the tailnet listed kept their places for good and the rest could never connect.
- IPv6: a device on another subnet that the board does not answer over IPv6 is now told so. The page replies with a short "Refused" message saying how to open the board instead, and NUT replies `ERR ACCESS-DENIED`. Both used to close the connection with no reply, which looked like the board had crashed.
- Tripp Lite UPSes now report battery voltage, input and output voltage, and input and output frequency (`battery.voltage`, `input.voltage`, `output.voltage`, `input.frequency`, `output.frequency`), with the same per-model corrections NUT applies. These were missing before.
- Tripp Lite UPSes that report real power without its scale (such as product ID 2012) now show `ups.realpower` in watts. It read close to 0 before.
- Enclosure (Rev B): `oled-module-match-letter.pdf` and `oled-module-match-a4.pdf` in `hardware/enclosure/revb/diagrams/` are a one-page, full-size sheet with all three OLED hole patterns drawn on the same header. Print it at 100%, hold the module over it, and the pattern whose circles sit in the module's holes names the cover to print.
- Rev B: the History note and the outage card no longer mention a "hub build" or "first UPS".
- Boards with a display: with no UPS attached the top line reads MY UPS PAL.
- Updates: pressing Install twice no longer downloads the update a second time over the copy that is waiting for its restart.
- If the update or check-in part of the firmware fails to start, opening the page no longer restarts the board.
- The page and HTTPS no longer stall while another device is slow to read from the board. A device that asked for the page, `/metrics` or a long list and then stopped reading could hold up every other request, on both HTTP and HTTPS, for several seconds at a time. Long replies (`/metrics`, the outage list, history, the Wi-Fi scan) are also sent in far fewer pieces, which makes them quicker over HTTPS.
- UPS link, three fixes for a UPS that stops answering over USB. A read that the UPS never answers and that cannot be cancelled is now kept track of until it ends: the board no longer closes the UPS or powers its USB port off with that read outstanding, which could crash the board or leave it showing "no UPS" until restarted. The board's power-cycle of the USB port can no longer trip a fault in the USB driver when the UPS drops off at the same moment. And a UPS that makes the board restart within minutes of every start, or crash while it is recovering the link, is now recognised: after a few such restarts the board stops polling that UPS, or stops power-cycling the port, so that it stays up and can still be updated.
- First setup: a new board opened by a name the router gave it (such as `ups-esp32-1a2b.lan`) no longer says it cannot be reached. The page now says the board does not answer to that name and to open it by its IP address or its `.local` name. Any other refusal from the board shows the board's reason instead of "lost contact".
- A board whose USB side failed to start no longer restarts itself a minute into every firmware update, which made it impossible to update.
- SNMP: the communication-lost alarm and its traps are no longer sent when the board briefly recovers its USB link to the UPS. The alarm is raised once the UPS has been out of contact for 45 seconds.
- Fixed address: the board no longer gives up its fixed address, until restarted, because the gateway missed one check. It checked on every reconnect and one failed check was final, so a board that came back while the router was still starting moved to a DHCP address and NUT clients pointed at the fixed one lost it. An address that has answered once is now kept for the session, and one that has not is checked for about two minutes before the board falls back to DHCP.
- Setup network: when the board has opened its setup network because it could not reach its Wi-Fi, a phone or laptop that joins that network by itself can no longer keep the board in setup indefinitely. Setup now closes at most 30 minutes after it opened, unless a join is in progress, and the board tries its saved network again.
- IPv6: each IPv6 client is now counted on its own. All of them were counted as one, so a single client retrying a wrong password locked the login for every IPv6 client, and a third NUT client over IPv6 was refused.
- Updates: a board that is only polled over SNMP or scraped at `/metrics`, with the check-in off, now confirms new firmware. It used to stay on trial, refuse further installs and go back to the previous version at its next restart, because only the page, a NUT client or the check-in counted as proof that the new firmware works. SNMP answers, `/metrics` and a successful update check now count too.
- Megatec Q1 (beta): the estimated battery charge no longer jumps to 100 % partway through a discharge. The board worked out afresh on every reading whether the UPS reports its battery voltage per cell or for the whole pack, and a sagging battery could change the answer. It now decides once per UPS.
- APC Smart-UPS read over Modbus: one USB error on the UPS's interrupt endpoint no longer stops the Modbus readings for good. The input and output voltage, load and power used to stay at their last values, shown as current, until the UPS was unplugged and plugged back in. The board now clears the error and keeps reading, and if it cannot, those readings are withdrawn instead of left standing. The same error no longer stops the board hearing a UPS's own change reports.
- Controls: a number box that is empty, not a whole number or out of range is no longer sent to the UPS as 0. Clearing "Warn below" and pressing Set used to write a low-battery warning of 0 %, and clearing "Seconds first" switched the outlets off with no delay. The page now asks for a whole number, and the board refuses a command that needs a number and arrives without one.
- Enclosure: the tray and cover now close with snap tabs, three on each long side, instead of small ridges on the lip, so the case stays shut and the tray no longer drops off. The tabs click into pockets inside the cover's wall and pull it tight; pull firmly or pry at the seam to open it. The side walls are thicker to make room for them, so the case is 42.6 x 70.0 mm on Rev A and 42.9 x 70.0 mm on Rev B (was 41.4 x 69.4). Print a new tray and cover together: the new tray does not fit an older cover. PETG is recommended for the tabs.
- Enclosure (Rev B): the OLED cover now holds the display module on four pegs through its mounting holes, and the window is sized to frame the whole screen.
- Enclosure (Rev B): a second OLED cover, `ups-adaptor-revb-cover-oled-20x23`, for display modules whose mounting holes are 20 mm apart along the header (23 mm from the header row to the far row, 2.65 mm holes). The existing cover fits modules with holes on a 23.2 mm square. A third, `ups-adaptor-revb-cover-oled-22x22`, fits modules with holes on a 22.26 mm square. Dimension drawings of all three modules are in `hardware/enclosure/revb/diagrams/`, so you can check which one you have before printing.

## v0.20.2 -- 2026-11-08

- Fixed a crash, a few minutes after starting, on a UPS that stops answering over USB. When the board power-cycled its USB port to bring such a UPS back, a request still waiting on the UPS could restart the board, and a board that had just updated then went back to its previous version. The board now waits for that request before it powers the port off, and leaves the port on if the request never comes back. The Debug card counts those times as "held" next to the port cycles.
- The Debug card has a UPS link log: the last 24 things that happened on the USB link since the board started, such as a request to the UPS timing out, the UPS going quiet, each recovery step and the UPS answering again. "Copy all as JSON" includes it, which helps when a UPS keeps dropping off.
- A crash report now names the firmware that crashed. After a crash that rolled an update back, it named the older version the board was back on.

## v0.20.1 -- 2026-11-07

- The Board button in the menu is spaced like the buttons above it, in the sidebar and in the phone menu; it sat flush against Controls.

## v0.20 -- 2026-11-07

- The board's page has five sections instead of eight: Overview, Power, History and Controls as before, and one Board page with Connect, Network, Firmware and Settings as headed groups of collapsed rows, so every setting is one scroll from the others. On a wide screen the menu is a sidebar that is always open; on a phone it is the same bottom sheet as before. Old links such as `#network` still open the right place. Each collapsed row now shows its value before it is opened (SNMP off, Names, the check-in) and says "show" rather than "change" when it only shows something. "UPS not working right?" under Power is a collapsed row instead of a full card. The check-in switches are a card. The Overview tile for battery voltage is labelled "Battery V" so it is not confused with the charge gauge. The Wi-Fi form's fixed-address box says it is for the new network and points at the Address row for the current one. The Stop button is left out on the APC Back-UPS RS 1000G, where it does nothing. The page heading reads "My UPS Pal".
- The page's copy buttons (the NUT connection values, the Debug card's "copy all as JSON") work on plain HTTP, where the browser's clipboard API is not available: they now use the older copy route, and when that is blocked too the text is selected on the page so it can be copied by hand.
- Controls: a Battery fitted date can be set on a UPS that stores one (most APC units), so the battery's age under Power stays true after a replacement. The Wi-Fi row on the Board page shows the network and signal; the address is on the Address row.
- Names: a reply from the board that arrived while you were already typing a name no longer wipes what you typed.
- A UPS that answers for a few minutes and then stops (seen on an APC Back-UPS BX1600MI, until the USB cable was pulled and plugged back in) is now read more lightly: its status every two seconds as before, so a power cut is seen just as quickly, and everything else every ten seconds. The APC Back-UPS BX range is read this way from the start; any other UPS is switched to it, until the board restarts, after it has once gone quiet. When a UPS powered from its own supply still does not answer after the board's first reset of the USB link, the board now turns its USB port off and on, which the UPS sees as the cable being pulled and plugged back in. The Debug card shows which polling the UPS gets, how often it has gone quiet and how often the board brought it back. Thanks to brusarp for the report and the testing.
- IPv6: a new setting on the Address card, "IPv4 only" (the default, as before) or "IPv4 + IPv6". With IPv6 on, the board takes addresses from your router (SLAAC), shows them on the card and answers to them with NUT, the page and SNMP, but only for devices on your own network. DNS servers from router announcements or stateless DHCPv6 are used after the IPv4 one. IPv4 always stays on, because firmware updates come from GitHub, which has no IPv6 address. The `.local` name also answers with the IPv6 address. The fixed-address controls now say they set the IPv4 address. Thanks to kquinsland01 for asking for it.
- Rev B with Tailscale: the board no longer restarts (a crash, "LoadProhibited on CPU1") when its tailnet address is set or changes after Tailscale has started.

## v0.19.1 -- 2026-11-05

- The board's page no longer fails in Chrome with "Header fields are too long" (HTTP 431). Browsers send the board the cookies of any other web app at the same address, and the board refused requests whose headers came to more than 512 bytes. It now takes up to 2048. Clearing the site data for the board's address in the browser also works around it on older firmware.

## v0.19 -- 2026-11-04

- Beta: UPSes that speak the Megatec "Q1" text protocol over USB instead of HID can now be read, over string requests (the `0001:0000` `MEC0003` family, sold as Fry's Electronics, PowerCool and others) and Cypress-style HID (`0665:5161` and similar). The board reads on mains or battery, battery low, voltages, frequency, load and beeper state, and estimates charge from battery voltage; Q1 reports no runtime. It tries Q1 only on these USB IDs and only when the UPS gives no HID status, so HID UPSes are unaffected. No commands are sent to a Q1 UPS yet. See docs/tested-ups.md.
- Names: a new Names card on the Network page sets the board's name and the UPS's name. The board name is used for `<name>.local`, the name in your router's client list, the HTTPS certificate, SNMP and the Tailscale device name. The UPS name is the one NUT clients use (`freezer-backup@garage-ups.local`) and the `ups` label on `/metrics`. Both are optional: left empty, the board stays `ups-esp32-XXXX` and the UPS stays `ups`. A board with a name of its own still answers to `ups-esp32-XXXX.local`, and its setup network keeps that name, so existing setups keep working. Changing the UPS name means changing it in each NUT client. Thanks to kquinsland01 for suggesting it.
- The fixed-address checkbox in the Wi-Fi form now says it is for the new network. The Address card sets the address on the network the board is on now.

## v0.18 -- 2026-11-03

- SNMP: the board can answer SNMP v2c queries with the standard UPS-MIB (RFC 1628) and send traps to a receiver: on battery (repeated each minute), back on mains, low battery, replace battery, overload, self-test finished, and losing contact with the UPS. For monitoring tools such as LibreNMS, PRTG and Zabbix. Read only: nothing over SNMP can change the UPS. Faults the UPS reports (overheating, charger or fan failure, internal fault, shutdown imminent) are SNMP alarms and traps too. Off until you turn it on in the new SNMP card on the Connect page and set a community; the card can also send a test trap. Thanks to u/ethertype on Reddit for suggesting it.
- The firmware builds for a generic ESP32-S3 dev board, in two versions: one for any S3, and one for an N16R8 module with Tailscale, HTTPS and the outage log. These are built from source and do not update over the air. See docs/dev-board.md. Nothing changes for My UPS Pal boards.
- The line under the title on the board's page shows just the board and firmware version. Uptime, last reset reason and crash count are still on the Debug card, which opens with `?debug` on the page address.

## v0.17 -- 2026-10-25

- APC Smart-UPS units that report only some readings over USB (such as the Smart-UPS X 1500 without Modbus) now show what they do report: battery voltage appears on the page, and the overview fills its row with the readings the UPS has (battery voltage, output, frequency) instead of showing runtime alone.
- Wi-Fi: a board that had opened its rescue setup page could loop through setup: join the network, page goes away, setup page again, until it was power cycled. A successful join from the setup page now clears the count that opens rescue, so the board restarts onto the network it was given.
- A UPS (or anything pretending to be one) can no longer stall the board with a hostile USB report descriptor (Report Count is capped at 255 per item, as NUT does), make the interface scan read past the end of a truncated configuration descriptor, or hit undefined float-to-integer conversions with an out-of-range reading.
- NUT: a UPS whose model name contained text like `VAR ups ups.status` could answer a status request with its own text. Variables are now found at the start of a line only. An unknown NUT command no longer counts as proof that a freshly installed update works; only a LIST VAR or GET VAR reply does.
- Rev B: a network device that keeps changing the board's address can no longer make it re-issue its HTTPS certificate and restart HTTPS every ten minutes, and each replaced certificate no longer stays in memory for good. An address change re-issues at most once an hour; a certificate near its end is renewed at once.
- Updates: the download address in a release is now accepted only if it is an https address on GitHub. (The HTTP client already refuses to follow a redirect from https to plain http.)
- Rev B: a spoofed internet-time reply can no longer make the board issue its HTTPS certificate with dates decades in the future. A clock more than 20 years past the firmware's build date is not used.
- Pressing BOOT five times now also clears the Wi-Fi driver's own saved copy of the network name and password (the board could rejoin the old network after a reset), and on Rev B erases the outage log and the long history, so a board passed on keeps nothing of its previous owner. The reset takes about a minute on Rev B while the log flash is erased.
- Rev B with Tailscale: the auth key you enter is now erased from the board as soon as it has joined your tailnet; the board keeps running on the identity it was given. The page then reads "registered: no key is kept". You only enter a key again if the tailnet stops accepting the board's key (for example, key expiry was left on).
- Rev B with Tailscale: peer keys in the netmap are now checked to be the right length (a malformed one skips that peer), the temporary handshake key is erased once the handshake is done, a forged first-message frame stops the handshake instead of being skipped, and the saved peer list is checked against its own size when read back.
- Rev B with Tailscale: a replayed captured WireGuard packet can no longer move a peer's address or refresh its liveness, and a malformed short tunnel packet from a peer is dropped before any of it is read.
- Changing the login on the page now asks for the current password as well as being logged in, so a stolen or left-behind browser session cannot take the board away from its owner.
- A board with no login yet now answers only to its own names (its address, its hostname, `<hostname>.local`, the setup address, its Tailscale address). A web page on the internet that tricks your browser into reaching the board under another name (DNS rebinding) can no longer create the first login on it. Boards with a login are unchanged.
- Wrong NUT passwords from other devices can no longer lock you out of the web page. NUT failures are now counted per device only, and a wrong NUT password ends that connection. Wrong web passwords still trip the board-wide lock.
- A board the fleet server names a test board no longer sends its device details (address on your network, hostname, crash log) on the server's say-so. The project's own test boards are marked at the board itself, once, by typing `bench-on` into the USB-C serial console; only a board marked that way and named a test board by the server sends them. Everyone else sends stats only if they tick share stats.
- Updates: a board now checks that the firmware it downloaded is the release it was published as. An older genuine build re-uploaded under a newer release name is refused, and the page says so. An automatic install must also be newer than the running version; pressing Install yourself still works for rolling back to a real release.
- Rev B with Tailscale: the board no longer accepts subnet routes from other devices on the tailnet. A peer could previously claim any address range (including your home network's) as a source for traffic into the board. Only each peer's own tailnet address is recognised.
- Rev B with Tailscale: the board now asks for a cookie round trip before doing the expensive part of a WireGuard handshake when initiations arrive in a burst (more than four a second), as the protocol intends. Before, that protection was switched off.
- Rev B with Tailscale: a stray UDP packet shaped like a STUN reply can no longer change the public address the board advertises to other devices. A reply is accepted only for a request the board sent.
- Rev B with Tailscale: the key expiry date the Tailscale control server sends is now checked before it is used. An impossible month or year used to crash the board, and the same message arrived again on every reconnect.
- The board's setup Wi-Fi now exposes only what setup needs. `/metrics` returned 404 on that network on paper, but the check never matched (the web server's sockets are dual-stack), so it was readable by anyone in range; it now is not. And on a board with no login yet, only the Wi-Fi form and the first-login form are open on the setup network: commands, updates, Tailscale and network settings are refused until a login exists. The Wi-Fi scan is limited to the setup network until a login exists.
- Rev B with Tailscale: a flood of UDP packets to the Tailscale port could stall the board's network (each packet printed two log lines before any key was checked). Those lines are now silent, and the rest are limited to one every 10 seconds.
- Rev B: a device that opens a connection to the HTTPS port and says nothing no longer keeps the page off. The TLS handshake now has 3 seconds instead of 10.
- A device that connects to the web page and trickles bytes can no longer hold the page for hours. Receive timeouts are now 2 seconds and request headers are capped at 512 bytes. Logging in no longer waits behind a slow request.
- Fixes a NUT client that connects and sends nothing tying up the server. A connection now has 20 seconds to send its first command (the 15 minute idle limit applies after that), and one address can hold at most two connections, so an idle or hostile device can no longer lock Home Assistant and the NAS out of the board.
- Fixes a way for a malicious release name on GitHub to run script in the board's web page. A release tag is now refused unless it looks like one of ours (`v0.17`, `v0.17-rc1`), and the page escapes every name it shows from outside the board. The page also now sets a content security policy and refuses to be framed.
- A slow or stalled client can no longer freeze the web page. The board now gives a request body 4 seconds to arrive in full and answers 408 after that; before, a device sending one byte at a time could hold the page up for as long as it liked.
- Tailscale boards (Rev B): fixes two races in the tunnel code. Handshakes, keepalives and the periodic WireGuard work ran on their own task while lwIP's network thread sent data over the same tunnel, so under load the two could reuse an encryption nonce or read a half-installed key (packets the peer silently dropped), and tearing the tunnel down while a NUT or HTTPS client was connected over it could crash the board. All WireGuard state is now owned by lwIP's network thread, and the tunnel is torn down in an order that cannot free a connection still in use.
- Updates are now signed. Release images carry a signature made with the project's key, and a board running one checks the next update's signature before it installs it. An update that is unsigned, signed with another key or altered is refused, the page says so, and the board keeps running what it has. Nothing is burned into the chip: a board can still be reflashed over its USB cable with any build. A build from source without the signing overlay works as before and checks updates by name only.
- Fixes the daily update check running every four minutes on production boards. The twelve hour wait overflowed a 32-bit tick count and came out as 250 seconds, so every board contacted GitHub that often. It now checks once every twelve hours (three hours on the dev and debug channels).
- A channel change from the fleet server no longer behaves like pressing Check: it no longer clears a refused release, no longer shows a red error if GitHub is briefly unreachable, and no longer replaces "restart to finish" after an install.
- Install is no longer offered while the new firmware is still on trial after an update, and says why if asked, instead of "download would not start".
- A reply from the fleet server that is not a proper answer (an empty or HTML page from a proxy) is now a failed check-in, so it no longer moves a dev board back to the production channel.
- A release with no publish date (a draft) no longer cuts short the search for the newest release on the dev channel.
- Holding BOOT through five presses (factory reset) now also erases the board's HTTPS certificate keys and, on Tailscale boards, its tailnet identity, so a board passed on to someone else keeps nothing of the previous owner's.
- A board whose Wi-Fi stays connected but loses its IP address lease now counts as offline: the page shows it, and the fifteen minute offline restart can step in if it never comes back.
- Fixes a NUT client that never reads its replies tying up the server. A client that kept asking for `LIST VAR` and never took the answers held one of the board's NUT connections for ever; with three such connections no real client could connect. A reply that cannot be delivered for ten seconds now drops that connection.
- A few wrong passwords from one device no longer lock everyone out. Failed logins are now counted per device address, for the web page and NUT alike, so a stray script cannot keep the owner or Home Assistant out of the controls. A much higher board-wide count still stops a guesser using many addresses.
- Fixes setting up Wi-Fi with a mistake in the form. If the network name was missing, the board still saved the login from the same form, so the corrected retry was ignored and the typed password stuck. The form is now checked as a whole first, and a join that cannot start undoes the login it just made.
- Fixes requests from the web page being refused as "not JSON" when the data arrived in more than one piece (more likely over HTTPS or Tailscale), and a few failures that left the page waiting with no answer.
- A dev or debug board no longer installs a release by itself when the fleet server names one that is not newer than the running version. It is still offered on the page, and pressing Install still works, so a person can roll back. A tag the board cannot read as a version (a release candidate counts as older than its release) is never installed automatically.
- NUT and `/metrics` no longer answer on the board's own setup Wi-Fi. That network is open, and it comes up during first-time setup and after repeated offline restarts, so anyone in radio range could read the UPS. NUT now refuses those connections and `/metrics` returns 404 there. The setup page and the Wi-Fi and login forms work as before, and nothing changes on your home network.
- Fixes the Wi-Fi network list breaking when a network name is full of quotes or backslashes.
- Fixes HTTPS staying off until a restart after it failed to start at boot. The board now tries again every ten minutes.
- NUT protocol tidying: names a client sends are echoed back quoted, `LIST CLIENT` with a wrong UPS name answers `ERR UNKNOWN-UPS`, `GET VAR ups` answers `ERR INVALID-ARGUMENT`, and `HELP` lists `STARTTLS` only on boards that have it.
- Rev B: the outage log copes with a flash write that fails. A write that failed without writing anything used to be skipped over, leaving a gap that could make the next restart erase the newest records or lose the end of an open outage; the record now goes into the same place once the flash takes it, and a log with such a gap from an earlier version is read correctly. A flash that keeps failing is now tried less and less often (up to every five minutes) and stops after a few bad records until the board restarts, instead of moving on twice a second and erasing old history every minute. The page's count of records that could not be written still shows it.
- Rev B: an outage that goes on through a restart of the board now gets its full length in the outage log. The board's first record after the restart was written before it had the time from the internet, so the time the board was down was never counted and the outage showed as having a gap. That record now waits for the clock (up to 90 seconds) and keeps the time it was taken.
- Rev B: a board whose settings storage would not open or would not save no longer mixes up its restarts. Each restart is numbered in the settings storage, and when that failed every restart got the same number 0, so the outage log could add up time across restarts that never happened and the history chart could put readings from days ago at the wrong time. A restart whose number was not saved is now treated as unknown, and the chart tells this restart's readings apart without it.
- Rev B: the outage list no longer shows outages whose records the log has already overwritten to make room (it now matches what a restart would show), and its count of records no longer grows past the log's size. When the board is briefly short of memory, the page keeps the list it has and asks again, instead of showing that no outages were recorded.
- Fixes a rare case where the board could write to flash (history, the outage log, an update) while the UPS's USB was still active, the condition that crashed v0.14.4 during updates. A command from the page or a NUT client that timed out while the UPS was slow left its answer behind, and the next request (a pause of USB before a flash write) could take that answer as its own. Every request to the USB side is now numbered and only its own answer is accepted.
- Fixes a UPS that stops answering one of its reports still showing that report's last values and status as current. A UPS that went deaf on its status report while its other reports kept answering could report "on mains, 100 %" through a power cut, and NUT never went stale. A value whose report has not answered for about ten seconds is now dropped, and a missed status read counts as a failed poll, so a status that stays unreadable makes NUT report the data as stale and the board power-cycles the UPS's USB link as it does for a UPS that answers nothing.
- Fixes a Rev A board that could stop reading its UPS for good until it was power-cycled by hand. v0.16's restart for a stuck USB side only noticed it when history or the outage log paused USB, and those exist only on Rev B; on Rev A the readings just went stale. Every board now watches the USB task directly and restarts itself if it has not run for a minute.
- A UPS that answers very slowly no longer makes the board restart for nothing. Each slow read waited 2 seconds for the one before, and one round of reads could add up to nearly a minute, close enough to the one-minute "the USB side is stuck" limit to trigger a restart while it was still working. After the first slow read in a round the rest give up at once, a round's reads stop after 30 seconds, and the next round tries again.
- Fixes a board that could keep showing an unplugged UPS as attached, with its last readings frozen. If the USB driver had not finished with the UPS's last transfer when it was unplugged, the board waited for it with no limit. The readings now go as soon as the UPS leaves, and if the driver has not let go after a minute the board restarts.
- Fixes NUT variables such as `ups.mfr` or `battery.type` staying missing until the UPS was replugged when the first attempt to read them failed. A fixed value is now read again until it has actually been read once.
- Fixes NUT reporting `DATA-STALE` instead of `OB` for some UPSes on battery (OpenUPS, and Liebert or MGE-protocol units whose only mains indicator says "not on mains"). NUT reports `OB` whenever a UPS's own mains indicator is off; the board only did when a separate "on battery" or "discharging" indicator was also set. It now follows NUT.
- PowerWalker (Phoenixtec, USB ID 06da:ffff) UPSes are now read with NUT's Liebert/Phoenixtec table, the one NUT itself uses for them, instead of the Eaton/MGE table. The MGE table misread one of their indicators, so a PowerWalker VI 3000 RT on mains showed as on battery (`OB`) where NUT says `OL CHRG`, and it could show variables NUT does not. AEG PROTECT units under the same ID keep the MGE table, and GoldenMate battery packs get the iDowell one, as in NUT.
- The report descriptor download (`/api/descriptor`, and the copy sent with the heartbeat) is only offered once the UPS's descriptor has been read in full. Asked for while a UPS was being replugged, it could mix the old UPS's bytes with the new one's; a legacy Tripp Lite, which has no descriptor of this kind, no longer offers one.
- The README and SECURITY.md now say plainly what someone with the board and a USB cable can read (the Wi-Fi password, the login hash, and on Rev B the Tailscale key and certificate keys) and that flash encryption and signed boot are left off on purpose so boards stay reflashable. They also say what to do if a board is lost or given away, and invite feedback.
- Rev B with Tailscale: fixes a crash when the relay connection drops while a relayed packet is only half received. The reconnect could free the connection while the task reading it was still inside it, and that task could then read the start of the new connection.
- Rev B with Tailscale: the board joins the tailnet up to 25 seconds sooner after each start and reconnect. It used to time every relay region and then ignore the result.
- Rev B with Tailscale: the board no longer writes a console line for every packet through the tunnel. Those lines limited how fast the tunnel could go and held up NUT on the local network too.
- Rev B with Tailscale: the list of tailnet peers is saved to flash once per update from the control server instead of once per peer, and not at all when nothing changed, which saves flash wear.
- Rev B with Tailscale: the board now checks the relay server's certificate.
- Rev B with Tailscale: fixes peers refusing connections the board starts after a restart before it has the time from the internet. The handshake timestamp could go backwards, and a peer would not accept the board's handshakes until the peer itself restarted.
- Rev B with Tailscale: fixes a possible crash when the page asks for the Tailscale status in the first moments after the board starts.

## v0.16 -- 2026-10-12

- Fixes boards not being able to see a new release. A release's information had grown past the 24 KB a board reads, so a board on the dev channel said "the release information is too large to read", and a production board would have said the same once it was published. The release now carries fewer files (the debug ELFs are kept separately), and the release workflow checks the size.
- A new look for the web page, the same on every board. Each UPS is a little battery with a face that shows how it is doing, with a plain-words status, a menu that splits the page into sections, and larger touch targets for a phone. Nothing it shows or controls changed.
- An update no longer power-cycles the UPS's USB link. The board pauses USB while it writes flash, and that pause was taken for the start of a battery test, whose rule is to power-cycle the link afterwards: every update since v0.15.1 dropped and re-enumerated the UPS twice, and NUT clients could see `DATA-STALE` for a few seconds.
- Rev B boards include Tailscale. Enter an auth key on the board's Tailscale card and it joins your tailnet, so NUT clients and your phone reach it from anywhere, with no port forwarding or subnet router. It stays off until a key is entered.
- Fixes a board that could stop reading its UPS for good, with no error, until it was restarted by hand. Before writing to flash (history, the outage log, an update) the board pauses USB traffic, and the USB driver can wait forever while stopping a transfer. The board kept answering on the network but every reading went stale. It now notices when the USB side stops answering for a minute and restarts itself.
- Fixes a board restarting itself whenever Wi-Fi dropped, once it had been up for more than fifteen minutes. The offline watchdog measured time offline from when the board last got an address, usually at boot, so a router reboot or an access point restart turned into a full restart of the board (and every NUT client cut off) instead of a reconnect. It now restarts only after fifteen minutes actually offline, as intended.
- Frees internal memory so the board has more room under load. A Rev B board idles with about 195 KB of internal RAM free (was 116 KB) and its largest free block went from 36 KB to 114 KB: the network and Wi-Fi libraries' static data, the mDNS task and the Wi-Fi receive buffers now live in the 8 MB of PSRAM, and Wi-Fi speed-up code and the TLS peer certificate no longer take internal RAM. A Rev A board gets about 36 KB more (Wi-Fi speed-up code, FreeRTOS, heap and ring buffer code now run from flash, and the data cache is 16 KB instead of 32). Settings only; Wi-Fi throughput drops slightly, which a UPS monitor does not notice.
- The product is now called **My UPS Pal**. The page, NUT's `VER` reply and the board name in `/metrics` (`board="My UPS Pal Rev A"`) say so. Nothing a board or a client depends on changed: the network name stays `ups-esp32-XXXX`, updates come from the same place, and an existing board keeps its HTTPS certificate. A Prometheus query that matched the old board name needs the new one.
- A deep battery test is refused unless the battery reads 100 %. It runs the battery down (an APC RS 1000G went 100 to 22 % in 40 minutes), so starting one on a part-charged battery leaves less reserve than the UPS's own estimate while the mains can still fail. The web page says why; NUT clients get `ERR INSTCMD-FAILED`. A UPS that reports no charge is not blocked.
- Firmware is built with ESP-IDF 5.5.5, the same version for every board. The build refuses any other ESP-IDF line.
- NUT on a board with PSRAM serves up to six clients at once, each on a worker whose memory is in PSRAM; a seventh connection is refused until one leaves. Before, every client took about 12 KB of the chip's internal memory, so a handful of STARTTLS clients (or anyone on the network opening connections) could run it out: the third STARTTLS client on a busy board was dropped with "no memory for a TLS client".
- The parsed UPS report descriptor takes 2 KB less memory: each of its 256 field slots is 32 bytes, down from 40. On a board without PSRAM that is 2 KB more internal memory free.
- On a board with PSRAM, the heartbeat check-in no longer waits for 60 KB of the chip's internal memory to be free ("deferred: memory is busy"). Its TLS session's memory is in PSRAM there, so it now asks for 20 KB, and a busy board checks in on time.
- Smaller task stacks free internal memory on every board: about 5 KB without PSRAM, about 10 KB with it, and 2 KB more with Tailscale on. The BOOT-button reset and the serial `clear-login` command now share one task, and with PSRAM the status lights and the display run from it.
- A board with PSRAM keeps about 31 KB more of the chip's internal memory free. The UPS's parsed report descriptor, NUT's variable table, the web page's reply buffers, the update notes, the outage log and history write queues and the display's frame buffer now live in PSRAM.
- NUT on a board without PSRAM serves up to three clients at once; a fourth connection is refused until one leaves. Each client used to get a task of its own with no limit, so enough connections from anywhere on the network could use up the board's memory. A Home Assistant install and a NAS or two still fit.
- With Tailscale on, a Wi-Fi drop or a Tailscale restart no longer risks rebooting a board whose internal memory is almost used up. Stopping Tailscale's tasks used to need a fresh allocation for each one, and the board restarted if that allocation failed.
- Enclosure: the RESET and BOOT labels on the lid are larger (2.6 mm caps, up from 1.8 mm) so the strokes are wide enough for a 0.4 mm nozzle to print legibly. The words also sit a little further below their pinholes.
- Enclosure: the OLED module clamp is trued up. The pocket between its end walls is 28.0 mm (was 29.3) and centred on the header, so the module centres itself along the display instead of sliding side to side, and the slot is 0.15 mm taller so a 1.2 mm module PCB no longer squeezes in.

## v0.15.1 -- 2026-10-02

- Updates no longer crash with some UPSes attached. A board on v0.14.4 with a
  CyberPower EC850LCD rebooted every time it began downloading v0.15 -- a
  panic in the USB host driver -- so it said it was updating and never did,
  and its crash count rose by one each try. The board now pauses all USB
  traffic to the UPS for the length of an update and resumes it after; the
  UPS's readings hold their last values meanwhile. A board still on v0.14.4
  or v0.15 is running the old update code, so its update to this release can
  still crash. For that one update, press the page's button that power-cycles
  the UPS's USB link, then start the update straight away: with the link
  down, nothing is in flight while the image is written. (Unplugging the
  UPS's USB cable from the board does the same.)

## v0.15 -- 2026-10-02

- NUT no longer reports the last status it saw (for example "OL") once the UPS
  has stopped answering. Clients now get "data stale", as they would from NUT
  itself, so a power cut while the board cannot read the UPS is no longer
  hidden behind an old "on mains".
- A UPS that fails its first detection attempt is tried again, every few
  seconds and then every minute, instead of staying "not detected" until
  someone replugged it. This also covers a UPS still waking up after the board
  power-cycles its USB.
- UPSes with a large report descriptor (over 2048 bytes, such as some Eaton
  and Legrand units) are now detected. So are UPSes whose descriptor is
  shorter than they claim, which NUT accepts too.
- A reply from the UPS that is shorter than expected no longer reads as zeros.
  Before, it could briefly show "on battery" with the mains present.
- Older Tripp Lite UPSes (USB ID 09ae:0001) should now be detected: every
  query to them used to time out. Not yet tried on a real unit.
- APC Smart-UPS units that keep their voltages out of the normal USB data,
  such as the Smart-UPS C 1500, now report input and output voltage, load,
  watts, output current and frequency, battery voltage and temperature. The
  board reads them through APC's Modbus channel on the same USB cable, as
  NUT's `apc_modbus` driver does. Modbus has to be turned on in the UPS's
  front-panel menu first (Configuration, Modbus, Enable). Not yet tried on a
  real unit.
- New download at `/api/modbus`: what the board and an APC Smart-UPS said to
  each other over Modbus (the last 16 exchanges with their raw replies, the
  raw registers, and counts of answers and timeouts). Save it with
  `curl -o modbus.json http://ups-esp32-XXXX.local/api/modbus` and send it in
  if the readings look wrong.
- For an APC Smart-UPS read over Modbus, "Send my UPS info to the developer"
  now sends that Modbus capture along with the descriptor. It includes the
  UPS's readings, and the page says so. With stats ticked, the board also
  sends one capture by itself once per boot.
- A check-in the fleet server answers with an interval of zero no longer counts
  as a failed one. Before, the board backed off and "Send my UPS info" said it
  could not reach the server.
- A self-test or other command sent while the board is waiting on a slow or
  silent Smart-UPS Modbus reply now goes through at once, instead of timing
  out on the page and then running anyway.
- PeaNUT now shows the board's UPS. It asks the type of every variable
  (`GET TYPE`), which the board did not answer, and PeaNUT then listed the
  whole UPS as "Device Unreachable". `LIST ENUM` and `LIST RANGE` are
  answered too.
- If the board cannot join its saved Wi-Fi for half an hour (a mistyped
  password, or a router whose name or password changed), it opens its setup
  network for five minutes so you can put it right, then tries the saved
  network again. It keeps doing that until one works. If the board has a
  login, changing the Wi-Fi from that setup page still asks for it. Before,
  the only way back was pressing BOOT five times.
- A dropped Wi-Fi reconnect attempt is retried rather than waiting for the
  board's fifteen-minute restart.
- NUT clients that vanish without disconnecting (a NAS that lost power, a
  Wi-Fi drop) are noticed within about two minutes, not two hours. Before, a
  few of them could use up the board's connections and lock out new NUT
  clients, the web page and updates.
- NUT commands split across two network packets are now read whole. A client
  that sent many commands at once could get its answers out of order.
- upsmon running as primary no longer logs an alert on every connect: the
  board now answers PRIMARY and MASTER. LOGOUT closes the connection, and
  STARTTLS gets the same answer as NUT without a certificate.
- A UPS name, model or value containing a quote or backslash is now escaped
  for NUT clients instead of breaking the line.
- The status page could crash the board if several long error messages were
  showing at once. It now reports an error instead.
- If the USB host, the NUT server or the update service fails to start, the
  board carries on without it instead of restarting into the same failure. A
  freshly installed update that fails this way still rolls back.

## v0.14.4 -- 2026-09-30

- The board now also listens for the reports a UPS sends the moment
  something changes, as NUT does, so a switch to battery shows up straight
  away rather than at the next poll.
- Liebert UPSes now get ups.status from NUT's own logic too: on mains, on
  battery, charging, low battery, replace battery and shutdown imminent.

## v0.14.3 -- 2026-09-30

- CyberPower UPSes now report battery voltage, with NUT's own corrections:
  some CP-series units (USB ID 0764:0501) report battery voltage 1.5 times
  too high and frequency in tenths of a hertz, and the board now fixes both
  as NUT does. Battery charge is capped at 100%.
- ups.status is now built exactly the way NUT's own driver builds it, from
  NUT's per-make status tables, so it can report TRIM, BOOST, BYPASS and CAL
  as well as on mains, on battery, low battery, overload and replace battery.
  NUT's ups.alarm messages (for example "Replace battery!") and
  input.transfer.reason are published too. A UPS whose table does not give
  its power state keeps the board's previous status logic.
- UPSes that present more than one USB HID interface are now found on the
  right one. Some (the Liebert PSI5, for one) put a different device first,
  and the board used to talk to that instead of the UPS.
- NUT clients now get each value the way NUT itself reads it for your make of
  UPS, where the two differ: for example dates as 2014/02/21.
- A battery voltage far from the battery's own rated voltage (under half, or
  over 1.6 times) is dropped rather than published.

## v0.14.2 -- 2026-09-30

- Many more readings from your UPS, over NUT and on the page ("More from
  this UPS"). The board now uses the same per-make tables NUT itself uses, and
  publishes everything your UPS actually reports: nominal voltages and power,
  battery type and dates, low-battery and runtime warnings, transfer
  thresholds, timers, and on Eaton units efficiency, energy saving and outlet
  status. An APC Back-UPS now gives 27 variables to a NUT client, up from 21.
  Checked against 2,952 values NUT itself decoded from 48 real UPSes: every one
  matches.
- Fixed: on APC UPSes, battery.mfr.date showed the UPS's own manufacture date,
  not the battery's, and "set battery date" wrote over the UPS's date.
- Fixed: 32-bit timers that mean "no countdown" (-1) showed as 4294967295 on
  some Eaton, APC Smart-UPS and PowerWalker units.
- Values no working UPS reports (a 41216 V output, a 120% charge) are dropped
  rather than published.
- The Liebert GXT5 now reports runtime and on-mains/on-battery status. Its
  USB description switches usage tables mid-way, and the board read a status
  flag as the UPS's power rating. The board now follows the same rule as NUT.

## v0.14.1 -- 2026-09-30

- Fixed: on CyberPower UPSes, "turn the load off" with a delay waited 60 times
  too long. The page's default of 60 seconds meant an hour. These UPSes count
  the delay in minutes, and the board now converts it, rounding up so the
  outlets never go off sooner than asked. Readings are unaffected: in 65 real
  UPS descriptors, only the shutdown and startup delays use this conversion.

## v0.14 -- 2026-09-30

- Many more UPSes can now be read, including every Eaton tested, APC
  Smart-UPS models on USB ID 051d:0003 (Smart-UPS, SRT, Smart-UPS C),
  several CyberPower CP, OR and PR models, PowerWalker, IBM and Salicru.
  These UPSes mark their readings as fixed values in their USB description,
  and the board wrongly skipped them as padding, so it found no charge,
  runtime or status. Checked against 65 real UPS descriptors published on the
  NUT project's issue tracker: 55 now give charge, runtime and status, up
  from 29. Most of the rest are UPSes that do not speak USB HID at all.

## v0.13 -- 2026-09-30

- A UPS that keeps crashing the board can no longer knock it off the network.
  After three restarts in a row caused by the UPS, the board still identifies
  it but stops reading it; after five, it turns USB off. Either way it stays
  online, can be updated, and says so on its page, with a Try again button.
- When the board has no UPS readings (none attached, not read yet, or one it
  cannot read), NUT now answers "data stale", as a real NUT driver does,
  instead of reporting the UPS as OFF. Some NUT clients treat a UPS that stays
  OFF as critical and could shut a computer down.
- UPSes whose USB descriptor uses no report IDs can now be read. Before, the
  board rejected almost every reply from them and waited for a status forever.
- Values that sit past the 32nd byte of a report are now read, up to 63.
- A UPS the board has nothing to read from is no longer power-cycled over and
  over as if it had stopped answering.

## v0.12 -- 2026-09-30

- Fixed: some UPSes, including the APC Back-UPS BE600M1, made the board
  restart every couple of seconds and drop off the network as soon as they
  were plugged in. They answer a request with more data than was asked for,
  and the board now makes room for that instead of crashing. A board already
  stuck this way cannot update itself while the UPS is connected: unplug the
  UPS's USB cable, let the board update, then plug it back in.
- A UPS the board can't read now gets fixed faster. If a UPS is attached but
  gives no readings for five minutes, and the check-in is on, the board sends
  that UPS's USB report descriptor, make, model and USB ID to the project once.
  No readings, no serial number, nothing about your network.
- A "send my UPS info to the developer" button on the page sends the same
  thing on request, even with the check-in off.

## v0.11 -- 2026-09-29

- A real firmware target for a Rev A board with a VCC-first OLED module
  fitted (`reva-oled`), released alongside the plain build. It is a normal
  board choice with its own OTA identity, so a board flashed with it updates
  itself. A plain Rev A board is never offered it.

## v0.10 -- 2026-09-28

- A login is now required for every change, web and NUT. Set during Wi-Fi
  setup, or on the page's Login card if updating from an older version.
  Every write needs it: UPS commands, Wi-Fi, updates, reboot, and NUT's
  INSTCMD and SET VAR. Watching the UPS never does.
- A fixed IPv4 address, in Wi-Fi setup or a new Address card, for a NAS or
  Home Assistant pointed at the board's IP. Checked before it's saved: the
  router has to answer a ping from it.
- The page now warns when a UPS's "deep test" isn't a real one. Some models
  just rerun their short test; the page says so and shows the real duration
  for ones that do run a long one.
- Fixed a crash: a UPS control request that took over a second could free
  memory the USB stack still held, crashing the board later on an unrelated
  allocation.
- The page ran stale against new firmware if a tab was left open across an
  update. It now reloads itself when the firmware version changes, and is
  never cached.
- Failures on the page all read as one generic message. Now: "can't reach
  the board" versus a reply it can't parse versus a locked-out login, each
  said plainly.
- Fixed a false OFF over NUT: some UPSes read back all-zero status flags for
  a minute or two after a self-test, which used to map straight to OFF.
- A UPS's report cache has been seen to wedge shortly after a test starts.
  The board now power-cycles the USB link and re-reads right after a test
  command.
- Fixed a status-page header that shifted every second as its text changed
  length.
