# Limitations and test coverage

What has been tested, what has not, and where the module stops. How the pieces work is in
[how-it-works.md](how-it-works.md).

## What has been tested

Playback, prompt mixing, the stream handovers (the deferred reopen included), standby and resume, and the install over
the previous release were tested in the car on one XMOS-based device with 1.0-r7.

The 1.0-r8 changes (the policy library patch, the 4/4 limit and the rule between two direct players) were tested in
the car on 2026-12-04: the install over r7; a paused player holding its direct output while a second player played on
its own direct output, with the handover between them (three round trips); prompts over music and with both players
paused; sample-rate changes with the old outputs closing; a third player with a prompt over it; standby and resume;
and Android Auto music, switching to a direct player and back, and disconnecting the phone.

The 1.0-r9 changes (the rule between two mixer outputs, the 5/5 limit and the diagnostic build) were tested in the car
on 2026-12-04: the install over r8 and of the diagnostic build over r9; sample-rate changes, prompts over music and a
second player; the head unit's tone over Android Auto's music, now heard; and the bit-perfect test, where all three
test files gave their expected CRC on a direct output, with no late writes logged.

1.0-r10 is a clean-up of 1.0-r9 with the same behaviour apart from one fix on an error path (a failed buffer
allocation no longer stalls the reported position); it is not yet device-tested.

Not tested: two players playing at once, switching while a prompt plays during a route, unplugging the DAC, the full
uninstall and the recovery steps, the case that fills the 5/5 limit, and whether a gapless change of sample rate is
bit-exact (below). Other DACs, other firmware, CarPlay, and Bluetooth audio or calls handled by the head unit are
untested.

## Known limits

Neither this repository nor the zip contains firmware files or vendor binaries. The installer takes the stock HAL,
`libalsautils.so` and `libaudiopolicymanagercustom.so` from the device itself.

The shim is written for DACs that take 32-bit samples, like the PO100. On DACs that take only 16-bit, or any other
non-32-bit hardware, direct playback passes through unchanged and prompt mixing is switched off. While music holds
the device, the shim discards prompt audio, so prompts are not heard during music, and a prompt right after a pause
can lose up to its first 250 ms.

When music starts during a prompt, the USB device closes and reopens at the music's format (about 128 ms), so the
prompt has a brief gap; the rest of it is mixed over the music.

Players that send 16-bit (for example Tidal on Android 13 outside its own USB exclusive mode) still play at the
track's native rate through the direct path. Players that send float keep full 24-bit depth.

## Gapless playback across sample rates

This concerns one player. When a player prepares the next track while the current one is still playing (gapless
playback) and the next track has another sample rate, the ROM's policy sees the direct output still in use and opens
a mixer output at the new track's rate instead (seen once in the car, with Symfonium). By the code as read, not yet
confirmed in the car, that track then stays on the mixer for its whole length and starts late by about a quarter
second or more, while the direct output finishes (the 250 ms rule in [how-it-works.md](how-it-works.md#handover-rules)).
Stock Android's mixer leaves such a track unchanged only if it is the one track on that mixer, at unity volume, with
no effect attached; this ROM also lowers music on a mixer output while a system sound plays on it. Whether the
mixer path is bit-exact on this ROM has not been measured yet. The same track started from stop goes to the direct
path, and switching gapless playback off in the player should avoid the case (not yet tested).

## Overlapping players

The handover rules are in [how-it-works.md](how-it-works.md#handover-rules). In short: a track change to another
sample rate keeps the mixer output, so prompts keep working, and a second player started while the first plays goes to
the mixer output and is mixed over the ducked music like a prompt. If two players that both hold a direct output play
at once, only the one holding the DAC is heard; the other waits, its audio discarded while its position keeps
advancing, until the first has been paused for 250 ms. A player taking the DAC from a paused one loses its first
moments until then.

A player whose output is opened while the DAC is busy and cannot read its profile still uses the deferred reopen
described in [how-it-works.md](how-it-works.md#outputs-opened-while-the-dac-is-busy): if three tries of the reopen,
at least 500 ms apart, fail, that output stays silent.

The shim guarantees that no other stream takes the device from a direct stream that is still writing. One case
remains: with four music tracks held at once (players, or players plus Android Auto's output), the policy may release
the last mixer output. Prompts then have no USB output until a direct output closes, and the next prompt opens a new
mixer (see [the policy library patch](how-it-works.md#the-libaudiopolicymanagercustomso-patch)).
