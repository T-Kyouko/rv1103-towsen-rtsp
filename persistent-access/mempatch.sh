#!/bin/sh
# Apply memory patches to app_boot to suppress reboot syscall
# Offsets from RV1103B app_boot analysis:
#   0x1564a8 (dec: 1411496) -> write 0x00000001 (suppression flag)
#   0x15b694 (dec: 1425556) -> write 0x00000000 (error counter)
#   0x15b698 (dec: 1425560) -> write 0x00000000 (error counter)
#   0x15771c (dec: 1425308) -> write 0x00000000 (error counter)
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

# Write 4 bytes to a process's memory via /proc/PID/mem
# Usage: memwrite <pid> <hex_addr_no_0x> <hex_value_no_0x>
# Example: memwrite 1234 1564a8 00000001
memwrite() {
    local pid="$1"
    local addr_hex="$2"
    local val_hex="$3"
    local memfile="/proc/${pid}/mem"

    # Convert hex address to decimal for dd seek
    local addr_dec
    addr_dec=$(printf "%d" 0x"${addr_hex}" 2>/dev/null)
    if [ -z "$addr_dec" ]; then
        log "memwrite: invalid address 0x${addr_hex}"
        return 1
    fi

    # Convert hex value to 4 bytes little-endian
    local b0 b1 b2 b3
    b0=$(printf "%d" 0x"${val_hex:6:2}" 2>/dev/null)
    b1=$(printf "%d" 0x"${val_hex:4:2}" 2>/dev/null)
    b2=$(printf "%d" 0x"${val_hex:2:2}" 2>/dev/null)
    b3=$(printf "%d" 0x"${val_hex:0:2}" 2>/dev/null)

    if [ -z "$b0" ] || [ -z "$b1" ] || [ -z "$b2" ] || [ -z "$b3" ]; then
        log "memwrite: invalid value 0x${val_hex}"
        return 1
    fi

    # Write 4 bytes little-endian at offset
    printf "\\$(printf '%03o' "$b0")\\$(printf '%03o' "$b1")\\$(printf '%03o' "$b2")\\$(printf '%03o' "$b3")" \
        | dd of="${memfile}" bs=1 seek="${addr_dec}" count=4 conv=notrunc >>"${LOG_FILE}" 2>&1
    return $?
}


log "=== 03_mempatch.sh START ==="

# Find app_boot PID
APP_BOOT_PID=$(ps 2>/dev/null | grep '[a]pp_boot' | head -1 | awk '{print $1}')
if [ -z "$APP_BOOT_PID" ]; then
    log "ERROR: app_boot not running, cannot mempatch"
    log "=== 03_mempatch.sh FAILED ==="
    exit 1
fi

log "Found app_boot PID: ${APP_BOOT_PID}"

# Suppression flag: 0x1564a8 -> 0x00000001
log "Writing suppression flag at 0x1564a8 = 0x00000001 (PID ${APP_BOOT_PID})"
memwrite "${APP_BOOT_PID}" "1564a8" "00000001"
if [ $? -eq 0 ]; then log "  OK"; else log "  FAILED"; fi

# Error counters: zero them out
log "Zeroing error counter at 0x15b694 (PID ${APP_BOOT_PID})"
memwrite "${APP_BOOT_PID}" "15b694" "00000000"
if [ $? -eq 0 ]; then log "  OK"; else log "  FAILED"; fi

log "Zeroing error counter at 0x15b698 (PID ${APP_BOOT_PID})"
memwrite "${APP_BOOT_PID}" "15b698" "00000000"
if [ $? -eq 0 ]; then log "  OK"; else log "  FAILED"; fi

log "Zeroing error counter at 0x15771c (PID ${APP_BOOT_PID})"
memwrite "${APP_BOOT_PID}" "15771c" "00000000"
if [ $? -eq 0 ]; then log "  OK"; else log "  FAILED"; fi

sync
log "=== 03_mempatch.sh DONE ==="
exit 0
