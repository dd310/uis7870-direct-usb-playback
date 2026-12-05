# How it works

The module builds on a hi-fi output path that the ROM already has. The volume warning, install and removal are in the
[README](../README.md).

## The ROM's own hi-fi path

The Unisoc ROM already contains a bit-perfect output path, in `libaudiopolicymanagercustom.so`.
`AudioPolicyManagerCustomWhaleImpl::isHifiEnable()` reads `persist.vendor.audio.hifi_enabled`. When it is set,
`getHifiOutputForDevices()` sends music tracks (linear PCM, 44.1 kHz and up, normal playback mode) to a
`DIRECT | DIRECT_PCM` output (flags `0x2001`), which bypasses AudioFlinger's mixer and resampler. The direct output is
recycled when the next track has a different sample rate: the old output closes and a new one opens at the new rate.

On stock firmware this path is not used for USB. The property is unset, and the USB audio policy file
(`/odm/etc/audio/usb_audio_policy_configuration.xml`, which takes precedence over the copy in `/vendor/etc`) has no
direct output for USB. The module sets the property and, at each boot, mounts its own policy file over that path. The
original file is left untouched.

The direct path is enabled by the hi-fi property together with Unisoc's policy, which decides per track. The policy
file also carries a `usb_device direct_pcm` port, but this ROM's policy never selects it: both the mixer output and
the direct output are opened from the `usb_device output` port.

Enabling the path alone is not enough on this hardware. Two further changes, the `libalsautils.so` patch and the
shim, prevent a system freeze and refused formats. A third, the policy library patch, is not needed for the path
itself; it lets a second player get its own direct output while the first one is paused.

## The `libaudiopolicymanagercustom.so` patch

Unisoc's `getHifiOutputForDevices()` keeps one direct slot. Stock, it counts any open `DIRECT_PCM` output as "in use",
even when its player has paused, so a paused player keeps the one direct slot and a second player cannot get a direct
output of its own.

The module patches 16 bytes of the 64-bit `/system/lib64/libaudiopolicymanagercustom.so` (file offset 0x255f4, in
`getHifiOutputForDevices()`). The patched code reads the output's active-client list, and an output with no active
client is skipped instead of counted as "in use". Only outputs with an active client hold the slot.

The patched file is made on the device at install time, from the device's own file. The installer checks the SHA-256
of the whole file before and after patching, and the boot script checks it again. It is mounted with a bind mount,
after the policy XML. Magic mount runs after the boot script, so a bind mount lets the boot script verify the live
file before audioserver starts. On any mismatch the module unmounts everything it mounted and disables itself, and the
stock file stays in place.

The policy XML's `usb_device output` port is set to `maxOpenCount="5" maxActiveCount="5"`. The mixer outputs count
against the same limit as the direct outputs. With a lower limit the policy would release a mixer output, the one
navigation prompts use, to make room, and prompts would be left without a USB output.

