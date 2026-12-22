# Security

## Reporting a problem

Email security problems in the firmware or the web page to hello@myupspal.com
instead of opening a public issue. Say which board and version, and what you saw.
You will get a reply, and the fix ships as an ordinary firmware release. Only the
latest release is supported.

## What protects the board on your network

- **The login.** Every setting and every UPS command, on the page and over NUT, needs
  it; reading the UPS never does. On Rev A the page is plain HTTP, so the login keeps
  people out of the settings but encrypts nothing. Rev B can also serve the page over
  HTTPS. See [docs/firmware.md](docs/firmware.md#the-login).
- **Signed updates.** A board running a release refuses an update that is unsigned,
  signed with another key or changed after signing, and keeps running what it has. A
  build from source without the signing step accepts updates by name only. See
  [docs/updates.md](docs/updates.md#signed-updates).
- **Failed logins are rate-limited** per device, so a stray script cannot lock you out.
- **SNMP is off until you turn it on**, and read only. It is SNMP v2c, so the community
  travels unencrypted: use one that is not your login password, and do not forward UDP
  161 to the internet. The board answers at most 20 SNMP requests a second.
- **The setup access point** answers only the setup page. It is an open network, so set
  a board up at home: the Wi-Fi password and new login cross the air unencrypted.
- **Outbound connections** (update check, fleet check-in, Tailscale relays) verify the
  server's certificate chain and name against a built-in list of authorities. They do
  not check certificate dates, because the board has no clock when it starts.

A board with no login can be claimed by the first device on your network that asks.
That is the state after the serial `clear-login` command, and after an update from a
release that had no login. Set the login right after you update or clear it.

## If someone has your board in their hands

The login and HTTPS protect the board from other people on your network, not from
someone holding it with a USB cable. The board does not encrypt its flash or require
signed firmware at boot, so anyone with a cable can read:

- your Wi-Fi password, in plain text
- the login's password hash (salted, but a short password can be guessed offline)
- the SNMP community, if you set one
- on Rev B, the Tailscale key until the board has joined your tailnet (it is erased then),
  the board's identity on the tailnet, and the keys behind its own HTTPS certificate

They can also load their own firmware onto it.

What to do:

- Treat the board like your router: keep its USB-C port where only people you trust
  can reach it.
- If a board is lost, stolen or given away, change your Wi-Fi password. If you still
  have it, press BOOT five times first: that clears the Wi-Fi details, the login, the
  SNMP settings, the HTTPS keys and, on Rev B, the Tailscale identity. The Ethernet dev
  board takes `factory-reset` on its serial console instead.
- On Rev B, remove the board from your Tailscale admin page when it leaves your hands.
  Use a single-use or expiring key: the board erases it once joined, but holds it until
  then.
- Use a login password you do not use anywhere else.

This is deliberate. The boards are meant to be yours to reflash with any build you
like, and encrypted flash and signed boot are permanent settings that tie a board to
one signing key.

If you want locked-down boards, or have a better way to offer both, open an issue or
email hello@myupspal.com. If enough people ask, a locked-down option may come in a later
hardware batch.
