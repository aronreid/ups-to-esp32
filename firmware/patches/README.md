# Patches to ESP-IDF

The firmware is built with ESP-IDF 5.5.6. Two IDF components are built with
changes, and each change is kept here as a patch so it is easy to read and to
apply again on a newer IDF.

- The USB host stack (`usb-*.patch`, below), a whole copy of the component in
  `firmware/components/usb`. The patches apply in this order:
  `usb-ep0-abort.patch`, then `usb-stray-chan-guard.patch`, then
  `usb-halt-error-wake.patch`, then `usb-enum-report.patch`, then
  `usb-crash-note.patch`, then `usb-trace.patch`, then `usb-urb-snap.patch`,
  then `usb-urb-once.patch`, then `usb-parse-soft.patch`.
- lwIP, the network stack (`lwip-*.patch`, see *lwIP* at the end): only the two
  changed source files are carried, in `firmware/lwip-patched`.

## usb-ep0-abort.patch

`firmware/components/usb` is IDF 5.5.6's `usb` component (the USB host stack)
with the patches below applied. A component in the project with the same name as an
IDF component replaces it, so this copy is the one every board runs.

The patch adds one function, `usb_host_transfer_abort_control()`. Some UPSes
stop answering one control request while still sending their interrupt reports.
IDF 5.5 gives an application no way to give up on that request: the control
endpoint stays busy, nothing else can be sent, and the UPS reads as stale until
it is unplugged. The new function abandons the request the same way the stack
already does after a control endpoint error. The request comes back to its
callback marked as cancelled, and the next control transfer starts afresh.

## usb-stray-chan-guard.patch

The host controller driver keeps three 2-bit counters per pipe for its two
transfer buffers (to fill, to execute, to parse). Every channel interrupt it
handles marks the executing buffer done and then parses it. One that arrives
when no buffer is executing (for example late, after the port went down and a
flush had already retired the buffer) marks a buffer done that holds no
transfer: parsing it trips `assert(buffer_to_parse->urb != NULL)` inside the
USB interrupt handler, and "to execute" wraps below zero. Either way the board
restarts.

The patch makes the channel interrupt handler ignore such a stray interrupt and
count it, still waking a task that is waiting for a halt.
`usb_host_stray_chan_events()` returns the count; the board reports it on the
Debug card and in its diagnostics.

## usb-halt-error-wake.patch

To stop a pipe, the driver asks the channel to halt and waits for the
interrupt that says it has. If the channel ends with an error at the same
moment (a STALL, a transaction error, babble), the hardware layer reports the
error, which takes precedence, and leaves its "halt requested" flag set. The
driver's error handling never woke the waiting task, and as the channel is
already halted no other interrupt comes: the task waits for ever. For this
board that task is the one reading the UPS (stopping the interrupt pipe) or
the USB library task (abandoning a control request).

The patch wakes the waiting task on an error too, and clears the stale
"halt requested" flag, which would otherwise make the next normal completion
on that channel read as a halt with no one waiting.

## usb-enum-report.patch

When a device connects, ESP-IDF resets the port and reads its descriptors. If
any required step fails, the enumeration is cancelled and no client is told:
the device never appears, exactly as if nothing were plugged in. The patch
counts root port connections and records the last failure (the stage, the
transfer status, and the bytes returned against those expected), and adds
`usb_host_enum_report()` and `usb_host_enum_stage_name()` to read them. The UPS
driver puts both in its link log, so the support file tells "never connected"
from "connected, then failed at this step".

## usb-crash-note.patch

Just before `_buffer_parse()` and `_buffer_exec()` assert on a buffer with no
URB, the driver hands four words of the pipe's state (endpoint, type, state,
buffer counters, halt flags, both buffers' flags) to `crashlog_note_words()`,
declared weak so the stack does not depend on crashlog. The next boot adds them
to the crash report as `usb[...]`. Only copies, no library calls, as it runs in
the interrupt handler about to panic.

## usb-trace.patch

