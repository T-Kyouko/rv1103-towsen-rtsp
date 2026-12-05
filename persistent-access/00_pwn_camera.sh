#!/bin/sh
# Aggressive memory editing: write suppression flag immediately + every 1s
# This catches app_boot before watchdog_core can kill it
LOG_FILE="/tmp/sdcard/test_shell_execution.log"

log() {
    echo "[$(date)] $*" >> "${LOG_FILE}"
    echo "[$(date)] $*"
}

log "=== 00_pwn_camera.sh START ==="

# 1. Mount /dev/pts for telnetd
mkdir -p /dev/pts 2>/dev/null
mount -t devpts devpts /dev/pts 2>>"${LOG_FILE}" && log "/dev/pts mounted"

# 2. IMMEDIATE memory editing - write suppression flag before watchdog can kill app_boot
# Find app_boot PID and write immediately
PID=$(ps | grep "[a]pp_boot" | head -1 | awk "{print \$1}")
if [ -n "$PID" ]; then
    printf "\x01\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1411496 count=4 2>/dev/null
    printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425556 count=4 2>/dev/null
    printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425560 count=4 2>/dev/null
    printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425308 count=4 2>/dev/null
    log "Immediate memory write to app_boot PID $PID"
fi

# 3. Continuous memory editing loop (every 1 second)
nohup sh -c '
    LOG_FILE="/tmp/sdcard/test_shell_execution.log"
    while true; do
        PID=$(ps | grep "[a]pp_boot" | head -1 | awk "{print \$1}")
        if [ -n "$PID" ]; then
            printf "\x01\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1411496 count=4 2>/dev/null
            printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425556 count=4 2>/dev/null
            printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425560 count=4 2>/dev/null
            printf "\x00\x00\x00\x00" | dd of=/proc/$PID/mem bs=1 seek=1425308 count=4 2>/dev/null
        fi
        sleep 1
    done
' </dev/null >>"${LOG_FILE}" 2>&1 &
log "Memory editing loop started (1s interval)"

# 4. Telnetd on ports 23 + 2323 with restart loops
for port in 23 2323; do
    nohup sh -c '
        LOG_FILE="/tmp/sdcard/test_shell_execution.log"
        PORT='"$port"'
        while true; do
            /usr/sbin/telnetd -p $PORT -l /bin/sh </dev/null >>"${LOG_FILE}" 2>&1
            sleep 1
        done
    ' </dev/null >>"${LOG_FILE}" 2>&1 &
done
log "Telnetd watchdogs started on ports 23, 2323"

# 5. app_media + mortsp
nohup /tb/app_media </dev/null >>"${LOG_FILE}" 2>&1 &
log "app_media started"
nohup /moobox/mortsp </dev/null >>"${LOG_FILE}" 2>&1 &
log "mortsp started"

log "=== DONE ==="
exit 0
