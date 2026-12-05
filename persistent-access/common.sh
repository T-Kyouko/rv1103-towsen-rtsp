#!/bin/sh
# Common functions for all test_shell scripts
# Logs to SD card: /tmp/sdcard/test_shell_execution.log (camera side) = mounted SD card

LOG_FILE="/tmp/sdcard/test_shell_execution.log"

log() {
    echo "[$(date)] $*" >> "${LOG_FILE}" 2>&1
    echo "[$(date)] $*"
}

log_cmd() {
    log "CMD: $*"
    "$@" >> "${LOG_FILE}" 2>&1
    return $?
}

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

# Functions are available when this file is sourced
