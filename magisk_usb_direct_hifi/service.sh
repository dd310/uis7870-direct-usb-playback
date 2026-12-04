#!/system/bin/sh
MODDIR=${0%/*}

# One-shot boot health check for the crash-loop guard:
# Waits up to 90 s for sys.boot_completed=1, then verifies android.hardware.audio.service
# stays alive under the same PID for 30 s before resetting boot_fail_count to 0.
# No resident loop, no wake locks, no volume changes.
verify_boot_health() {
    i=0
    while [ "$i" -lt 90 ]; do
        if [ "$(getprop sys.boot_completed)" = "1" ]; then
            break
        fi
        sleep 1
        i=$((i + 1))
    done

    if [ "$(getprop sys.boot_completed)" != "1" ]; then
        exit 0
    fi

    PID1="$(pidof android.hardware.audio.service 2>/dev/null)"
    [ -n "$PID1" ] || exit 0

    sleep 30

    PID2="$(pidof android.hardware.audio.service 2>/dev/null)"
    if [ -n "$PID2" ] && [ "$PID1" = "$PID2" ]; then
        echo "0" > "$MODDIR/boot_fail_count"
    fi
}

(verify_boot_health </dev/null >/dev/null 2>&1 &)
