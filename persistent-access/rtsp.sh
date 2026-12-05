#!/bin/sh
# Start mortsp RTSP server
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

log "=== 06_rtsp.sh START ==="

# Kill existing mortsp
killall mortsp 2>/dev/null
sleep 1

# Start mortsp in background
if [ -x /moobox/mortsp ]; then
    nohup /moobox/mortsp </dev/null >>"${LOG_FILE}" 2>&1 &
    log "mortsp started (PID $!)"
elif [ -x /usr/bin/mortsp ]; then
    nohup /usr/bin/mortsp </dev/null >>"${LOG_FILE}" 2>&1 &
    log "mortsp started from /usr/bin (PID $!)"
else
    log "ERROR: mortsp not found at /moobox/mortsp or /usr/bin/mortsp"
    log "=== 06_rtsp.sh FAILED ==="
    exit 1
fi

# Verify it's listening
sleep 3
if netstat -tuln 2>/dev/null | grep -q ':8554 '; then
    log "RTSP: SUCCESS on port 8554"
    log "Streams: rtsp://<camera-ip>:8554/stream0:0 (HEVC 2560x1440)"
    log "         rtsp://<camera-ip>:8554/stream0:1 (AVC 640x360)"
else
    log "WARNING: port 8554 not detected yet, mortsp may still be starting"
fi

log "=== 06_rtsp.sh DONE ==="
exit 0