Records the host controller driver's last 48 buffer and pipe events (fill,
execute, channel interrupt, parse, flush, halt, clear, a stray interrupt
ignored, and a control transfer abandoned) in a ring that crashlog keeps in
RTC memory across a panic. After a crash the next boot prints them as
`crashlog: usbtrace` lines, so a crash inside the USB interrupt handler comes
with the sequence of events that led to it. It also reads a buffer's transfer
pointer a second time before the parse assert: if it was present at the first
read and gone at the second, the crash note says so (site 13). The hook is a
weak function, so the stack does not depend on crashlog. Each event costs a
few dozen instructions; the ring is 768 bytes of RTC memory.

## usb-urb-snap.patch

A buffer's transfer pointer has been seen present on one read and gone on the
next, two instructions later, inside the interrupt handler with the driver's
lock held. Nothing in the driver writes it there. When the read the parse
assert makes finds it gone, the driver now puts a raw snapshot into the trace
ring before the assert fires (site 14, printed as hex): the buffer's address,
the pointer seen before, one more read to see whether it came back, the CPU
cycles between the reads, the 52 bytes around the buffer, the transfer it
held and its first three descriptors. The crash note says site 14. A run of
words overwritten in a transfer-like pattern points at a DMA write out of
bounds; a single word that reads back correctly on the next read points at
the hardware. Pointers are followed only into RAM, and it only copies.

## usb-urb-once.patch

The snapshot above never fired: each time, the pointer read as present on
the last check and as gone on the very next load, which was the assert's own
read of the field. So the parse now reads the pointer once and uses only that
copy. Before the parse reads the buffer, and again after, the field is
compared with the copy. If it changed and the copy is still that pipe's
transfer in flight (its owner is the pipe and its state is in flight), the
field is put back and the transfer completes as normal: the board keeps
running instead of restarting. A copy that does not pass that check asserts,
as before (crash note site 15).

Each time it puts one back, the driver writes the snapshot into the trace
ring (`raw05` or `raw06` for the check before or after the parse, otherwise
the same slots as above) and then holds the ring: no more events are
recorded until the UPS task has printed it (`usb_host_trace_resume()`). The
UPS task logs a warning and the ring as `crashlog: usbtrace` lines, and a
board with release candidates on uploads its log.

Interrupt IN transfers that ended past their first packet (stop index 2 or
more) are counted (`usb_host_intr_multi_pkt_events()`), and for those the
buffer block and the 16 bytes either side are copied at the start of the
parse. If the pointer then changes, that earlier copy goes into the snapshot
too (`raw08`: cycle count at the copy and cycles until the change;
`raw18`-`raw1c`: the copied words, laid out as `raw10`-`raw14`), so the two
can be compared word by word. Both counts are on the Debug card and in the
diagnostics.

## usb-parse-soft.patch

When a transfer finishes, the driver reads back each of its descriptors: the
status the controller wrote and the bytes left. ESP-IDF asserts on every one
of those checks, inside the USB interrupt handler, so one transfer whose
descriptors read differently from what the driver expects restarts the board.
The asserts share one call in the compiled code, so a crash report cannot
say which of them fired.

For control and interrupt transfers the patch ends that one transfer instead.
A control transfer comes back failed (`USB_TRANSFER_STATUS_ERROR`, no bytes).
An interrupt IN transfer comes back complete with no data, so the next report
is asked for as usual and the UPS is still read by polling in between. Bulk
and isochronous transfers, which this board does not use, keep IDF's asserts.

Each one is counted (`usb_host_parse_odd_events()`) and written to the trace
ring as `raw4N`, where N is the check: 1 control status, 2 control length,
3 interrupt stop index past the list, 4 a packet before the short one, 5 the
short packet, 6 a packet of a full transfer, 7 its last packet, 8 an OUT
packet. The three words are the stop index, descriptor count and descriptor
index (or, for a control transfer, its length); the bytes left; the status.
The ring is then held, and the UPS task logs a warning and the ring as
`crashlog: usbtrace` lines; a board with release candidates on uploads its
log.

## Checking the copy

