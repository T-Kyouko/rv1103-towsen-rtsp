#!/bin/sh
# Start telnetd for persistent root access
# Tries multiple approaches since busybox telnetd is often inetd-only
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

log "=== 05_telnetd.sh START ==="

# Ensure /dev/pts is mounted (telnetd needs it)
mkdir -p /dev/pts 2>/dev/null
mount -t devpts devpts /dev/pts 2>>"${LOG_FILE}"
log "/dev/pts mount result: $?"

# Kill any existing telnetd/inetd
killall telnetd 2>/dev/null
killall inetd 2>/dev/null
sleep 1

SUCCESS=0

# Approach 1: inetd with proper config (best for busybox telnetd)
if [ -x /usr/sbin/inetd ] || [ -x /usr/sbin/inetd.real ]; then
    log "Trying inetd approach..."
    echo "telnet stream tcp nowait root /usr/sbin/telnetd telnetd -l /bin/sh" > /etc/inetd.conf 2>/dev/null
    sync
    /usr/sbin/inetd >>"${LOG_FILE}" 2>&1 &
    sleep 2
    if netstat -tuln 2>/dev/null | grep -q ':23 '; then
        log "telnetd via inetd: SUCCESS on port 23"
        SUCCESS=1
    else
        log "inetd started but port 23 not detected yet"
        killall inetd 2>/dev/null
    fi
fi

# Approach 2: Standalone telnetd (some busybox builds support -p)
if [ $SUCCESS -eq 0 ] && [ -x /tmp/sdcard/test_shell/busybox-arm ]; then
    log "Trying standalone telnetd via busybox-arm..."
    /tmp/sdcard/test_shell/busybox-arm telnetd -l /bin/sh -p 23 >>"${LOG_FILE}" 2>&1 &
    sleep 2
    if netstat -tuln 2>/dev/null | grep -q ':23 '; then
        log "telnetd standalone (busybox-arm): SUCCESS on port 23"
        SUCCESS=1
    else
        log "busybox-arm telnetd: port 23 not detected"
        killall telnetd 2>/dev/null
    fi
fi

# Approach 3: Camera's built-in telnetd directly
if [ $SUCCESS -eq 0 ] && [ -x /usr/sbin/telnetd ]; then
    log "Trying direct telnetd..."
    /usr/sbin/telnetd -l /bin/sh >>"${LOG_FILE}" 2>&1 &
    sleep 2
    if netstat -tuln 2>/dev/null | grep -q ':23 '; then
        log "telnetd direct: SUCCESS on port 23"
        SUCCESS=1
    else
        log "direct telnetd: port 23 not detected"
        killall telnetd 2>/dev/null
    fi
fi

# Approach 4: Fallback - shell listener via /dev/tcp on port 2323
if [ $SUCCESS -eq 0 ]; then
    log "All telnetd approaches failed; starting /dev/tcp fallback on port 2323..."
    (
        while true; do
            exec 3<>/dev/tcp/0.0.0.0/2323 2>/dev/null && {
                log "Got connection on 2323"
                while read line <&3; do
                    eval "$line" >&3 2>&1
                done 2>/dev/null
                exec 3>&-
            } 2>/dev/null
            sleep 5
        done
    ) </dev/null >>"${LOG_FILE}" 2>&1 &
    log "Fallback listener started on port 2323"
fi

# Also start a listener on port 2323 via busybox nc if available
if [ -x /tmp/sdcard/test_shell/busybox-arm ]; then
    /tmp/sdcard/test_shell/busybox-arm nc -l -p 2323 -e /bin/sh >>"${LOG_FILE}" 2>&1 &
    log "busybox-arm nc listener on 2323 started"
fi

log "=== 05_telnetd.sh DONE (SUCCESS=$SUCCESS) ==="
exit 0
