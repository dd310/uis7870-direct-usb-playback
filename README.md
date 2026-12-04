# UIS7870 USB Direct Hi-Fi

A Magisk module for Unisoc UIS7870 head units (DUDU7 / DUDU7870, Android 13). It provides system-wide USB audio with
no resampling, at the source's own sample rate, with the digital volume fixed at 0 dB. The current release is 1.0-r9.

It targets USB DACs and digital converters that feed an external amplifier, where all volume control happens in the
amplifier. The reference device is a non-Pro SMSL PO100 (an XMOS USB-to-S/PDIF converter that accepts only 32-bit
integer samples).

> **Warning: USB volume control is switched off.**
>
> - USB audio output is fixed at full digital level (0 dB). The head unit's volume buttons and slider do not change
>   it.
> - This applies to **every** USB audio device, USB-C headphones included. Safe Media Volume is switched off for USB
>   as well.
> - **Turn the amplifier down before the first playback**, and whenever a different USB device is connected.
> - Disabling the module in Magisk does not undo this. The fixed-volume setting stays until the module is uninstalled
>   (see "Uninstalling").

## At a glance

| | |
|---|---|
| **Tested hardware** | One device only: an XMOS-based SMSL PO100 that accepts only 32-bit samples. Other DACs are untested. |
| **Prompt mixing** | Works only on 32-bit hardware. Elsewhere playback passes through unchanged, prompt mixing is off: prompt audio is discarded while music plays, and a prompt right after a pause can lose up to its first 250 ms. |
| **Target** | UIS7870 head units (DUDU7 / DUDU7870), Android 13, with the two known audio library versions (see "Installing"). |
| **Requirements** | Root and Magisk. |
| **Flashing** | Nothing is flashed. The module mounts its files at boot and leaves nothing behind once removed, apart from the fixed-volume setting (see "Uninstalling"). |
| **Vendor binaries** | None in this repository or the zip. The installer takes them from the device. |
| **Bluetooth audio and calls** | Untested when the head unit handles them. |
| **Android Auto / CarPlay** | Android Auto through the Open Headunit app was tried with 1.0-r8 (see "Android Auto"). CarPlay and the head unit's own wired CarPlay / Android Auto app (`com.syu.carlink`) are untested: that app probes unknown USB devices when its auto-connect is on, which may detach the DAC from its audio driver (from a code reading, not tested). It was disabled on the test setup. |
| **Where to start reading** | [`tools/usb_hal_shim.c`](tools/usb_hal_shim.c) (the HAL shim), `magisk_usb_direct_hifi/post-fs-data.sh` (boot checks and mounts), `tools/verify_shim_hmi.py` and `tools/build_magisk.py` (build checks). |

> **Disclaimer.** The module has been reviewed thoroughly. Release 1.0-r7 is very well tested on one setup. The 1.0-r8
> changes were tested in the car (see "Limitations"). The 1.0-r9 changes (the rule between two mixer outputs, the 5/5
> limit and the diagnostic build) are desk-tested only and not yet tested in the car. It is still a proof of concept. It changes system audio on a car
> head unit. Use it at your own risk.

## The ROM's own hi-fi path

The Unisoc ROM already contains a bit-perfect output path, in `libaudiopolicymanagercustom.so`:

- `AudioPolicyManagerCustomWhaleImpl::isHifiEnable()` reads `persist.vendor.audio.hifi_enabled`.
- When it is set, `getHifiOutputForDevices()` sends music tracks (linear PCM, 44.1 kHz and up, normal playback mode)
  to a `DIRECT | DIRECT_PCM` output (flags `0x2001`), which bypasses AudioFlinger's mixer and resampler.
- The direct output is recycled when the next track has a different sample rate: the old output closes and a new
  one opens at the new rate.

On stock firmware this path is not used for USB. The property is unset, and the USB audio policy file
(`/odm/etc/audio/usb_audio_policy_configuration.xml`, which takes precedence over the copy in `/vendor/etc`) has no
direct output for USB. The module sets the property and, at each boot, mounts its own policy file over that path (the original file is left untouched).

