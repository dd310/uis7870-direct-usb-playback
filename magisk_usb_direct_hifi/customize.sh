ui_print "********************************************************"
ui_print "  UIS7870 USB Direct Hi-Fi PCM + Fixed 100% Volume      "
ui_print "********************************************************"

# 1. Abort if conflicting legacy audio modules are active (their overlays override ours);
#    audio-jitter-silencer touches nothing this module uses and may stay
for OLD in audio-samplerate-changer audio-misc-settings; do
    if [ -d "/data/adb/modules/$OLD" ] && [ ! -e "/data/adb/modules/$OLD/disable" ]; then
        abort "! Conflicting module active: $OLD. Uninstall or disable it in Magisk, reboot, then install again."
    fi
done

# Firmware name: a warning only; the library SHA-256 checks below decide whether the install goes ahead
FOTA_VERSION="$(getprop ro.fota.version)"
case "$FOTA_VERSION" in
    DUDU7870_2611061606_2610131140|DUDU7870_2611181128_2611161038) ;;
    *)
        ui_print " "
        ui_print "⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠"
        ui_print "⚠ UNTESTED FIRMWARE: ${FOTA_VERSION:-unknown}"
        ui_print "⚠ Tested only on DUDU7870_2611061606_2610131140"
        ui_print "⚠ and DUDU7870_2611181128_2611161038."
        ui_print "⚠ Continuing: the audio library checks decide."
        ui_print "⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠⚠"
        ui_print " "
        ;;
esac

# Expected whole-file SHA-256 hashes for tested UIS7870 Android 13 32-bit HAL libraries
STOCK_ALSA_SHA="656919b02a5799a10909328058249e8fe0eaa868c472d4f76bb102c9616effbc"
PATCHED_ALSA_SHA="69aaa44dc8fc8336160eaedeefeb4f2120ad8018473b4991b4b5aacf54c65023"
# The file 1.0-r6 made (mounted over /vendor/lib/libalsautils.so while 1.0-r6 is active)
R6_PATCHED_ALSA_SHA="1a8df5190d454bbd48812c35e2885a19bf8049d0a328bfde6577128f08fae30f"
STOCK_USBHAL_SHA="cd82bfd13d88b6b69d99dab7df10c0c55ec363a238730b5eb9aecb46a152d212"
# 64-bit audio policy library (loaded by audioserver)
STOCK_POLICY_SHA="022bc548315d3e75a66b82ba243b69ecbfdf9455f14449d1df1b2e32429dd749"
PATCHED_POLICY_SHA="7c3b64b86d6b044b62574d9fa8810ebd19459533d54f8b09178e7f49ce887e90"

file_sha256() {
    sha256sum "$1" 2>/dev/null | awk '{print $1}'
}

# 2. Stage untouched 32-bit stock audio.usb.default.so from THIS device as audio.usb.orig.so
ui_print "- Verifying and staging stock 32-bit USB Audio HAL..."
ORIG_HAL=""
for CAND in /vendor/lib/hw/audio.usb.orig.so /vendor/lib/hw/audio.usb.default.so; do
    if [ -f "$CAND" ] && [ "$(file_sha256 "$CAND")" = "$STOCK_USBHAL_SHA" ]; then
        ORIG_HAL="$CAND"
        break
    fi
done
if [ -z "$ORIG_HAL" ]; then
    abort "! Stock /vendor/lib/hw/audio.usb.default.so SHA-256 mismatch (unsupported firmware or OTA update). Aborting cleanly."
fi
cp -f "$ORIG_HAL" "$MODPATH/system/vendor/lib/hw/audio.usb.orig.so" || abort "! Failed copying $ORIG_HAL"
if [ "$(file_sha256 "$MODPATH/system/vendor/lib/hw/audio.usb.orig.so")" != "$STOCK_USBHAL_SHA" ]; then
    abort "! Staged audio.usb.orig.so SHA-256 verification failed"
fi
set_perm "$MODPATH/system/vendor/lib/hw/audio.usb.orig.so" 0 0 0644 u:object_r:vendor_file:s0 || abort "! set_perm failed on audio.usb.orig.so"
set_perm "$MODPATH/system/vendor/lib/hw/audio.usb.default.so" 0 0 0644 u:object_r:vendor_file:s0 || abort "! set_perm failed on audio.usb.default.so"
ui_print "  [OK] Stock USB HAL verified and staged"

