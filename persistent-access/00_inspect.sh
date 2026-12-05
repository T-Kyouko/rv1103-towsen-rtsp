#!/bin/sh
# Inspect system - runs first

. /tmp/sdcard/test_shell/00_common.sh

log "=== INSPECT STARTED ==="
log "Busybox applets:"
busybox --list 2>&1 | while IFS= read -r line; do log "  $line"; done
log "which nc: $(which nc 2>&1)"
log "which telnetd: $(which telnetd 2>&1)"
log "Process list:"
ps 2>&1 | while IFS= read -r line; do log "  $line"; done
log "=== INSPECT COMPLETE ==="
exit 0