Why 5 and not 4: on this ROM every USB request, tones included, goes through the policy's direct-output path, which
never reuses an open output, so each prompt opens a mixer output of its own while a slot is free (at 192 kHz, float).
Mixers fill the slots and stay until standby or until a music start finds the profile full and releases the lowest
mixer, so prompts, not only players, use up slots. With 4 slots, three music tracks held at once (three players, or
two players plus Android Auto's output) can leave prompts without a USB output; with 5 it takes four. The policy then
releases the last mixer, and the next prompt opens a new one once a direct output has closed. This comes from a
reading of the policy library and the car logs; the 5/5 limit is in effect on the device, but the case that fills it
(four music tracks held at once) has not been tested.

## The `libalsautils.so` patch

The USB audio HAL runs in a 32-bit process, `android.hardware.audio.service`. When it opens an output, the stock
`/vendor/lib/libalsautils.so` calls `proxy_scan_rates()`. That function test-opens the USB device at every rate in its
table, starting at 384 kHz, while audioserver holds its global locks. On this hardware the probe can stall the USB
host controller (`xhci_configure_endpoint`) and freeze the system.

At install time the module patches the device's own 32-bit `libalsautils.so`, verifying the SHA-256 of the whole file
before and after the patch. The patch makes `proxy_scan_rates()` return -1 straight away, which means "no valid
index", so its stock test opens never run, and it caps the rate table at 192 kHz. The caller then skips its rate
limiting. If the stock HAL could read the DAC's profile, the rate the player asked for is kept, so nothing gets
resampled; if it could not read it, the stream keeps the stock default rate instead of being limited to 0.

## The USB HAL shim

AudioFlinger's direct output performs no format conversion. A device that accepts only `S32_LE` therefore rejects
tracks in the formats players actually use: float (for example ExoPlayer-based players) or 16-bit (most streaming
apps). The failure shows up as `BAD_VALUE` (-22).

The module replaces `/vendor/lib/hw/audio.usb.default.so` with a small 32-bit C wrapper,
[`tools/usb_hal_shim.c`](../tools/usb_hal_shim.c). The wrapper loads the unmodified stock HAL, which the installer
copies from the device as `audio.usb.orig.so`.

If the USB device supports 32-bit PCM, the shim also advertises 16-bit, 24-bit packed and float, at the same sample
rates. The device is opened as `S32_LE` at the requested rate, and samples are converted on write. 32-bit passes
through unchanged. 16-bit and 24-bit are shifted into the high bits, which is exact. Float is scaled to 32-bit
integers, which is exact for any float derived from 16- or 24-bit audio.

The stock HAL aborts when asked to open float directly, so the shim asks it for 32-bit in place of float and reports
the client's format back to AudioFlinger. On devices that do not use `S32_LE`, everything passes through unchanged.

### Prompt mixing

The USB device has a single playback substream. While music holds it, prompts on the normal mixer output would fail
with `EBUSY`. The shim sees both streams, so it can share the device between them.

With no prompt active, music takes the bit-perfect path with no mixing. When a prompt starts, the shim buffers 40 ms
of it and fades the music to about -10.5 dB (the fade takes about 10 ms). It then adds the prompt, resampled to the
music's rate and at about -3 dB, on top, so the sum stays within full scale. After the prompt ends, the music holds
for 150 ms and fades back up over about 100 ms. The USB device stays open throughout.

If the music is paused (for example, a spoken-word app pausing for the prompt), the prompt takes over the device
directly, keeping its first words (on 32-bit hardware). When the music resumes, it takes the device back.

If an app keeps a constant low-level signal on the mixer instead of true silence, the music stays ducked until that
app stops.

### Handover rules

- The prompt stream takes the device only when the music stream is outside its write call and its last write ended
  at least 250 ms earlier. A write that is still in progress counts as playing, never as paused. This includes a
  write that reopens the PCM, which takes about 128 ms.
- Until then, prompt audio waits in a ring buffer of 131072 frames (682 ms at 192 kHz, the highest rate the patched
  rate table allows). On takeover the shim writes out whatever the ring holds first, so the opening words are kept.
  Sound waiting in the ring takes the device at the 250 ms mark even when only silence follows it, so a short first
  sound plays about 250 ms late and is never lost. The same holds when the music stream is stopped or closed while
  prompt audio waits in the ring. A waiting tail is dropped only when the prompt stream sent no sound for more than
  300 ms before the takeover (it stopped writing, or the music stream was released long before), or when the music
  resumes on its own after such a pause: a stale prompt tail is never played over resumed music.
- When the music resumes, it takes the device back. The prompt stream then goes to the ring again, and does not take
  the device again until the music has been idle for 250 ms. Without this rule the two streams could swap the device
  back and forth every ~128 ms and nothing would play.
- A second mixer output is treated like a prompt. While a mixer output owns the device (Android Auto's music output,
  or the output a previous prompt left holding it), another mixer output's sound is mixed into the owner the same way
  a prompt is mixed over a direct stream. It takes the device only at the owner's 250 ms idle mark, logging `MIXER
  preempting idle <DIRECT|MIXER> via standby() (idle_ms=N ring=N)`, or at once after the owner's release (no line
  then). Without this rule two mixer outputs swapped the device every ~128 ms, and the head unit's own prompt was
  silent while Android Auto's music played, for the whole prompt plus the 3 s standby delay (about 17-18 s). Tone
  first, then Android Auto: while the tone's output holds the device, the Android Auto music is mixed into it at 0.70
  until the tone's output goes to standby.
- The ring has one source at a time (two sources at different rates would clear it on every write). A second mixer
  output sounding while the first sounds is held back and its audio is paced and discarded. It becomes the source
  once the first one's sound has ended, or, at the same rate, while the first one writes silence. Two prompts at once
  at the same rate each play in the other's pauses; while one sounds, the other's words are not heard. At different
  rates the second is held back until the first has ended.
- A DIRECT stream takes the device from another DIRECT stream by the same test: the other stream is outside its write
  call and its last write ended at least 250 ms earlier. Until then its audio is paced and discarded and its position
  keeps advancing. This holds for every DIRECT-to-DIRECT handover (a resume, a rate change within 250 ms of the old
  output's stop). When it takes the device from a current holder (a paused DIRECT, or a mixer output when music
  resumes), it puts that holder in standby and logs `DIRECT preempting previous stream via standby() (ring=N
  diverted=N)`: the frames waiting in the ring, and every frame the new stream has diverted since it was opened. After
  the holder's own standby or close it takes the device without a line. Waiting prompt sound is kept at every such
  handover (the holder paused, in standby or closed) if it was pushed within the last 300 ms, and is mixed into the
  new stream.
- When the music stream goes to standby or is closed, the shim finishes the stock HAL's own close of the device
  before another stream can take it, so the next stream's open does not collide with the close.
- A refused open of an output by the stock HAL is logged by the shim, with the flags, rate, channel mask, format and
  error.

### Outputs opened while the DAC is busy

An output opened while another stream holds the DAC's single PCM cannot read the DAC's profile: the stock HAL reports
no supported-rate list (its stream dump says "Profile is INVALID"). The shim detects this when the output is opened
(a stock rate of 0, or an empty rate list), logs one error line with the stock values and the requested
configuration, and keeps the stream. It reports the requested rate, channels and format to AudioFlinger, with a
period of 10 ms (rounded up to a multiple of 16 frames) and a latency of two periods. A MIXER stream's audio is
diverted until the stream first takes the device, as described above (to the ring, or paced and discarded).

When such a stream first takes the device, the shim reopens the stock stream with the saved open arguments, while the
device's PCM is closed (the previous owner, DIRECT or MIXER, is put in standby first), and the stream continues as a
normal one, promoted to 32-bit where that applies. A MIXER stream takes the device under the rules above; a DIRECT
stream at its first write when a MIXER stream holds the device or nobody does, and from another DIRECT stream under
the DIRECT-to-DIRECT rule. The reopened stock stream must match what was reported (rate, channels, format) and have a
readable profile, else it is closed again and logged. A failed try is followed by the next one at the stream's next
takeover, no sooner than 500 ms later, so that a stream holding the PCM for a moment has let it go; after the third
failed try the stream stays diverted until it is closed.

An output whose profile could not be read is refused with -22 when its open request has no rate, channel mask or
known format. On the head unit such outputs have been seen opened at 44100 Hz only; the shim handles one opened at
any other rate the same way.

## Other changes

The installer sets Android's fixed-volume behaviour for USB devices
(`AudioService_DeviceVolumeBehavior_usb_{device,headset,accessory} = 2` in `Settings.System`). It takes effect after
the first reboot. The volume buttons then no longer change the USB level; the built-in speakers and Bluetooth are
unaffected. Safe Media Volume is lifted for USB (`audio.safemedia.bypass=true`).

The USB period is 10 ms (`ro.vendor.audio.usb.period_us=10000`), giving a 20 ms buffer of two periods. Resampling on
the mixer path uses a higher quality (`af.resampler.quality=7` and the `ro.audio.resampler.psd.*` settings); this only
affects audio that goes through the mixer, as the direct path is never resampled.

The `usb_device output` mixer port in the USB policy has no fixed format profile, so its format follows what the shim
advertises (32-bit where the device supports it). Pinning it to one format breaks the direct path: the policy then
opens the direct output in that format for every client, and every player is refused. The same port carries
`maxOpenCount="5" maxActiveCount="5"` (the stock default is one, which makes the policy close the mixer output as soon
as hi-fi music opens its direct output, leaving navigation prompts without a USB output); the reason for five is under
[the policy library patch](#the-libaudiopolicymanagercustomso-patch).

With DuduOS's launcher setting "Navigation/Audio Mix" off, a prompt mutes the music of a stream on the mixer path
while the prompt plays instead of ducking it (the head unit sends a volume of 0 for the music). The direct path is
untouched. With the setting on, the mixer path ducks, and the direct path dips deeper (the head unit's duck plus the
shim's). This was seen in the car; the setting is the head unit's, not the module's.

No system property is persistent. All properties are set in memory with `resetprop -n` at each boot, after the checks
below have passed, and nothing is written to `/data/property`. The fixed-volume entries in `Settings.System` are
persistent; see [Uninstalling](../README.md#uninstalling).

## Safety checks

At install, the installer compares the SHA-256 of `libalsautils.so`, `audio.usb.default.so` and
`libaudiopolicymanagercustom.so` (the 64-bit one) with the supported versions. `libalsautils.so` may be the stock file,
the file patched by 1.0-r6 (which is what the unit shows while that release is active) or the file this release
patches. `libaudiopolicymanagercustom.so` may be the stock file or the file this release patches (what the unit shows
while this release is active). Any other file stops the install, and so does a patched file that fails its hash
check. The installer also refuses to install while `audio-samplerate-changer` or `audio-misc-settings` is active;
`audio-jitter-silencer` may stay installed.

If `ro.fota.version` is not one of the two tested firmware versions, the installer prints a warning block ("UNTESTED
FIRMWARE") and carries on. The library hash check still decides whether the install goes ahead.

At every boot the module checks the three file hashes. It then mounts the patched `libalsautils.so` and confirms the
mounted file is the patched one; mounts the policy file over `/odm/etc/audio/usb_audio_policy_configuration.xml` and
compares the live file's hash with the one recorded at install (a mismatch or a missing record disables the module);
mounts it also over the copy in `/vendor/etc` where there is one (optional, not checked); mounts the patched
`libaudiopolicymanagercustom.so` and confirms the live file is the patched one; and only then enables hi-fi. If any
checked step fails, the module unmounts every file it mounted and disables itself, and stock audio stays as it was.

A vendor fingerprint that differs from the one recorded at install only warns: it writes a line to logcat and puts a
warning at the start of the module description that Magisk shows. A firmware update that changes other vendor or ODM
files but leaves the three libraries unchanged therefore does not stop the module.

A crash-loop guard increments a counter at each boot and resets it once boot has completed (within about 90 s of the
module's service script) and the audio HAL has then run 30 s under the same process.
After three failed boots in a row, the module disables itself at the next boot. This covers crashes during boot only,
not a failure at playback start. Three consecutive cold boots that lose power within about 30 s after boot completes
can also trigger it. Reinstalling the module resets the counter.

## Android Auto

Android Auto was tried with 1.0-r8 through the Open Headunit app (not the head unit's own carlink app), on the one
tested setup. The DAC stays the USB audio device; the phone's disconnect and reconnect do not detach it. Switching
between Android Auto and a direct-path player and back worked, as did disconnecting the phone.

Android Auto's music does not take the direct path. It plays on a mixer output with flags `0x104` (FAST and RAW),
48 kHz 16-bit, converted to 32-bit by the shim. The policy releases an existing direct output to make room for it. It
is a 48 kHz stream, not a bit-perfect one. Android Auto's own navigation guidance pauses its music; the phone and the
app do this, with a single stream or with separate streams, not the module.

With 1.0-r8 the head unit's own prompt (for example the Maps tone) was silent while Android Auto's music played,
because two mixer outputs were writing at once. 1.0-r9 adds the mixer-to-mixer rule (see [Handover
rules](#handover-rules)). In the car the tone is now heard over Android Auto's music, with no `pcm_is_ready ...
busy` or `start_output_stream failed` lines and the player's `writeMax` around 13-19 ms. Short bursts of StreamHAL
"Operation not permitted" lines still appear at each tone. They come from the stock HAL's position query
(`get_presentation_position`), not from the shim, and are harmless as a log; whether they mark a short dropout under
the duck is not yet known.

## Signal path

```text
Player (16-bit / 24-bit / float / 32-bit, 44.1-192 kHz)
  -> Unisoc hi-fi policy, patched (direct output, flags 0x2001)
  -> AudioFlinger direct output (no mixer, no resampler, 0 dB)
  -> audio.usb.default.so (shim: lossless packing to S32_LE, prompt mixing)
  -> audio.usb.orig.so (stock USB HAL) + patched libalsautils.so (20 ms buffer)
  -> ALSA USB audio -> USB DAC / converter -> amplifier
```