# 3. Patch 32-bit libalsautils.so on-device and verify full-file SHA-256 (abort on any failure)
ui_print "- Verifying and patching 32-bit libalsautils.so..."
mkdir -p "$MODPATH/files/lib" || abort "! Failed creating $MODPATH/files/lib"
DST_ALSA="$MODPATH/files/lib/libalsautils.so"
cp -f "/vendor/lib/libalsautils.so" "$DST_ALSA" || abort "! Failed copying /vendor/lib/libalsautils.so"

CUR_ALSA_SHA="$(file_sha256 "$DST_ALSA")"
if [ "$CUR_ALSA_SHA" = "$STOCK_ALSA_SHA" ] || [ "$CUR_ALSA_SHA" = "$R6_PATCHED_ALSA_SHA" ]; then
    # Patch proxy_scan_rates() @ file 0x22fc (8956): Thumb movs r0, #0; mvns r0, r0; bx lr
    # (00 20 c0 43 70 47). It returns -1 ("no valid rate"): the stock test opens never run, and
    # proxy_prepare keeps its rate (an unread profile keeps the stock default instead of 0)
    printf '\000\040\300\103\160\107' | dd of="$DST_ALSA" bs=1 seek=8956 conv=notrunc 2>/dev/null \
        || abort "! Failed writing proxy_scan_rates patch"
    # Cap ALSA probe rate table @ file 0x1634 (5684) to 192000..8000 Hz (52 bytes)
    printf '\000\356\002\000\020\261\002\000\000\167\001\000\210\130\001\000\200\273\000\000\104\254\000\000\000\175\000\000\300\135\000\000\042\126\000\000\200\076\000\000\340\056\000\000\021\053\000\000\100\037\000\000' \
        | dd of="$DST_ALSA" bs=1 seek=5684 conv=notrunc 2>/dev/null \
        || abort "! Failed writing rate table patch"
    AFTER_SHA="$(file_sha256 "$DST_ALSA")"
    if [ "$AFTER_SHA" != "$PATCHED_ALSA_SHA" ]; then
        abort "! Patched libalsautils.so SHA-256 verification failed ($AFTER_SHA)"
    fi
    ui_print "  [OK] Patched & SHA-256 verified libalsautils.so"
elif [ "$CUR_ALSA_SHA" = "$PATCHED_ALSA_SHA" ]; then
    ui_print "  [OK] Existing patched libalsautils.so SHA-256 verified"
else
    abort "! Stock /vendor/lib/libalsautils.so SHA-256 mismatch ($CUR_ALSA_SHA). Unsupported firmware or OTA — aborting to avoid xHCI freeze."
fi
set_perm "$DST_ALSA" 0 0 0644 u:object_r:vendor_file:s0 || abort "! set_perm failed on libalsautils.so"

# 3b. Patch 64-bit libaudiopolicymanagercustom.so on-device and verify full-file SHA-256 (abort on any failure)
ui_print "- Verifying and patching 64-bit libaudiopolicymanagercustom.so..."
mkdir -p "$MODPATH/files/lib64" || abort "! Failed creating $MODPATH/files/lib64"
DST_POLICY="$MODPATH/files/lib64/libaudiopolicymanagercustom.so"
cp -f "/system/lib64/libaudiopolicymanagercustom.so" "$DST_POLICY" || abort "! Failed copying /system/lib64/libaudiopolicymanagercustom.so"

