#!/bin/sh
# Background loop: keep telnetd and RTSP alive despite watchdog
# Re-applies mempatches if app_boot restarts
# Restarts fake_app_media if it dies
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

log "=== 07_persistent_loop.sh STARTED ==="

(
    while true; do
        # --- Keep telnetd listening on port 23 ---
        if ! netstat -tuln 2>/dev/null | grep -q ':23 '; then
            log "telnetd not on port 23, restarting..."
            /tmp/sdcard/test_shell/05_telnetd.sh &
        fi

        # --- If app_boot restarted, re-apply mempatches ---
        APP_BOOT_PID=$(ps 2>/dev/null | grep '[a]pp_boot' | head -1 | awk '{print $1}')
        if [ -n "$APP_BOOT_PID" ]; then
            # Check if suppression flag is still set by reading /proc/PID/mem
            # Simple approach: just re-apply periodically to be safe
            /tmp/sdcard/test_shell/03_mempatch.sh &
        fi

        # --- Keep fake_app_media running (prevents watchdog from killing app_boot) ---
        if ! ps 2>/dev/null | grep -q '[f]ake_app_media'; then
            log "fake_app_media died, restarting..."
            /tmp/fake_app_media.sh &
        fi

        # --- Keep mortsp running ---
        if ! netstat -tuln 2>/dev/null | grep -q ':8554 '; then
            if ! ps 2>/dev/null | grep -q '[m]ortsp'; then
                log "mortsp not running, restarting..."
                /tmp/sdcard/test_shell/06_rtsp.sh &
            fi
        fi

        sleep 15
    done
) </dev/null >>"${LOG_FILE}" 2>&1 &

log "Persistent loop running in background"
log "=== 07_persistent_loop.sh DONE ==="
exit 0