`tools/test/test_usb_patch.py` checks that the copy is exactly IDF 5.5.6's
component plus these patches (the component's test apps and maintainers file are
left out). The component's `CMakeLists.txt` refuses to build on any other IDF
version.

### Moving to a newer IDF

1. Copy the new IDF's `components/usb` over `firmware/components/usb`, leaving
   out `test_apps`, `host_test` and `maintainers.md`.
2. Apply each patch, in order: `patch -p2 -d firmware/components/usb -i firmware/patches/usb-ep0-abort.patch`,
   then the same with `usb-stray-chan-guard.patch`,
   `usb-halt-error-wake.patch`, `usb-enum-report.patch` and
   `usb-crash-note.patch`, and fix any part that does not apply.
3. Change the version in the component's `CMakeLists.txt` check and in
   `tools/test/test_usb_patch.py`.
4. Regenerate each patch from the copy before it and the copy after it
   (`diff -ruN a/usb b/usb`), and run the test.

If IDF ever gains a public way to abandon a control transfer, drop that patch and
use that instead. If IDF fixes the stray channel interrupt, drop that one; if it wakes a halt
waiter on a channel error, drop the third. With
no patch left, drop the copy.

# lwIP

Four fixes from upstream lwIP (https://github.com/lwip-tcpip/lwip) that no
ESP-IDF release carries yet. Each patch file starts with what it fixes and the
upstream commit. They apply in this order, to IDF 5.5.6's lwip component (the
paths are `a/lwip/<path in the component>`, so `patch -p2 -d <lwip component>`):

1. `lwip-tcp-fin-copy-window.patch` (upstream 777e6d40d): a FIN taken from the
   out-of-order queue after the segment was trimmed to the receive window
   underflowed the window, an assert and restart that any TCP peer could cause.
2. `lwip-tcp-optbyte-bound.patch` (3d896ba0a): reading a TCP option's length
   byte at the end of the options read past them.
3. `lwip-tcp-syn-rcvd-seqno.patch` (6a3a94420, less a whitespace-only hunk):
   the ACK that completes a handshake is checked against the receive window.
4. `lwip-nd6-ptb-min-mtu.patch` (d08f4773e and 3d1c9bff5): an ICMPv6 Packet Too
   Big below IPv6's minimum MTU of 1280 is dropped. A forged one could make
   IPv6 fragmentation loop for ever on the network thread.

Upstream 3b94c1abb (trim an out-of-window segment before queuing it out of
order) is not carried: IDF's lwIP trims such a segment when it leaves the
queue (its `ESP_LWIP` block in `tcp_receive()`), which already keeps the
window from underflowing.

Only the changed files are carried, not the component: `firmware/lwip-patched`
holds IDF 5.5.6's `tcp_in.c` and `nd6.c` with the patches applied, and
`lwip-patched.cmake` (included from `firmware/CMakeLists.txt` after
`project()`) swaps them into IDF's own lwip library in place of the originals.
Same library, compile options, include paths and object names, so nothing else
about the build changes. It pins each IDF original by SHA-256 and stops the
build on any other IDF.

`tools/test/test_lwip_patch.py` checks that the copies are exactly IDF 5.5.6's
files plus these patches, that the pins match, that the fixed lines are there,
and that each firmware build directory compiles the copies.

### Moving to a newer IDF

1. Check which of the four the new IDF's lwIP already has, and drop those
   patches (and from the list in `tools/test/test_lwip_patch.py`).
2. Copy the new IDF's `components/lwip/lwip/src/core/tcp_in.c` and
   `components/lwip/lwip/src/core/ipv6/nd6.c` into `firmware/lwip-patched`
   (same paths), and apply the remaining patches in order with
   `patch -p2 -d firmware/lwip-patched -i firmware/patches/<patch>`.
3. Put the new originals' SHA-256 in `lwip-patched.cmake`, change the version
   in the test, regenerate the patches from the files before and after, and run
   the test. With no patch left, delete `firmware/lwip-patched` and its
   `include()`.