The direct path is enabled by the hi-fi property together with Unisoc's policy, which decides per track. The policy
file also carries a `usb_device direct_pcm` port, but this ROM's policy never selects it: both the mixer output and
the direct output are opened from the `usb_device output` port.

Enabling the path alone is not enough on this hardware: two further changes, described below, prevent a system
freeze and refused formats. A third, the policy library patch, is not needed for the path itself; it lets a second
player get its own direct output while the first one is paused.

## The `libaudiopolicymanagercustom.so` patch

Unisoc's `getHifiOutputForDevices()` keeps one direct slot. Stock, it counts any open `DIRECT_PCM` output as
"in use", even when its player has paused. A paused player therefore keeps the one direct slot, and a second player
cannot get a direct output of its own.

The module patches 16 bytes of the 64-bit `/system/lib64/libaudiopolicymanagercustom.so` (file offset 0x255f4, in
`getHifiOutputForDevices()`). The patched code reads the output's active-client list, and an output with no active
client is skipped instead of counted as "in use". Only outputs with an active client hold the slot.

- The patched file is made on the device at install time, from the device's own file. The installer checks the
  SHA-256 of the whole file before and after patching, and the boot script checks it again.
- It is mounted with a bind mount, after the policy XML. Magic mount runs after the boot script, so a bind mount lets
  the boot script verify the live file before audioserver starts. On any mismatch the module unmounts everything it
  mounted, disables itself, and the stock file stays in place.
