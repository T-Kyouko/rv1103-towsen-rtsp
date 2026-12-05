#!/bin/sh
# Start services once and exit - let background processes persist

. /tmp/sdcard/test_shell/00_common.sh

BB="/tmp/sdcard/busybox"

log "Starting services..."

# Kill any existing
pkill -9 mortsp 2>/dev/null
pkill -9 nc 2>/dev/null
pkill -9 telnetd 2>/dev/null
sleep 1

# Start telnetd for persistent access
/tmp/sdcard/test_shell/busybox-arm telnetd -l /bin/sh -p 23 &
log "telnetd on 23 started"

# Start nc listener
/tmp/sdcard/test_shell/busybox-arm nc -l -p 2323 -e /bin.sh &
log "nc listener on 2323 started"

# Start mortsp for RTSP
/moobox/mortsp &
log "mortsp started for RTSP on 8554"

log "Services started, exiting script"
exit 0
