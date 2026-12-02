#!/bin/bash
# find-offsets.sh - Find reboot-related memory offsets in app_boot
#
# This script helps you locate the memory addresses needed for the optional
# reboot-prevention loop in 00_pwn_camera.sh. Offsets vary by firmware version,
# so you must find your own.
#
# Usage: ./find-offsets.sh squashfs-root/bin/app_boot
#
# Requirements: objdump, readelf, strings, python3 + capstone

set -e

if [ $# -lt 1 ]; then
    echo "Usage: $0 <path-to-app_boot>"
    exit 1
fi

BIN="$1"

if [ ! -f "$BIN" ]; then
    echo "Error: $BIN not found"
    exit 1
fi

echo "========================================"
echo "  app_boot Offset Finder"
echo "========================================"
echo ""
echo "Binary: $BIN"
echo ""

# Step 1: Show basic ELF info
echo "=== ELF Header ==="
readelf -h "$BIN" | grep -E "Entry|Type|Machine"
echo ""

# Step 2: Find reboot-related strings
echo "=== Reboot-related strings in .rodata ==="
strings -a "$BIN" | grep -iE "reboot|watchdog|send_err|killall" | head -20
echo ""

# Step 3: Disassemble .text
echo "=== Disassembling .text (this may take a moment) ==="
objdump -d "$BIN" > /tmp/app_boot_disasm.txt 2>/dev/null
TEXT_SIZE=$(readelf -S "$BIN" | grep '\.text' | awk '{print $6}')
echo ".text size: $TEXT_SIZE bytes"
echo "Disassembly saved to /tmp/app_boot_disasm.txt"
echo ""

# Step 4: Search for movw/movt pairs that construct reboot string addresses
echo "=== Searching for reboot string address construction ==="
echo "(Looking for movw/movt pairs near reboot-related strings)"
echo ""

# Get the .rodata address range
RODATA_ADDR=$(readelf -S "$BIN" | grep '\.rodata' | awk '{print $5}')
RODATA_SIZE=$(readelf -S "$BIN" | grep '\.rodata' | awk '{print $6}')
echo ".rodata address: 0x$RODATA_ADDR, size: 0x$RODATA_SIZE"
echo ""

echo "=== movw instructions in .text (potential address construction) ==="
grep -n "movw" /tmp/app_boot_disasm.txt | head -50
echo ""

echo "=== Next steps ==="
echo "1. Look at the reboot-related strings above and note their addresses"
echo "2. Search the disassembly for movw/movt pairs that load those addresses"
echo "3. Trace back to find the reboot handler function"
echo "4. Find the global variables it reads (ldr from .bss/.data.rel.ro)"
echo "5. Those addresses are your FLAG_ADDR and ERR_CNT* values"
echo ""
echo "Example:"
echo "  FLAG_ADDR=0xXXXXXX   # suppression flag (write 1 to skip reboot)"
echo "  ERR_CNT1=0xXXXXXX    # error counter (write 0 to prevent reboot)"
echo ""
echo "Your offsets will differ. Verify by reading /proc/\$(pidof app_boot)/mem"
