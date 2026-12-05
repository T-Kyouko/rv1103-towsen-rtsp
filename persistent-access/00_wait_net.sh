#!/bin/sh
# Wait for network interface to get an IP address

MAX_WAIT=60
INTERVAL=2
WAITED=0

# If sourced, LOG_FILE and log function may not be available yet
# Use simple echo for now
echo "[$(date)] Waiting for network interface iot0 to get IP..."

while [ $WAITED -lt $MAX_WAIT ]; do
    IP=$(ifconfig iot0 2>/dev/null | grep 'inet addr:' | cut -d: -f2 | cut -d' ' -f1)
    if [ -n "$IP" ] && [ "$IP" != "0.0.0.0" ]; then
        echo "[$(date)] Got IP: $IP on iot0"
        # Use return if sourced, exit if run directly
        if [ "${0##*/}" = "00_wait_net.sh" ]; then
            exit 0
        else
            return 0
        fi
    fi
    
    for iface in eth0 wlan0; do
        IP=$(ifconfig $iface 2>/dev/null | grep 'inet addr:' | cut -d: -f2 | cut -d' ' -f1)
        if [ -n "$IP" ] && [ "$IP" != "0.0.0.0" ]; then
            echo "[$(date)] Got IP: $IP on $iface"
            if [ "${0##*/}" = "00_wait_net.sh" ]; then
                exit 0
            else
                return 0
            fi
        fi
    done
    
    sleep $INTERVAL
    WAITED=$((WAITED + INTERVAL))
    echo "[$(date)] Still waiting... (${WAITED}s/${MAX_WAIT}s)"
done

echo "[$(date)] ERROR: No IP after ${MAX_WAIT}s"
if [ "${0##*/}" = "00_wait_net.sh" ]; then
    exit 1
else
    return 1
fi
