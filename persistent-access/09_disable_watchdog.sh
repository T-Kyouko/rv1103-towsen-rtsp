#!/bin/sh
# Aggressively disable watchdog

. /tmp/sdcard/test_shell/common.sh

log "Aggressively disabling watchdog..."

# Method 1: Write to watchdog device to stop it
if [ -c /dev/watchdog ]; then
    log "Found /dev/watchdog, trying to disable..."
    # Magic character to stop watchdog
    echo V > /dev/watchdog 2>/dev/null
    echo 0 > /dev/watchdog 2>/dev/null
    echo "1" > /dev/watchdog 2>/dev/null
    # Try to close it properly
    exec 3>/dev/watchdog
    echo "V" >&3
    exec 3>&-
fi

# Method 2: Check for watchdog in sysfs
if [ -f /sys/class/watchdog/watchdog0/nowayout ]; then
    echo 0 > /sys/class/watchdog/watchdog0/nowayout 2>/dev/null
fi

# Method 3: Kill watchdogd
killall watchdogd 2>/dev/null

# Method 4: Check if app_boot is the watchdog
# If app_boot feeds the watchdog, we might need to kill it
# But this might break camera functionality

# Method 5: Feed the watchdog continuously in background
(
    while true; do
        if [ -c /dev/watchdog ]; then
            echo "V" > /dev/watchdog 2>/dev/null
        fi
        sleep 5
    done
) &
log "Watchdog feeder started in background"

log "Watchdog disable attempt complete"
exit 0