CUR_POLICY_SHA="$(file_sha256 "$DST_POLICY")"
if [ "$CUR_POLICY_SHA" = "$STOCK_POLICY_SHA" ]; then
    # getHifiOutputForDevices @ file 0x255f4 (153076): an open DIRECT_PCM output whose active-client
    # list is empty no longer holds the hi-fi slot: ldp x10, x11, [x8, #0x170]; cmp x10, x11;
    # b.eq 0x25590 (the stock "not in use" path); nop (0a 2d 57 a9 5f 01 0b eb a0 fc ff 54 1f 20 03 d5)
    printf '\012\055\127\251\137\001\013\353\240\374\377\124\037\040\003\325' \
        | dd of="$DST_POLICY" bs=1 seek=153076 conv=notrunc 2>/dev/null \
        || abort "! Failed writing getHifiOutputForDevices patch"
    AFTER_SHA="$(file_sha256 "$DST_POLICY")"
    if [ "$AFTER_SHA" != "$PATCHED_POLICY_SHA" ]; then
        abort "! Patched libaudiopolicymanagercustom.so SHA-256 verification failed ($AFTER_SHA)"
    fi
    ui_print "  [OK] Patched & SHA-256 verified libaudiopolicymanagercustom.so"
elif [ "$CUR_POLICY_SHA" = "$PATCHED_POLICY_SHA" ]; then
    ui_print "  [OK] Existing patched libaudiopolicymanagercustom.so SHA-256 verified"
else
    abort "! Stock /system/lib64/libaudiopolicymanagercustom.so SHA-256 mismatch ($CUR_POLICY_SHA). Unsupported firmware or OTA — aborting."
fi
set_perm "$DST_POLICY" 0 0 0644 u:object_r:system_lib_file:s0 || abort "! set_perm failed on libaudiopolicymanagercustom.so"

# 4. Record plain KEY=VALUE firmware & SHA-256 expectations (parsed with grep/cut, never sourced);
#    the staged policy XML's hash is checked against its live ODM mount at boot
VENDOR_FP="$(getprop ro.vendor.build.fingerprint)"
XML_SHA="$(file_sha256 "$MODPATH/files/usb_audio_policy_configuration.xml")"
[ -n "$XML_SHA" ] || abort "! Failed hashing usb_audio_policy_configuration.xml"
cat <<EOF > "$MODPATH/expected.env"
EXPECTED_VENDOR_FP=$VENDOR_FP
EXPECTED_ALSA_SHA=$STOCK_ALSA_SHA
EXPECTED_ALSA_PATCHED_SHA=$PATCHED_ALSA_SHA
EXPECTED_USBHAL_SHA=$STOCK_USBHAL_SHA
EXPECTED_POLICY_SHA=$STOCK_POLICY_SHA
EXPECTED_POLICY_PATCHED_SHA=$PATCHED_POLICY_SHA
EXPECTED_XML_SHA=$XML_SHA
EOF
echo "0" > "$MODPATH/boot_fail_count"
set_perm "$MODPATH/expected.env" 0 0 0644 || abort "! set_perm failed on expected.env"
set_perm "$MODPATH/boot_fail_count" 0 0 0644 || abort "! set_perm failed on boot_fail_count"

# 5. Lock USB audio outputs to DEVICE_VOLUME_BEHAVIOR_FIXED (2) right now so FIXED takes effect on first reboot
ui_print "- Locking USB audio outputs to fixed 100% (0.00 dB) volume..."
settings put system AudioService_DeviceVolumeBehavior_usb_device 2 \
    || ui_print "! Warning: could not write AudioService_DeviceVolumeBehavior_usb_device"
settings put system AudioService_DeviceVolumeBehavior_usb_headset 2 \
    || ui_print "! Warning: could not write AudioService_DeviceVolumeBehavior_usb_headset"
settings put system AudioService_DeviceVolumeBehavior_usb_accessory 2 \
    || ui_print "! Warning: could not write AudioService_DeviceVolumeBehavior_usb_accessory"

set_perm "$MODPATH/post-fs-data.sh" 0 0 0755 || abort "! set_perm failed on post-fs-data.sh"
set_perm "$MODPATH/service.sh" 0 0 0755 || abort "! set_perm failed on service.sh"
set_perm "$MODPATH/uninstall.sh" 0 0 0755 || abort "! set_perm failed on uninstall.sh"
set_perm "$MODPATH/files/usb_audio_policy_configuration.xml" 0 0 0644 u:object_r:vendor_configs_file:s0 || abort "! set_perm failed on usb_audio_policy_configuration.xml"

ui_print "- Installed cleanly. Lower your car amplifier volume before first playback, then reboot."
