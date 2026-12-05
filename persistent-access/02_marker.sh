#!/bin/sh
# Marker - creates marker file

. /tmp/sdcard/test_shell/common.sh

log "Creating marker file"
touch /tmp/sdcard/test_shell_ran
echo "ran at $(date)" >> /tmp/sdcard/test_shell_log
log "Marker created"
exit 0
