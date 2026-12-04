#!/system/bin/sh
MODDIR=${0%/*}

disable_self() {
    # Runs before Magisk Magic Mount: skip_mount prevents mounting our shim on THIS boot,
    # disable keeps the module off on subsequent boots, and forcing hifi_enabled=false
    # ensures audioserver never enters DIRECT_PCM against stock libalsautils.so.
    resetprop -n persist.vendor.audio.hifi_enabled false 2>/dev/null
    touch "$MODDIR/skip_mount"
    touch "$MODDIR/disable"
    exit 0
}

file_sha256() {
    sha256sum "$1" 2>/dev/null | awk '{print $1}'
}

read_env() {
    grep -m 1 "^$1=" "$MODDIR/expected.env" 2>/dev/null | cut -d= -f2-
}

# Clear any stale skip_mount from a prior self-disable if the user manually re-enabled
rm -f "$MODDIR/skip_mount"

# Delete any stale persisted value of persist.vendor.audio.hifi_enabled so resetprop -n wins
resetprop -p --delete persist.vendor.audio.hifi_enabled 2>/dev/null

# 1. Crash-loop guard: if 3 consecutive boots failed to reach a stable audio HAL, disable self
FAIL_FILE="$MODDIR/boot_fail_count"
COUNT=0
if [ -f "$FAIL_FILE" ]; then
    RAW="$(cat "$FAIL_FILE" 2>/dev/null)"
    case "$RAW" in
        ''|*[!0-9]*) COUNT=0 ;;
        *) COUNT="$RAW" ;;
    esac
fi
if [ "$COUNT" -ge 3 ]; then
    disable_self
fi
echo $((COUNT + 1)) > "$FAIL_FILE"

# 2. Firmware OTA gate: parse expected.env safely (grep/cut, never sourced)
[ -f "$MODDIR/expected.env" ] || disable_self
EXPECTED_VENDOR_FP="$(read_env EXPECTED_VENDOR_FP)"
EXPECTED_ALSA_SHA="$(read_env EXPECTED_ALSA_SHA)"
EXPECTED_ALSA_PATCHED_SHA="$(read_env EXPECTED_ALSA_PATCHED_SHA)"
EXPECTED_USBHAL_SHA="$(read_env EXPECTED_USBHAL_SHA)"
EXPECTED_POLICY_SHA="$(read_env EXPECTED_POLICY_SHA)"
EXPECTED_POLICY_PATCHED_SHA="$(read_env EXPECTED_POLICY_PATCHED_SHA)"
EXPECTED_XML_SHA="$(read_env EXPECTED_XML_SHA)"

[ -n "$EXPECTED_ALSA_SHA" ] || disable_self
[ -n "$EXPECTED_ALSA_PATCHED_SHA" ] || disable_self
[ -n "$EXPECTED_USBHAL_SHA" ] || disable_self
[ -n "$EXPECTED_POLICY_SHA" ] || disable_self
[ -n "$EXPECTED_POLICY_PATCHED_SHA" ] || disable_self
[ -n "$EXPECTED_XML_SHA" ] || disable_self

# A vendor fingerprint other than the one recorded at install only warns (logcat and the module
# description Magisk shows); the library hashes below still disable the module on a mismatch
FP_WARNING="WARNING: firmware changed since install, untested. "
CUR_FP="$(getprop ro.vendor.build.fingerprint)"
if [ "$CUR_FP" != "$EXPECTED_VENDOR_FP" ]; then
    log -p w -t uis7870_usb_direct_hifi "vendor fingerprint '$CUR_FP' differs from install-time '$EXPECTED_VENDOR_FP'"
    # Written to a new file, synced, then renamed over module.prop: a power loss leaves the old or
    # the new file, never a truncated one (an empty module.prop hides the module in Magisk)
    if ! grep -q "^description=$FP_WARNING" "$MODDIR/module.prop"; then
        sed "s/^description=/description=$FP_WARNING/" "$MODDIR/module.prop" > "$MODDIR/module.prop.new" &&
            sync && mv -f "$MODDIR/module.prop.new" "$MODDIR/module.prop"
    fi
fi

CUR_ALSA_SHA="$(file_sha256 "/vendor/lib/libalsautils.so")"
[ "$CUR_ALSA_SHA" = "$EXPECTED_ALSA_SHA" ] || disable_self

CUR_USBHAL_SHA="$(file_sha256 "/vendor/lib/hw/audio.usb.default.so")"
[ "$CUR_USBHAL_SHA" = "$EXPECTED_USBHAL_SHA" ] || disable_self

CUR_POLICY_SHA="$(file_sha256 "/system/lib64/libaudiopolicymanagercustom.so")"
[ "$CUR_POLICY_SHA" = "$EXPECTED_POLICY_SHA" ] || disable_self

[ -f "$MODDIR/files/lib/libalsautils.so" ] || disable_self
[ -f "$MODDIR/files/lib64/libaudiopolicymanagercustom.so" ] || disable_self
[ -f "$MODDIR/files/usb_audio_policy_configuration.xml" ] || disable_self
[ -f "$MODDIR/system/vendor/lib/hw/audio.usb.default.so" ] || disable_self
[ -f "$MODDIR/system/vendor/lib/hw/audio.usb.orig.so" ] || disable_self

bind_overlay() {
    SRC="$1"
    TARGET="$2"
    FALLBACK_CTX="$3"
    [ -f "$SRC" ] && [ -f "$TARGET" ] || return 1
    chmod 0644 "$SRC" || return 1
    chcon --reference="$TARGET" "$SRC" 2>/dev/null || chcon "$FALLBACK_CTX" "$SRC" 2>/dev/null
    mount -o bind "$SRC" "$TARGET"
}

# Every failure from step 3 on: unmount whatever of the four targets this script bound (newest
# first; a target not bound only makes umount fail, silenced), so every file is stock again
unmount_all_and_disable() {
    for T in /system/lib64/libaudiopolicymanagercustom.so \
        /vendor/etc/usb_audio_policy_configuration.xml \
        /odm/etc/audio/usb_audio_policy_configuration.xml \
        /vendor/lib/libalsautils.so; do
        umount "$T" 2>/dev/null
    done
    disable_self
}

# 3. Bind patched libalsautils.so FIRST and verify the live mount SHA-256 before enabling hifi
bind_overlay "$MODDIR/files/lib/libalsautils.so" "/vendor/lib/libalsautils.so" "u:object_r:vendor_file:s0" ||
    unmount_all_and_disable
[ "$(file_sha256 "/vendor/lib/libalsautils.so")" = "$EXPECTED_ALSA_PATCHED_SHA" ] || unmount_all_and_disable

# 4. Bind authoritative ODM USB policy XML and verify the live file against the SHA-256 recorded at
#    install (fail closed); /vendor/etc is optional mirror
bind_overlay "$MODDIR/files/usb_audio_policy_configuration.xml" "/odm/etc/audio/usb_audio_policy_configuration.xml" "u:object_r:vendor_configs_file:s0" ||
    unmount_all_and_disable
[ "$(file_sha256 "/odm/etc/audio/usb_audio_policy_configuration.xml")" = "$EXPECTED_XML_SHA" ] || unmount_all_and_disable
bind_overlay "$MODDIR/files/usb_audio_policy_configuration.xml" "/vendor/etc/usb_audio_policy_configuration.xml" "u:object_r:vendor_configs_file:s0"

# 5. Bind the patched policy library only now that the 5/5 XML is in place (the patch without it
#    makes the policy release the USB mixer: silent prompts); verify the live mount SHA-256,
#    else put every file back to stock. A bind mount here, not Magisk's magic mount (which runs after
#    this script), so the live file is verified before audioserver starts
bind_overlay "$MODDIR/files/lib64/libaudiopolicymanagercustom.so" "/system/lib64/libaudiopolicymanagercustom.so" "u:object_r:system_lib_file:s0" ||
    unmount_all_and_disable
[ "$(file_sha256 "/system/lib64/libaudiopolicymanagercustom.so")" = "$EXPECTED_POLICY_PATCHED_SHA" ] || unmount_all_and_disable

# 6. libalsautils.so, the ODM XML and the policy library are verified live -> apply in-memory props (-n)
resetprop -n persist.vendor.audio.hifi_enabled true
# 10 ms periods: tools/usb_hal_shim.c (USB_PERIOD_MS) reports this period before a deferred reopen; change both together
resetprop -n ro.vendor.audio.usb.period_us 10000
resetprop -n audio.safemedia.bypass true
resetprop -n af.resampler.quality 7
resetprop -n ro.audio.resampler.psd.enable_at_samplerate 44100
resetprop -n ro.audio.resampler.psd.stopband 179
resetprop -n ro.audio.resampler.psd.halflength 408
resetprop -n ro.audio.resampler.psd.tbwcheat 99
