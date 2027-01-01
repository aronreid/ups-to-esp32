#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check a firmware ELF's RTC no-init variables against the pinned layout.

What sits in RTC slow memory survives a software reset, including the one
after a panic. When an update panics during its trial, the bootloader rolls
back and the OLDER image boots and reads these variables: the crash record
(crashlog), the USB guard state (ups_hid) and the Wi-Fi restart counter
(netmgr). So their addresses are an interface between firmware versions. A
build that moves one makes the older image misread it: the crash goes
unreported, or a counter starts from garbage (its magic usually catches that).

The pinned layout is LAYOUT below. Any difference fails: a variable moved,
resized, added or removed. To change it on purpose, add new variables only
after every existing one (so nothing moves), and update LAYOUT in the same
commit with the reason.

usage: check_rtc_layout.py IMAGE.elf [IMAGE.elf ...]
Uses xtensa-esp32s3-elf-nm from PATH (ESP-IDF's export.sh puts it there).
"""
import os, shutil, subprocess, sys

# name: (address, size). From v0.20.7-rc3, the first release with the
# 48-entry USB trace ring; every image since must match it.
LAYOUT = {
    "s_crash_rtc": (0x50000000, 0x3a0),   # crashlog: trace ring, note, boot version, crash record
    "s_guard":     (0x500003a0, 0x00c),   # ups_hid: USB guard state
    # netmgr: offline restart counter, and from v0.20.11 a Wi-Fi move after it.
    # Last in the region, so nothing an older image reads has moved.
    "s_rtc":       (0x500003ac, 0x110),
}
NOINIT_END = 0x500004bc


def nm_tool():
    for n in ("xtensa-esp32s3-elf-nm", "xtensa-esp-elf-nm"):
        p = shutil.which(n)
        if p:
            return p
    return None


def check(elf, nm):
    out = subprocess.run([nm, "-S", elf], capture_output=True, text=True, check=True).stdout
    noinit_start = noinit_end = None
    rows = []
    for line in out.splitlines():
        f = line.split()
        if len(f) == 3 and f[2] in ("_rtc_noinit_start", "_rtc_noinit_end"):
            v = int(f[0], 16)
            if f[2] == "_rtc_noinit_start":
                noinit_start = v
            else:
                noinit_end = v
        elif len(f) == 4:
            rows.append((int(f[0], 16), int(f[1], 16), f[2], f[3]))
    if noinit_start is None or noinit_end is None:
        return [f"{elf}: no _rtc_noinit_start/_end symbols"]
    found = {name: (a, s) for a, s, _, name in rows if noinit_start <= a < noinit_end}
    bad = []
    for name, (a, s) in LAYOUT.items():
        if name not in found:
            bad.append(f"{name} missing (pinned at 0x{a:08x}, 0x{s:x} bytes)")
        elif found[name] != (a, s):
            fa, fs = found[name]
            bad.append(f"{name} at 0x{fa:08x}, 0x{fs:x} bytes; pinned at 0x{a:08x}, 0x{s:x} bytes")
    for name, (a, s) in sorted(found.items(), key=lambda kv: kv[1]):
        if name not in LAYOUT:
            bad.append(f"{name} at 0x{a:08x} (0x{s:x} bytes) is not in the pinned layout")
    if noinit_end != NOINIT_END:
        bad.append(f"RTC no-init ends at 0x{noinit_end:08x}, pinned 0x{NOINIT_END:08x}")
    return [f"{os.path.basename(elf)}: {b}" for b in bad]


def main(argv):
    if not argv:
        print(__doc__.strip().splitlines()[-2])
        return 2
    nm = nm_tool()
    if not nm:
        print("rtc layout: FAIL (no xtensa nm on PATH; source ESP-IDF's export.sh)")
        return 1
    bad = []
    for elf in argv:
        bad += check(elf, nm)
    for b in bad:
        print("  " + b)
    print(f"rtc layout: {'FAIL' if bad else 'ok'} ({len(argv)} image(s); see .github/check_rtc_layout.py)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
