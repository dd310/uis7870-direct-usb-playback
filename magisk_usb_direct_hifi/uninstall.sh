#!/system/bin/sh

# Magisk runs uninstall.sh early in boot before SettingsProvider is available.
# Spawn a bounded one-shot background cleanup (max 300 s) so all external settings
# are actually deleted once sys.boot_completed=1. AudioService reads these keys at boot,
# so full stock volume behaviour is restored after one additional reboot.
cleanup_external_settings() {
    i=0
    while [ "$i" -lt 300 ]; do
        if [ "$(getprop sys.boot_completed)" = "1" ]; then
            break
        fi
        sleep 1
        i=$((i + 1))
    done

    if [ "$(getprop sys.boot_completed)" != "1" ]; then
        exit 0
    fi
    sleep 3

    settings delete system AudioService_DeviceVolumeBehavior_usb_device 2>/dev/null
    settings delete system AudioService_DeviceVolumeBehavior_usb_headset 2>/dev/null
    settings delete system AudioService_DeviceVolumeBehavior_usb_accessory 2>/dev/null
    # Also remove legacy global keys written by earlier pre-release versions if present
    settings delete global safe_media_volume_enabled 2>/dev/null
    settings delete global audio_safe_csd_next_warning 2>/dev/null
    # Ensure persist.vendor.audio.hifi_enabled is not left persisted in /data/property
    resetprop -p --delete persist.vendor.audio.hifi_enabled 2>/dev/null
}

(cleanup_external_settings </dev/null >/dev/null 2>&1 &)
