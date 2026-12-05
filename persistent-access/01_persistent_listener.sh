#!/bin/sh
# Main entry point: start all services and exit, letting background processes persist
# FIXED: -e /bin.sh -> -e /bin/sh, added /dev/pts mount, proper ordering
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

log "=== 08_persistent_listener.sh STARTED ==="

BB="/tmp/sdcard/test_shell/busybox-arm"

# Step 1: Wait for network
log "Step 1: Waiting for network..."
MAX_WAIT=60
INTERVAL=2
WAITED=0

log "Waiting for network interface to get IP..."

while [ $WAITED -lt $MAX_WAIT ]; do
    for iface in iot0 eth0 wlan0; do
        IP=$(ifconfig $iface 2>/dev/null | grep 'inet addr:' | cut -d: -f2 | cut -d' ' -f1)
        if [ -n "$IP" ] && [ "$IP" != "0.0.0.0" ]; then
            log "Got IP: $IP on $iface"
            log "=== 00_wait_net.sh DONE ==="
        fi
    done
    sleep $INTERVAL
    WAITED=$((WAITED + INTERVAL))
    log "Still waiting... (${WAITED}s/${MAX_WAIT}s)"
done

log "ERROR: No IP after ${MAX_WAIT}s"
log "=== 00_wait_net.sh FAILED ==="

# Step 2: Mount /dev/pts for telnetd
log "Step 2: Mounting /dev/pts..."
mkdir -p /dev/pts 2>/dev/null
mount -t devpts devpts /dev/pts 2>>"${LOG_FILE}" && log "/dev/pts mounted"

# Step 3: Apply memory patches to suppress reboot
log "Step 3: Applying memory patches..."
/tmp/sdcard/test_shell/mempatch.sh &

# Step 4: Neutralize app_watchdog (fake app_media)
log "Step 4: Neutralizing watchdog..."
/tmp/sdcard/test_shell/watchdog_neutralize.sh &

# Step 5: Start telnetd
log "Step 5: Starting telnetd..."
/tmp/sdcard/test_shell/telnetd.sh &

# Step 6: Start nc listener on 2323 (fixed: /bin/sh not /bin.sh)
log "Step 6: Starting nc listener on 2323..."
if [ -x "$BB" ]; then
    $BB nc -l -p 2323 -e /bin/sh </dev/null >>"${LOG_FILE}" 2>&1 &
    log "nc listener on 2323 started"
else
    log "busybox-arm not found at $BB"
fi

# Step 7: Start RTSP
log "Step 7: Starting RTSP..."
/tmp/sdcard/test_shell/rtsp.sh &

# Step 8: Start persistent loop
log "Step 8: Starting persistent loop..."
/tmp/sdcard/test_shell/persistent_loop.sh &

log "All services initiated, exiting script"
log "=== 08_persistent_listener.sh DONE ==="
exit 0
