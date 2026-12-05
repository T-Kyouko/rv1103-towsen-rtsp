# Persistent Access Scripts

SD card scripts that run at boot via `/usr/bin/check_test_shell.sh`. The camera's
init system mounts the SD card and executes all `*.sh` scripts in
`/mnt/sdcard/test_shell/` (note: on this camera it mounts at `/tmp/sdcard/`,
not `/mnt/sdcard/`).

All scripts log to `/tmp/sdcard/test_shell_execution.log` on the SD card.

## Files

| File | Purpose |
|------|---------|
| `00_pwn_camera.sh` | **Main script** — memory patches, telnetd on 23/2323, app_media + mortsp |
| `00_wait_net.sh` | Wait for IP address on iot0/eth0/wlan0 |
| `00_inspect.sh` | Inspect system at boot (busybox applets, processes, network) |
| `01_exfil.sh` | Exfiltrate credentials and system info to SD card |
| `02_marker.sh` | Create marker file on SD card to confirm script ran |
| `03_mempatch.sh` | Write reboot-suppression flag + zero error counters in app_boot memory |
| `04_watchdog_neutralize.sh` | Kill app_watchdog, create fake /bin/app_media |
| `05_telnetd.sh` | Start telnetd (inetd → standalone → direct fallback) |
| `06_rtsp.sh` | Start `/moobox/mortsp` RTSP server on port 8554 |
| `07_persistent_loop.sh` | Background loop: restart telnetd/RTSP, re-apply mempatches |
| `08_persistent_listener.sh` | Main entry point — runs all steps in order |
| `09_disable_watchdog.sh` | Standalone watchdog neutralizer (/dev/watchdog methods) |
| `busybox-arm` | Static busybox binary (standalone telnetd/nc fallback) |
| `common.sh` | Shared `log()` + `memwrite()` functions |
| `fake_app_media.sh` | Dummy sleep loop for watchdog satisfaction |

## Usage

1. Copy all files from `persistent-access/` to your SD card at `test_shell/`
2. Make scripts executable: `chmod +x test_shell/*.sh`
3. **Edit `03_mempatch.sh`** — offsets are pre-filled for this specific RV1103B
   firmware. If they don't work on your camera, see "Finding Your Own Offsets" below.
4. Insert SD card into camera, power on
5. Wait ~30 seconds, then telnet in: `telnet <camera-ip> 23`

## RTSP Streams

```
rtsp://<camera-ip>:8554/stream0:0   # Main stream, HEVC 2560×1440
rtsp://<camera-ip>:8554/stream0:1   # Sub stream, AVC 640×360
```

## How it works

1. `00_pwn_camera.sh` runs first alphabetically:
   - Mounts `/dev/pts` (telnetd needs ptys)
   - Writes reboot-suppression flag + zeroes error counters in `app_boot` memory
   - Starts continuous memory editing loop (every 1 second)
   - Starts telnetd restart loops on ports 23 and 2323
   - Starts `/tb/app_media` and `/moobox/mortsp`

2. `04_watchdog_neutralize.sh` creates a fake `/bin/app_media` process so
   `app_watchdog` doesn't `killall app_boot`.

3. `07_persistent_loop.sh` runs in the background, restarting anything that dies.

## Finding Your Own Offsets

The memory offsets in `03_mempatch.sh` work for this specific RV1103B firmware.
If they don't match your camera, extract `app_boot` and analyze it:

```bash
readelf -h squashfs-root/bin/app_boot   # note .data/.bss addresses
strings -a -t x squashfs-root/bin/app_boot | grep -iE 'reboot|killall|send_err|watchdog'
objdump -d squashfs-root/bin/app_boot > app_boot.dis
# Trace string addresses back to global variables via movw/movt + ldr
```

Then edit `03_mempatch.sh` with your addresses:
- `FLAG_ADDR` — suppression flag (write `0x00000001` to skip reboot)
- `ERR_CNT*_ADDR` — error counters (write `0x00000000` to prevent threshold reboot)

## What's NOT included

- Root password hash
- Cracked credentials
