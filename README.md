# UIS7870 USB Direct Playback

A Magisk module for Unisoc UIS7870 head units (Android 13). It sends music to the USB DAC without
resampling, at the source's own sample rate, with the digital volume fixed at 0 dB. The current release is 1.0-r10.

It is meant for USB DACs and digital converters that feed an external amplifier, where the amplifier does all the
volume control. The reference device is a non-Pro SMSL PO100, an XMOS USB-to-S/PDIF converter that accepts only
32-bit integer samples.

> **Warning: USB volume control is switched off.**
>
> USB audio output is fixed at full digital level (0 dB) for every USB audio device, USB-C headphones included. The
> head unit's volume buttons and slider no longer change it, and Safe Media Volume is off for USB as well. Turn the
> amplifier down before the first playback, and again whenever a different USB device is connected. Disabling the
> module in Magisk does not undo this; only uninstalling it does (see [Uninstalling](#uninstalling)).

## Status and risks

The module has been reviewed thoroughly. Release 1.0-r7 is very well tested on one setup. The 1.0-r8 changes were
tested in the car. The 1.0-r9 changes (the rule between two mixer outputs, the 5/5 limit and the diagnostic build)
have been device-tested too, and the diagnostic build confirmed bit-perfect output for its three test files.
1.0-r10 is a clean-up of 1.0-r9 with the same behaviour apart from one fix on an error path (a failed buffer
allocation no longer stalls the reported position); it is not yet device-tested. The module is still a proof of
concept, and it changes system audio on a car head unit. Use it at your own risk.

Only one DAC has been tested: the XMOS-based SMSL PO100, which takes 32-bit samples only. Other DACs are untested.
Navigation prompts are mixed into the music only on 32-bit hardware. On other hardware playback passes through
unchanged and prompt mixing is off: prompt audio is discarded while music plays, and a prompt right after a pause can
lose up to its first 250 ms.

Bluetooth audio and calls handled by the head unit are untested.

Android Auto through the Open Headunit app was tried with 1.0-r8; its music plays as a 48 kHz stream on the mixer
path, not bit-perfect. CarPlay and the head unit's own wired CarPlay / Android Auto app (`com.syu.carlink`) are
untested. That app probes unknown USB devices when its auto-connect is on, which may detach the DAC from its audio
driver (from a code reading, not tested); it was disabled on the test setup.

Nothing is flashed, and neither this repository nor the zip contains vendor binaries: the installer takes them from
the device. The module mounts its files at boot. Once it is uninstalled, its cleanup script removes the fixed-volume
setting at the first boot after removal, so nothing is left behind (see [Uninstalling](#uninstalling)).

## How it works

The Unisoc ROM already has a bit-perfect output path for music, switched off for USB. The module turns it on with a
system property and its own USB audio policy file, and patches two libraries on the device at install time:
`libalsautils.so`, so that opening an output no longer probes every sample rate, which can stall the USB host
controller and freeze the system, and `libaudiopolicymanagercustom.so`, so that a paused player no longer blocks a
second player's direct output. A small wrapper around the stock USB audio HAL packs 16-bit, 24-bit and float samples
losslessly into the 32-bit format the DAC wants, and mixes navigation prompts into the direct stream, ducking the
music while they play. Every patched file is checked by its SHA-256 at install and at each boot; on any mismatch the
module unmounts what it mounted and disables itself.

The details are in [docs/how-it-works.md](docs/how-it-works.md), [docs/limitations.md](docs/limitations.md),
[docs/verifying.md](docs/verifying.md) (including the diagnostic build) and [docs/building.md](docs/building.md).

To read the code, start with [`tools/usb_hal_shim.c`](tools/usb_hal_shim.c) (the HAL shim),
[`magisk_usb_direct_hifi/post-fs-data.sh`](magisk_usb_direct_hifi/post-fs-data.sh) (boot checks and mounts), and
[`tools/verify_shim_hmi.py`](tools/verify_shim_hmi.py) and [`tools/build_magisk.py`](tools/build_magisk.py) (build
checks).

## Installing

Lower the amplifier volume first: USB output will be at full digital level.

1. You need a rooted DUDU7 or equivalent (UIS7870, Android 13) with Magisk. Supported firmware:
   `DUDU7870_2611061606_2610131140` and `DUDU7870_2611181128_2611161038`, which have identical audio libraries. On any
   other firmware the installer prints an untested-firmware warning, and if the libraries differ there, the hash
   check refuses the install. The installer accepts the stock or the already patched (1.0-r8 or later)
   `libaudiopolicymanagercustom.so`; any other version aborts the install.
2. Keep Settings → USB Audio Output (Beta) enabled (`persist.lsec.usb_audio=true`).
3. Uninstall `audio-samplerate-changer` and `audio-misc-settings` if present. `audio-jitter-silencer` may stay.
4. Install `uis7870-usb-direct-hifi.zip` from Magisk (Modules → Install from storage) and reboot.
5. In the player, use normal Android output, with the app's own USB exclusive mode off. For bit-perfect output, also
   disable the app's EQ and ReplayGain.

## Uninstalling

Disabling the module in Magisk stops the shim and the mounts, but the fixed-volume setting stays in
`Settings.System`, so USB stays at full level. To return fully to stock:

1. Uninstall the module in Magisk.
2. Reboot, then wait about 20 seconds after the launcher appears. The cleanup script removes the volume settings once
   boot has completed, and also the global settings `safe_media_volume_enabled` and `audio_safe_csd_next_warning`,
   which early pre-releases wrote.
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
settings by hand and reboot once more:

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

To disable the module over adb without touching other Magisk modules:

```powershell
adb shell "su -c 'touch /data/adb/modules/uis7870_usb_direct_hifi/disable'"
adb reboot
```

`disable` leaves USB at fixed full level, so control the volume on the amplifier until the module is uninstalled. To
remove the module completely over adb, use `remove` instead of `disable`, then follow the two reboots under
[Uninstalling](#uninstalling). Avoid `magisk --remove-modules`: it removes every installed Magisk module.

If the audio service fails during boot three times in a row, the module disables itself at the next boot (see the
crash-loop guard in [docs/how-it-works.md](docs/how-it-works.md#safety-checks)).