- The policy XML's `usb_device output` port is set to `maxOpenCount="5" maxActiveCount="5"`. The mixer outputs count
  against the same limit as the direct outputs. With a lower limit the policy would release a mixer output, the one
  navigation prompts use, to make room, and prompts would be left without a USB output. Why 5 and not 4: on this ROM
  every USB request, tones included, goes through the policy's direct-output path, which never reuses an open output,
  so each prompt opens a mixer output of its own while a slot is free (at 192 kHz, float). Mixers fill the slots
  and stay until standby or until a music start finds the profile full and releases the lowest mixer, so prompts, not
  only players, use up slots. With 4 slots, three music tracks held at once (three players, or two players plus
  Android Auto's output) can leave prompts without a USB output; with 5 it takes four. The policy then releases the
  last mixer, and the next prompt opens a new one once a direct output has closed. This is from a reading of the
  policy library and the car logs; the 5/5 limit has not been tested in the car.

## The `libalsautils.so` patch

The USB audio HAL runs in a 32-bit process, `android.hardware.audio.service`. When it opens an output, the stock
`/vendor/lib/libalsautils.so` calls `proxy_scan_rates()`. That function test-opens the USB device at every rate in its
table, starting at 384 kHz, while audioserver holds its global locks. On this hardware the probe can stall the USB
host controller (`xhci_configure_endpoint`) and freeze the system.

At install time the module patches the device's own 32-bit `libalsautils.so`. It verifies the SHA-256 of the whole
file before and after the patch. The patch makes two changes:

- `proxy_scan_rates()` returns -1 straight away, which means "no valid index". Its stock test opens never run. The
  caller then skips its rate limiting: if the stock HAL could read the DAC's profile, the rate the player asked for is
  kept, so nothing gets resampled; if it could not read it, the stream keeps the stock default rate instead of being
  limited to 0.
- The rate table is capped at 192 kHz.

## The USB HAL shim

AudioFlinger's direct output performs no format conversion. A device that accepts only `S32_LE` therefore rejects
tracks in the formats players actually use: float (for example ExoPlayer-based players) or 16-bit (most streaming
apps). The failure shows up as `BAD_VALUE` (-22).

The module replaces `/vendor/lib/hw/audio.usb.default.so` with a small 32-bit C wrapper,
[`tools/usb_hal_shim.c`](tools/usb_hal_shim.c). The wrapper loads the unmodified stock HAL, which the installer copies
from the device as `audio.usb.orig.so`. The shim does three things:

- **Advertises more formats.** If the USB device supports 32-bit PCM, the shim also advertises 16-bit, 24-bit packed
  and float, at the same sample rates.
- **Packs samples losslessly into 32-bit.** The device is opened as `S32_LE` at the requested rate, and samples are
  converted on write:
  - 32-bit passes through unchanged;
  - 16-bit and 24-bit are shifted into the high bits, which is exact;
  - float is scaled to 32-bit integers, which is exact for any float derived from 16- or 24-bit audio.

  The stock HAL aborts when asked to open float directly, so the shim always requests 32-bit from it and reports the
  client's format back to AudioFlinger. On devices that do not use `S32_LE`, everything passes through unchanged.
- **Mixes navigation prompts into the direct stream.** The USB device has a single playback substream. While music
  holds it, prompts on the normal mixer output would fail with `EBUSY`. Because the shim sees both streams:
  - With no prompt active, music takes the bit-perfect path, with no mixing.
  - When a prompt starts, the shim buffers 40 ms of it and fades the music to about -10.5 dB (the fade takes about
    10 ms). It then adds the prompt (resampled to the music's rate, at about -3 dB) on top, so the sum stays within
    full scale. After the prompt ends, the music holds for 150 ms and fades back up over about 100 ms. The USB device
    stays open throughout.
  - If the music is paused (for example, a spoken-word app pausing for the prompt), the prompt takes over the device
    directly, keeping its first words (on 32-bit hardware). When the music resumes, it takes the device back.

  The handover between the two streams follows these rules:

  - The prompt stream takes the device only when the music stream is outside its write call and its last write
    ended at least 250 ms earlier. A write that is still in progress counts as playing, never as paused. This
    includes a write that reopens the PCM, which takes about 128 ms.
  - Until then, prompt audio waits in a ring buffer of 131072 frames (682 ms at 192 kHz, the highest rate the patched
    rate table allows). On takeover the shim writes out whatever the ring holds first, so the opening words are
    kept. Sound waiting in the ring takes the device at the 250 ms mark even when only silence follows it, so a
    short first sound plays about 250 ms late and is never lost. The same holds when the music stream is stopped or
    closed while prompt audio waits in the ring. A waiting tail is dropped only when the prompt stream sent no sound
    for more than 300 ms before the takeover (it stopped writing, or the music stream was released long before), or
    when the music resumes on its own after such a pause: a stale prompt tail is never played over resumed music.
  - When the music resumes, it takes the device back. The prompt stream then goes to the ring again, and does not
    take the device again until the music has been idle for 250 ms. Without this rule the two streams could swap
    the device back and forth every ~128 ms and nothing would play.
  - A second mixer output is treated like a prompt. While a mixer output owns the device (Android Auto's music
    output, or the output a previous prompt left holding it), another mixer output's sound is mixed into the owner
    the same way a prompt is mixed over a direct stream. It takes the device only at the owner's 250 ms idle mark (or
    after the owner's release) and then logs `MIXER preempting idle <DIRECT|MIXER> via standby() (idle_ms=N
    ring=N)`. Without this rule two mixer outputs swapped the device every ~128 ms, and the head unit's own prompt
    was silent while Android Auto's music played, for the whole prompt plus the 3 s standby delay (about 17-18 s).
    Tone first, then Android Auto: while the tone's output holds the device, the Android Auto music is mixed into it
    at 0.70 until the tone's output goes to standby.
  - The ring has one source at a time (two sources at different rates would clear it on every write). A second
    mixer output sounding while the first sounds is held back and its audio is paced and discarded. It becomes the
    source once the first one's sound has ended, or, at the same rate, while the first one writes silence. Two
    prompts at once at the same rate: each plays in the other's pauses; while one sounds, the other's words are not
    heard. At different rates: the second is held back until the first has ended.
  - A DIRECT stream takes the device from another DIRECT stream by the same test: the other stream is outside its
    write call and its last write ended at least 250 ms earlier. Until then its audio is paced and discarded and its
    position keeps advancing. This holds for every DIRECT-to-DIRECT handover (a resume, a rate change within 250 ms of
    the old output's stop). It then puts the previous holder in standby and logs `DIRECT preempting previous stream
    via standby() (ring=N diverted=N)`: the frames waiting in the ring, and every frame the new stream has diverted
    since it was opened. Waiting prompt sound is kept at every such handover (the holder paused, in standby or
    closed) if it was pushed within the last 300 ms, and is mixed into the new stream.
  - When the music stream goes to standby or is closed, the shim finishes the stock HAL's own close of the device
    before another stream can take it, so the next stream's open does not collide with the close.
  - A refused open of an output by the stock HAL is logged by the shim, with the flags, rate, channel mask, format
    and error.
  - An output opened while another stream holds the DAC's single PCM cannot read the DAC's profile: the stock HAL
    reports no supported-rate list (its stream dump says "Profile is INVALID"). The shim detects this when the
    output is opened (a stock rate of 0, or an empty rate list), logs one error line with the stock values and the
    requested configuration, and keeps the stream. It reports the requested rate, channels and format to
    AudioFlinger, with a period of 10 ms (rounded up to a multiple of 16 frames) and a latency of two periods. A
    MIXER stream's audio is diverted until the stream first takes the device, as described above (to the ring, or
    paced and discarded). When a stream first takes the device (a MIXER stream under the rules above; a DIRECT stream
    at its first write when a MIXER stream holds the device or nobody does, and from another DIRECT stream under
    the DIRECT-to-DIRECT rule above), the shim reopens the stock stream with the saved open
    arguments, while the device's PCM is closed (the previous owner, DIRECT or MIXER, is put in standby first),
    and the stream continues as a normal one, promoted to 32-bit where that applies. The reopened stock stream must
    match what was reported (rate, channels, format) and have a readable profile, else it is closed again and logged.
    A failed try is followed by the next one at the stream's next takeover, no sooner than 500 ms later, so that a
    stream holding the PCM for a moment has let it go; after the third failed try the stream stays diverted until
    it is closed. An output whose profile could not be read is refused with -22 when its open request has no rate,
    channel mask or known format. On the head unit such outputs have been seen opened at 44100 Hz only; the shim
    handles one opened at any other rate the same way.

  If an app keeps a constant low-level signal on the mixer instead of true silence, the music stays ducked until that
  app stops.

## Other changes

- **Fixed 0 dB USB volume.** The installer sets Android's fixed-volume behaviour for USB devices
  (`AudioService_DeviceVolumeBehavior_usb_{device,headset,accessory} = 2` in `Settings.System`). It takes effect
  after the first reboot. The volume buttons then no longer change the USB level; the built-in speakers and Bluetooth
  are unaffected.
- **No Safe Media Volume limit on USB** (`audio.safemedia.bypass=true`).
- **A 10 ms USB period** (`ro.vendor.audio.usb.period_us=10000`), giving a 20 ms buffer of two periods.
- **Higher-quality resampling on the mixer path** (`af.resampler.quality=7` and the `ro.audio.resampler.psd.*`
  settings). This only affects audio that goes through the mixer; the direct path is never resampled.
- **A dynamic mixer output in the USB policy.** The `usb_device output` mixer port has no fixed format profile, so
  its format follows what the shim advertises (32-bit where the device supports it). Pinning it to one format
  breaks the direct path: the policy then opens the direct output in that format for every client, and every player
  is refused.
- **Room for the mixer outputs and several direct outputs.** The same port carries `maxOpenCount="5"
  maxActiveCount="5"`, so up to five mixer and direct outputs together can be open from it at once (see "The
  `libaudiopolicymanagercustom.so` patch"). With the default of one, Unisoc's policy closes the mixer output when
  hi-fi music opens its direct output from the same profile, and navigation prompts are left without a USB output.
- **Mixer-path mute.** With DuduOS's launcher setting "Navigation/Audio Mix" off, a prompt mutes the music of a
  stream on the mixer path while the prompt plays instead of ducking it (the head unit sends a volume of 0 for the
  music). The direct path is untouched. With the setting on, the mixer path ducks, and the direct path dips deeper
  (the head unit's duck plus the shim's). Seen in the car; the setting is the head unit's, not the module's.
- **No persistent system properties.** All properties are set in memory with `resetprop -n` at each boot, after the
  checks below have passed. Nothing is written to `/data/property`. (The fixed-volume entries in `Settings.System`
  are persistent; see "Uninstalling".)

### Safety checks

- **At install:** the installer compares the SHA-256 of `libalsautils.so`, `audio.usb.default.so` and
  `libaudiopolicymanagercustom.so` (the 64-bit one) with the supported versions. `libalsautils.so` may be the stock
  file, the file patched by 1.0-r6 (which is what the unit shows while that release is active)
  or the file this release patches. `libaudiopolicymanagercustom.so` may be the stock file or the file this release
  patches (what the unit shows while this release is active). Any other file stops the install; a patched file that
  fails its hash check stops it too. It also refuses to install while
  `audio-samplerate-changer` or `audio-misc-settings` is active. `audio-jitter-silencer` may stay installed.
- **Firmware name:** if `ro.fota.version` is not one of the two tested firmware versions, the installer prints a
  warning block ("UNTESTED FIRMWARE") and carries on. The library hash check above still decides whether the install
  goes ahead.
- **At every boot:** the module checks the three file hashes. It then mounts the patched `libalsautils.so` and
  confirms the mounted file is the patched one, mounts the policy file over
  `/odm/etc/audio/usb_audio_policy_configuration.xml` and compares the live file's hash with the one recorded at
  install (a mismatch or a missing record disables the module), mounts it also over the copy in `/vendor/etc` where
  there is one (optional, not checked), mounts the patched `libaudiopolicymanagercustom.so` and confirms the live
  file is the patched one, and only then enables hi-fi. If any checked step fails, the module unmounts every file it
  mounted and disables itself; stock audio stays as it was. A vendor fingerprint that differs from the one recorded at
  install only warns: it writes a line to logcat and puts a warning at the start of the module description that
  Magisk shows. A firmware update that changes other vendor or ODM files but leaves the three libraries unchanged
  therefore does not stop the module.
- **Crash-loop guard:** a counter is incremented at each boot and reset once the audio HAL has run for 30 s after
  boot. After three failed boots in a row, the module disables itself at the next boot. This covers crashes during
  boot only, not a failure at playback start. Three consecutive cold boots that lose power within about 30 s after
  boot completes can also trigger it. Reinstalling the module resets the counter.

## Android Auto

Tried with 1.0-r8 through the Open Headunit app (not the head unit's own carlink app), on the one tested setup:

- The DAC stays the USB audio device; the phone's disconnect and reconnect do not detach it.
- Android Auto's music does not take the direct path. It plays on a mixer output with flags `0x104` (FAST and RAW),
  48 kHz 16-bit, converted to 32-bit by the shim. The policy releases an existing direct output to make room for it.
  It is a 48 kHz stream, not a bit-perfect one.
- Android Auto's own navigation guidance pauses its music. This is done by the phone and the app, with a single stream
  or with separate streams; it is not the module.
- With 1.0-r8 the head unit's own prompt (for example the Maps tone) was silent while Android Auto's music played:
  two mixer outputs were writing at once. 1.0-r9 adds the mixer-to-mixer rule (see "The USB HAL shim"); it has not
  been tested in the car yet. The check: play Android Auto music, fire the head unit's tone, and expect the tone to be
  heard, no `pcm_is_ready ... busy` or `start_output_stream failed` lines, no StreamHAL "Operation not permitted"
  lines, and the player's `writeMax` around 13-19 ms.
- Switching between Android Auto and a direct-path player and back worked, as did disconnecting the phone.

## Diagnostic build

`uis7870-usb-direct-hifi-diag.zip` is a separate build for measuring, not for everyday use. It is the same module
(version `1.0-r9-diag`, description starting "DIAGNOSTIC BUILD:") with the same shim plus two checks in logcat (tag
`usb_hifi_shim`). The normal build contains none of this code and does not depend on it.

- **Bit-perfect check.** The shim computes the CRC-32 of the S32 bytes it hands to the stock HAL's write for the owning
  stream. After at least half a second of all-zero frames, the next non-zero frame opens a window of 131072 frames;
  when the window is full it logs `diag bitperfect: crc=<hex> frames=131072 rate=<Hz> kind=<DIRECT|MIXER>
  overlay=<yes|no>`. Half a second of all-zero frames inside a window drops it without a line (playback restarted)
  and arms the next one.
- **Late writes.** In continuous playback, a write that starts later than 1.5 times its yardstick after the previous
  one ended, or takes longer than 1.5 times its yardstick, is counted; the yardstick is the write's own duration or
  the stream's HAL buffer (one period), whichever is longer, as a short write may block for a whole period. A gap of
  250 ms or more is a pause, not a late write. At most one line per second: `diag late writes: count=<n>
  worst_gap_ms=<n> worst_write_ms=<n> kind=<DIRECT|MIXER> rate=<Hz>`; nothing is logged when nothing was late.

Build it (the normal build is the same without `--diag`; each packaging step refuses the other build's shim):

```powershell
py tools/build_usb_shim.py --diag
py tools/verify_shim_hmi.py
py tools/build_magisk.py --diag --audio-dump <path to an extracted ROM dump>
```

This writes `uis7870-usb-direct-hifi-diag.zip` beside the repository. It has the same module id and version code as
the normal zip: install it from Magisk and reboot. The way back is to install the normal zip and reboot (not yet tried
on the unit).

The bit-perfect test:

1. `py tools/make_bitperfect_test.py <folder>` writes three stereo WAV files (1 s silence, 131072 frames of seeded
   noise, 1 s silence): 16-bit 44.1 kHz, 24-bit 96 kHz and 24-bit 44.1 kHz. It prints the CRC each must give.
2. Copy them to the head unit and play each one from the start, with no prompt and no other sound (a prompt or its
   duck changes the bytes), with the amplifier turned down: the noise peaks at about -30 dBFS.
3. Read the line with `adb logcat -d -s usb_hifi_shim`, right after each test file. Pass: the same `crc` as the generator
   printed, the file's `rate`, `overlay=no` (`frames=` is always 131072, the constant, so it is not a criterion).
   Another CRC means the audio was resampled, changed in gain, dithered or processed on its way, without saying
   where. A matching CRC proves no resampling, gain, dither or processing up to the stock HAL's write; it does not
   prove delivery to the DAC (the late-write lines and a recording cover that). No line at all means the leading
   silence was not digital zero, was under 0.5 s at the DAC, or the window was dropped by 0.5 s of zeros. The CRC
   is of the S32 stream (a 16-bit sample shifted left by 16, a 24-bit sample by 8), which the expected values
   already account for.

Read the late-write lines during plain playback with `adb logcat -d -s usb_hifi_shim`.

Notes on reading the diagnostic build:

- At the first device open it logs `diagnostic build`: `adb logcat -d -s usb_hifi_shim` right after boot
  shows that the diagnostic shim is the one loaded (the line is logged once, at the HAL's first load, and can rotate
  out of the buffer later; `1.0-r9-diag` in Magisk says the same).
- On a DIRECT stream a stall of 250 ms or more counts as a pause, not as a late write: the late-write log does not
  report it (a recording of the analog output covers it).
- On a DIRECT stream a seek, a short pause or a track change shorter than 250 ms shows as late writes: read the lines
  against what was done on the player at that time.
- A summary still pending when the stream goes to standby or closes is not logged: the last late writes before a
  stop can be missing from the log.

## Signal path

```text
Player (16-bit / 24-bit / float / 32-bit, 44.1-192 kHz)
  -> Unisoc hi-fi policy, patched (direct output, flags 0x2001)
  -> AudioFlinger direct output (no mixer, no resampler, 0 dB)
  -> audio.usb.default.so (shim: lossless packing to S32_LE, prompt mixing)
  -> audio.usb.orig.so (stock USB HAL) + patched libalsautils.so (20 ms buffer)
  -> ALSA USB audio -> USB DAC / converter -> amplifier
```

## Installing

> **Lower the amplifier volume first.** See the warning at the top: USB output is fixed at full digital level.

1. Requirements: a rooted DUDU7 / DUDU7870 (UIS7870, Android 13) with Magisk. Supported firmware:
   `DUDU7870_2611061606_2610131140` and `DUDU7870_2611181128_2611161038`, which have identical audio libraries. On any
   other firmware the installer prints an untested-firmware warning. If the libraries differ there, the hash check
   refuses the install. The installer also accepts the stock or the already patched (1.0-r8 or 1.0-r9)
   `libaudiopolicymanagercustom.so`; any other version aborts the install.
2. Keep **Settings → USB Audio Output (Beta)** enabled (`persist.lsec.usb_audio=true`).
3. Uninstall `audio-samplerate-changer` and `audio-misc-settings` if present. `audio-jitter-silencer` may stay.
4. Install `uis7870-usb-direct-hifi.zip` from Magisk (Modules → Install from storage) and reboot.
5. In the player, use normal Android output, with the app's own USB exclusive mode off. For bit-perfect output, also
   disable the app's EQ and ReplayGain.

## Uninstalling

Disabling the module in Magisk stops the shim and the mounts, but the fixed-volume setting stays in
`Settings.System`, so USB stays at full level. To return fully to stock:

1. Uninstall the module in Magisk.
2. Reboot, then wait about 20 seconds after the launcher appears. The cleanup script removes the volume settings once
   boot has completed.
3. Reboot again.
4. Check from PowerShell:

```powershell
(@'
settings get system AudioService_DeviceVolumeBehavior_usb_headset
getprop persist.vendor.audio.hifi_enabled
#
'@ -replace "`r", "") | adb shell su
```

The expected output is `null`, then `false` (or an empty line). If the first line still shows `2`, delete the
settings manually and reboot once more:

```powershell
(@'
settings delete system AudioService_DeviceVolumeBehavior_usb_device
settings delete system AudioService_DeviceVolumeBehavior_usb_headset
settings delete system AudioService_DeviceVolumeBehavior_usb_accessory
resetprop -p --delete persist.vendor.audio.hifi_enabled
#
'@ -replace "`r", "") | adb shell su
```

The `-replace` and the trailing `#` line keep Windows line endings from reaching the Android shell.

## Recovery

To disable the module over adb without affecting other Magisk modules:

```powershell
adb shell "su -c 'touch /data/adb/modules/uis7870_usb_direct_hifi/disable'"
adb reboot
```

`disable` leaves USB at fixed full level, so control the volume on the amplifier until the module is uninstalled. To
remove the module completely over adb, use `remove` instead of `disable`, then follow the two reboots under
"Uninstalling". Avoid `magisk --remove-modules`: it removes every installed Magisk module.

## Verifying bit-perfect output

During playback over USB:

```powershell
(@'
cat /proc/asound/card*/pcm0p/sub0/hw_params 2>/dev/null | grep -E "format|rate|period_size|buffer_size"
dumpsys media.audio_flinger | grep -v "^-" | grep -E "Output thread|Sample rate|HAL format|flags 0x2001|Stream volumes|underruns|Tracks of which" | head -n 20
dumpsys audio | grep -A 3 -i mFixedVolumeDevices
#
'@ -replace "`r", "") | adb shell su
```

Expected:

- `format: S32_LE` and a `rate` matching the track (44100, 48000, 88200, 96000, 176400 or 192000).
- About 10 ms periods and a 20 ms buffer (for example 448 / 896 frames at 44.1 kHz).
- The USB output thread is `DIRECT` with flags `0x2001`.
- The music stream volume is `3:0` (0 dB).
- `mFixedVolumeDevices` contains `0x2000`, `0x4000` and `0x4000000` (USB accessory, USB device, USB headset).

## Limitations

- **No firmware files are included.** Neither this repository nor the zip contains vendor binaries. The installer
  takes the stock HAL, `libalsautils.so` and `libaudiopolicymanagercustom.so` from the device itself.
- **16-bit-only DACs:** the shim is written for DACs that take 32-bit samples, like the PO100. On non-32-bit
  hardware, direct playback passes through unchanged and prompt mixing is switched off. While music holds the device,
  the shim discards prompt audio, so prompts are not heard during music; a prompt right after a pause can lose up to
  its first 250 ms.
- **Only one DAC tested.** Playback, prompt mixing, the stream handovers (the deferred reopen included), standby and
  resume, and the install over the previous release were tested in the car on one XMOS-based device with 1.0-r7.
  The 1.0-r8 changes (the policy library patch, the 4/4 limit and the rule between two direct players) were tested in
  the car on 2026-12-04: the install over r7; a paused player holding its direct output while a second player played on
  its own direct output, with the handover between them (three round trips); prompts over music and with both players
  paused; sample-rate changes with the old outputs closing; a third player with a prompt over it; standby and resume;
  and Android Auto music, switching to a direct player and back, and disconnecting the phone. Not tested: two players
  playing at once, switching while a prompt plays during a route, unplugging the DAC, the full uninstall and the
  recovery steps. The 1.0-r9 changes (the rule between two mixer outputs, the 5/5 limit and the diagnostic build) are
  desk-tested only and not yet tested in the car. Other DACs, other firmware, CarPlay, and Bluetooth audio or calls
  handled by the head unit are untested.
- **A short gap in a prompt when music starts during it:** the USB device closes and reopens at the music's format
  (roughly 0.1 s), so the prompt has a brief hiccup; the rest of it is mixed over the music.
- **Overlapping players:** a track change to another sample rate opens a new direct output and keeps the mixer
  output, so prompts keep working. A new player started while another player is paused gets its own direct output
  (the policy patch no longer counts the paused one as "in use"). It takes the DAC once the paused player's stream is
  outside a write and has been idle for 250 ms, so its first moments are discarded until then; the same applies to
  every direct-to-direct handover (a resume, a rate change within 250 ms of the old output's stop). If two players
  that both hold a direct output play at once, the one holding the DAC is heard and the other waits, its audio paced
  and discarded while its position keeps advancing, until the first has been paused for 250 ms; the DAC then goes to
  the other player, with a reopen. A second player started while the first plays goes to the mixer output instead and
  is mixed over the ducked music like a prompt. A player whose output is opened while the DAC
  is busy and cannot read its profile still uses the deferred reopen described above: if three tries of the reopen, at
  least 500 ms apart, fail, that output stays silent. The shim guarantees that no other stream takes the device from a
  direct stream that is still writing. One case remains: with four music tracks held at once (players, or players
  plus Android Auto's output), the policy may release the last mixer output; prompts then have no USB output until a
  direct output closes, and the next prompt opens a new mixer (see "The `libaudiopolicymanagercustom.so` patch").
- **Players that send 16-bit** (for example Tidal on Android 13 outside its own USB exclusive mode) still play at the
  track's native rate through the direct path. Players that send float keep full 24-bit depth.

## Building

The shim is built with Python 3 and Zig 0.13.0 (`zig cc` and `zig ld.lld`); the Android NDK is not needed. The
build script finds Zig through the `ZIG` environment variable first, then `tools/zig/zig-windows-x86_64-0.13.0/zig.exe`
in the repository (ignored by git), then `zig` on the `PATH`, and stops unless the version is 0.13.0.

```powershell
py tools/build_usb_shim.py
py tools/verify_shim_hmi.py
py tools/build_magisk.py --audio-dump <path to an extracted ROM dump>
```

`build_magisk.py` checks the hash constants in `customize.sh` against an extracted ROM dump (the folder that contains
`vendor/lib/...` and `system/system/lib64/libaudiopolicymanagercustom.so`) and stops, naming the file, if one of the
three dump files is missing. To package without a dump, pass `--skip-dump-check`.

The build compiles with `-Wall -Wextra -Werror` (only `-Wno-unused-parameter` is switched off), so any other warning
fails it. It checks that the output is stripped, targets 32-bit ARM with the same
float ABI as the stock HAL, links only `libc`, `libdl` and `liblog`, exports only the `HMI` symbol, and uses no
compiler helper functions.

The desk test `tools/desk_test_shim.c` (64 cases; 70 with the diagnostic code) runs the shim's stream handovers on a virtual clock. It should pass before the
module is packaged. It writes into `tools/shim_build`, which `tools/build_usb_shim.py` creates, so run the build first:

```powershell
zig cc -target x86-windows-gnu tools/desk_test_shim.c -o tools/shim_build/desk_test_shim.exe
tools/shim_build/desk_test_shim.exe
```

It ends with `ALL PASSED (0 failures)` and exits non-zero otherwise. Its header gives the Linux variant. For the
diagnostic build, compile the test with `-DUSB_HIFI_DIAG`, which adds the
cases D1-D6 (the CRC of the three test files through the direct and the mixer path, a changed sample, silence below the
arm length, an overlay, the late-write summary, and a restart in the middle of the block).
