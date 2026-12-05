# Verifying bit-perfect output

Two ways to check the output: a quick look with adb, and a diagnostic build that measures bit-perfect delivery and
late writes.

## A quick check during playback

Run this from PowerShell while something plays over USB:

```powershell
(@'
cat /proc/asound/card*/pcm0p/sub0/hw_params 2>/dev/null | grep -E "format|rate|period_size|buffer_size"
dumpsys media.audio_flinger | grep -v "^-" | grep -E "Output thread|Sample rate|HAL format|flags 0x2001|Stream volumes|underruns|Tracks of which" | head -n 20
dumpsys audio | grep -A 3 -i mFixedVolumeDevices
#
'@ -replace "`r", "") | adb shell su
```

The hardware parameters should show `format: S32_LE` and a `rate` matching the track (44100, 48000, 88200, 96000,
176400 or 192000), with about 10 ms periods and a 20 ms buffer (for example 448 / 896 frames at 44.1 kHz). The USB
output thread should be `DIRECT` with flags `0x2001`, and the music stream volume `3:0` (0 dB). `mFixedVolumeDevices`
should contain `0x2000`, `0x4000` and `0x4000000` (USB accessory, USB device, USB headset).

## The diagnostic build

`uis7870-usb-direct-hifi-diag.zip` is a separate build for measuring, not for everyday use. It is the same module
(version `1.0-r10-diag`, description starting "DIAGNOSTIC BUILD:") with the same shim plus two checks, on 32-bit
(`S32_LE`) hardware only, that log to logcat under the tag `usb_hifi_shim`. Both see only the writes of the stream
that holds the DAC. The normal build contains none of this code and does not depend on it.

The bit-perfect check computes the CRC-32 of the S32 bytes the shim hands to the stock HAL's write for the owning
stream. After at least half a second of all-zero frames, the next non-zero frame opens a window of 131072 frames; when
the window is full it logs `diag bitperfect: crc=<hex> frames=131072 rate=<Hz> kind=<DIRECT|MIXER> overlay=<yes|no>`.
Half a second of all-zero frames inside a window drops it without a line (playback restarted) and arms the next one.

The late-write check counts, in continuous playback, a write that starts later than 1.5 times its yardstick after the
previous one ended, or takes longer than 1.5 times its yardstick. The yardstick is the write's own duration or the
stream's HAL buffer (one period), whichever is longer, as a short write may block for a whole period. A gap of 250 ms
or more is a pause, not a late write. It logs at most one line per second, `diag late writes: count=<n>
worst_gap_ms=<n> worst_write_ms=<n> kind=<DIRECT|MIXER> rate=<Hz>`, and nothing when nothing was late.

To build it, see [building.md](building.md#the-diagnostic-build). The build writes
`uis7870-usb-direct-hifi-diag.zip` beside the repository. It has the same module id and version code as the normal
zip: install it from Magisk and reboot. The way back is to install the normal zip and reboot (not yet tried on the
unit).

## The bit-perfect test

1. `py tools/make_bitperfect_test.py <folder>` writes three stereo WAV files (1 s silence, 131072 frames of seeded
   noise, 1 s silence): 16-bit 44.1 kHz, 24-bit 96 kHz and 24-bit 44.1 kHz. It prints the CRC each must give.
2. Copy them to the head unit and play each one from the start, with no prompt and no other sound (a prompt or its
   duck changes the bytes), with the amplifier turned down: the noise peaks at about -30 dBFS.
3. Read the line with `adb logcat -d -s usb_hifi_shim`, right after each test file. Pass: the same `crc` as the
   generator printed, the file's `rate`, and `overlay=no`. `frames=` is always 131072, the constant, so it is not a
   criterion.

Another CRC means the audio was resampled, changed in gain, dithered or processed on its way, without saying where. A
matching CRC proves no resampling, gain, dither or processing up to the stock HAL's write; it does not prove delivery
to the DAC (the late-write lines and a recording cover that). No line at all means the DAC does not run at 32-bit,
the stream did not hold the DAC, the leading silence was not digital zero, was under 0.5 s at the DAC, or the window
was dropped by 0.5 s of zeros. The CRC is of the S32 stream (a 16-bit sample shifted left by 16, a 24-bit sample by
8), which the expected values already account for.

Read the late-write lines during plain playback with `adb logcat -d -s usb_hifi_shim`.

## Reading the diagnostic build

The shim logs `diagnostic build` once, when the audio HAL first opens the USB module, right after the line `Loaded
stock USB Audio HAL from ...`. On the test unit it was not in the log right after boot, so do not rely on it: the
reliable check is the version `1.0-r10-diag` shown in Magisk.

On any stream a stall of 250 ms or more counts as a pause, not as a late write, so the late-write log does not
report it (a recording of the analog output covers it). A seek, a short pause or a track change shorter than 250 ms
on a DIRECT stream shows as late writes: read the lines against what was done on the player at that time.

A summary still pending when the stream goes to standby or closes is not logged, so the last late writes before a
stop can be missing from the log.
