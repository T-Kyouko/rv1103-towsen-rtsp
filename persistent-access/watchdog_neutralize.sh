#!/bin/sh
# Neutralize app_watchdog so it doesn't kill app_boot
# app_watchdog checks ps for "/bin/app_media" every 6s. If missing, killall app_boot.
# We create a fake /bin/app_media process so watchdog_core() sees it as running.
# Logs to SD card

. /tmp/sdcard/test_shell/common.sh

log "=== 04_watchdog_neutralize.sh START ==="

# Kill any running app_watchdog
log "Killing app_watchdog..."
killall app_watchdog 2>/dev/null
sleep 1
killall -9 app_watchdog 2>/dev/null

# Create a dummy app_media script that just sleeps forever
cat > /tmp/fake_app_media.sh << 'FAKEEOF'
#!/bin/sh
while true; do sleep 86400; done
FAKEEOF
chmod +x /tmp/fake_app_media.sh

# Start the fake app_media in background
/tmp/fake_app_media.sh &
FAKE_PID=$!
log "Started fake_app_media PID ${FAKE_PID}"

# Try to make /bin/app_media point to it (if /bin is writable)
if [ -w /bin ]; then
    rm -f /bin/app_media 2>/dev/null
    ln -sf /tmp/fake_app_media.sh /bin/app_media 2>/dev/null
    if [ -L /bin/app_media ]; then
        log "Created /bin/app_media symlink -> /tmp/fake_app_media.sh"
    else
        log "Failed to create /bin/app_media symlink (read-only?)"
    fi
else
    log "/bin is read-only, skipping symlink"
fi

# Also create /mnt/app_fast/app_media which watchdog also checks
rm -f /mnt/app_fast/app_media 2>/dev/null
mkdir -p /mnt/app_fast 2>/dev/null
ln -sf /tmp/fake_app_media.sh /mnt/app_fast/app_media 2>/dev/null
if [ -L /mnt/app_fast/app_media ]; then
    log "Created /mnt/app_fast/app_media symlink"
fi

# Verify ps shows app_media
sleep 1
if ps 2>/dev/null | grep -q '[a]pp_media'; then
    log "VERIFIED: app_media appears in ps output - watchdog should be satisfied"
else
    log "WARNING: app_media NOT in ps output - watchdog may still kill app_boot"
fi

log "=== 04_watchdog_neutralize.sh DONE ==="
exit 0
