#!/bin/sh
# 00_pwn_camera.sh - Persistent telnet + RTSP on RV1103 Towsen IP camera
#
# Runs at every boot via check_test_shell.sh (alphabetically first in
# /mnt/sdcard/test_shell/).
#
# SECURITY NOTE: This script does NOT contain hardcoded memory offsets.
# The reboot-prevention offsets vary by firmware version. See
# find-offsets.sh for how to find your own.
#
# What this script does:
#   1. Mount /dev/pts (telnetd needs ptys)
#   2. Create fake /bin/app_media process (keeps app_watchdog happy)
#   3. Start telnetd on ports 23 and 2323 with watchdog restart loops
#   4. Start app_media (video encoder)
#   5. Start mortsp (RTSP server)
#
# RTSP URLs:
#   rtsp://<ip>:8554/stream0:0   # Main stream, HEVC 2560x1440
#   rtsp://<ip>:8554/stream0:1   # Sub stream, AVC 640x360

LOG_FILE="/tmp/sdcard/test_shell_execution.log"

log() {
    echo "[$(date)] $*" >> "${LOG_FILE}"
    echo "[$(date)] $*"
}

log "=== 00_pwn_camera.sh START (PID $$) ==="

# 1. Mount /dev/pts - telnetd needs ptys to allocate terminals
mkdir -p /dev/pts 2>/dev/null
mount -t devpts devpts /dev/pts 2>>"${LOG_FILE}" && log "/dev/pts mounted" || log "/dev/pts mount failed"

# 2. Fake /bin/app_media process
# app_watchdog scans ps output for "/bin/app_media". Our process is named
# "/tb/app_media" which doesn't match strstr, so the watchdog thinks app_media
# is missing and kills app_boot (causing a reboot). We create a dummy process
# named "/bin/app_media" to keep the watchdog satisfied.
nohup sh -c 'exec -a /bin/app_media /bin/sh -c "sleep 999999"' </dev/null >>"${LOG_FILE}" 2>&1 &
log "Fake /bin/app_media launched"

# 3. Reboot prevention (OPTIONAL - requires finding your own offsets)
# app_boot has global variables in .bss that control reboot behavior:
#   - A suppression flag (non-zero = skip reboot)
#   - Error counters (>= threshold triggers reboot)
#
# You must find these offsets for your firmware version using
# persistent-access/find-offsets.sh. Once you have them, uncomment and
# configure the loop below.
#
# Example (YOUR OFFSETS WILL DIFFER):
# FLAG_ADDR=0xXXXXXX      # write 1 to skip reboot
# ERR_CNT1=0xXXXXXX       # write 0 to prevent threshold reboot
# ERR_CNT2=0xXXXXXX
# ERR_CNT3=0xXXXXXX
#
# UNCOMMENT TO ENABLE:
# nohup sh -c '
#     LOG_FILE="'"${LOG_FILE}"'"
#     while true; do
#         PID=$(ps | grep "[a]pp_boot" | head -1 | awk "{print \$1}")
#         if [ -n "$PID" ]; then
#             printf "\x01\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=$FLAG_ADDR count=4 2>/dev/null
#             printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=$ERR_CNT1 count=4 2>/dev/null
#             printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=$ERR_CNT2 count=4 2>/dev/null
#             printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=$ERR_CNT3 count=4 2>/dev/null
#         fi
#         sleep 5
#     done
# ' </dev/null >>"${LOG_FILE}" 2>&1 &
# log "Reboot prevention loop started"

# 4. Telnetd watchdogs (ports 23 and 2323)
for port in 23 2323; do
    nohup sh -c '
        LOG_FILE="/tmp/sdcard/test_shell_execution.log"
        PORT='"$port"'
        while true; do
            /usr/sbin/telnetd -p $PORT -l /bin/sh </dev/null >>"${LOG_FILE}" 2>&1
            log "telnetd port $PORT exited, restarting in 1s..."
            sleep 1
        done
    ' </dev/null >>"${LOG_FILE}" 2>&1 &
done
log "Telnetd watchdogs started on ports 23, 2323"

# 5. app_media - video encoder (required by mortsp)
if ! ps | grep -q "[a]pp_media"; then
    nohup /tb/app_media </dev/null >>"${LOG_FILE}" 2>&1 &
    log "app_media started"
fi

# 6. mortsp - RTSP server
if ! ps | grep -q "[m]ortsp"; then
    nohup /moobox/mortsp </dev/null >>"${LOG_FILE}" 2>&1 &
    log "mortsp started"
fi

log "=== 00_pwn_camera.sh DONE ==="
echo ""
echo "========================================"
echo "  TELNET:    telnet <camera-ip> 23"
echo "  TELNET:    telnet <camera-ip> 2323"
echo "  RTSP MAIN: rtsp://<camera-ip>:8554/stream0:0  (HEVC 2560x1440)"
echo "  RTSP SUB:  rtsp://<camera-ip>:8554/stream0:1  (AVC 640x360)"
echo "========================================"
exit 0
