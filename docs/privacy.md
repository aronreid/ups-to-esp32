# Privacy

Your UPS's serial number, your Wi-Fi name and any address on your network never leave
the board, and the server never keeps your IP. The one exception is a board that offers
release candidates (see below).

## The check-in

On by default, so the board can be supported if something goes wrong. The page says so,
and one click turns it off. It sends a hardware ID, which board or build, firmware
version, uptime, why the board last restarted, where in the firmware it last crashed if
it did, and whether you chose to be offered release candidates. It runs at the lowest
priority and backs off if the server is slow or unreachable; the board behaves the same
either way.

The check-in also says which optional features are switched on, so the project can see
what is used. These are the features it reports, for the ones
your board has:

- a login is set
- a fixed IPv4 address
- IPv6, and "answer IPv6 from other networks"
- the SNMP agent, and SNMP traps
- MQTT, and Home Assistant discovery over MQTT
- an expansion output is set up, and "MQTT may operate the outputs"
- Tailscale
- Require HTTPS
- the screen is rotated
- the board or the UPS has a name of your own

Each one is sent as on or off. The settings themselves are never sent: no name,
address, host, username, password, community or key, and no count of anything. The
server refuses anything in this list that is not a plain on or off. Turning the check-in
off stops this along with the rest of it.

Dev boards check in the same way, under the same setting; see [`dev-board.md`](dev-board.md#check-in).

## If your UPS does not work

When a UPS is attached but the board cannot read it for five minutes, and the check-in
is on, the board sends that UPS's USB report descriptor once (how that model talks), plus
its make, model and USB ID. No readings, no serial number, nothing about your network.
The page's "send my UPS info to the developer" button sends the same thing whenever you
press it, even with the check-in off.

For an APC Smart-UPS read over Modbus, the button also sends a capture of that Modbus
conversation, which includes the UPS's readings. With stats ticked, the board sends one
such capture by itself once per boot.

With the check-in off, nothing is sent unprompted.

## Release candidates send diagnostic logs

A board set to run release candidates sends its recent diagnostic log to the server,
so a bug in a test version can be found without you copying logs. The page says so next
to the checkbox, and the Debug card shows whether logs are being sent and when the last
one went.

The log holds the board's own log lines: USB events, the UPS's make, model and serial
number, addresses on your own network, the Wi-Fi network name and what the firmware was
doing just before. Passwords, keys and other credentials, and every internet address
(yours and anyone else's), are removed on the board before sending. A log is sent after
a crash restart, when the UPS fails to connect over USB, once a day, and when the
project asks, at most twelve a day. The server keeps logs for 30 days.

Untick "run release candidates", or turn the check-in off, and no log is sent. A board
on full releases only never sends one.

## Anonymous stats

Opt-in. Tick the box and the board also shares the UPS's make, model and USB ID, its
readings, the battery date the UPS reports, the board's Wi-Fi signal and free memory, and
how many NUT clients are connected. Nothing that identifies you. Untick it and what was
kept is deleted.

## What the server holds

The database schema is [`../telemetry/supabase.sql`](../telemetry/supabase.sql): it shows
exactly what is stored, and that the board's key can only check in and send a UPS's
report descriptor.
