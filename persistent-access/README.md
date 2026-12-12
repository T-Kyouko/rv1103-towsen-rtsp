# Persistent Access Scripts

> **Legacy method — superseded.** These SD-card scripts hack the *stock*
> firmware at boot (memory-patching `app_boot`, a fake `app_media` for the
> watchdog, stock `mortsp`). They are kept for reference and for trying
> things without flashing. The supported path is now the **modified
> firmware** (see the repo-root README): install it via the stock OTA
> updater with `BC7telnet.bin` on the SD card, or flash `fw_telnet.bin`
> with a CH341A. The modified firmware needs none of this.

SD card scripts that run at boot via `/usr/bin/check_test_shell.sh`. The camera's
init system mounts the SD card and executes all `*.sh` scripts in
`/mnt/sdcard/test_shell/` (note: on this camera it mounts at `/tmp/sdcard/`,
not `/mnt/sdcard/`).

All scripts log to `/tmp/sdcard/test_shell_execution.log` on the SD card.

## Files

| File | Purpose |
|------|---------|
| `01_persistent_listener.sh` | **Main entry point** — runs all steps in order (waits for IP, mounts /dev/pts, applies mempatches, neutralizes watchdog, starts telnetd + RTSP + persistent loop) |
| `common.sh` | Shared `log()` + `memwrite()` functions |
| `fake_app_media.sh` | Dummy sleep loop for watchdog satisfaction |
| `mempatch.sh` | Write reboot-suppression flag + zero error counters in app_boot memory (has `memwrite()` inlined + sources common.sh) |
| `persistent_loop.sh` | Background loop: restart telnetd/RTSP, re-apply mempatches |
| `rtsp.sh` | Start `/moobox/mortsp` RTSP server on port 8554 |
| `telnetd.sh` | Start telnetd (inetd → standalone → direct fallback) |
| `watchdog_neutralize.sh` | Kill app_watchdog, create fake /bin/app_media |
| `busybox-arm` | Static busybox binary (standalone telnetd/nc fallback) |

## Usage

1. Copy all files from `persistent-access/` to your SD card at `test_shell/`
2. Make scripts executable: `chmod +x test_shell/*.sh`
3. **Edit `mempatch.sh`** — offsets are pre-filled for this specific RV1103B
   firmware. If they don't work on your camera, see "Finding Your Own Offsets" below.
4. Insert SD card into camera, power on
5. Wait ~30 seconds, then telnet in: `telnet <camera-ip> 23`

## RTSP Streams

```
rtsp://<camera-ip>:8554/stream0:0   # Main stream, HEVC 2560×1440
rtsp://<camera-ip>:8554/stream0:1   # Sub stream, AVC 640×360
```

## How it works

1. `01_persistent_listener.sh` runs at boot (alphabetically after `00_*` scripts if present):
   - Waits for network IP on iot0/eth0/wlan0 (inlined, ~60s max)
   - Mounts `/dev/pts` (telnetd needs ptys)
   - Applies memory patches to suppress reboot (`mempatch.sh`)
   - Creates fake `/bin/app_media` so `app_watchdog` doesn't kill `app_boot` (`watchdog_neutralize.sh`)
   - Starts telnetd on port 23 with multiple fallback approaches (`telnetd.sh`)
   - Starts a netcat listener on port 2323
   - Starts `mortsp` RTSP server on port 8554 (`rtsp.sh`)
   - Starts a persistent background loop that restarts anything that dies (`persistent_loop.sh`)

2. `mempatch.sh` writes the reboot-suppression flag (`0x00000001`) to
   `0x1564a8` and zeroes error counters at `0x15b694`, `0x15b698`, `0x15771c`
   in `app_boot` memory via `/proc/$PID/mem`.

3. `watchdog_neutralize.sh` kills `app_watchdog` and starts a dummy
   `/bin/app_media` process so the watchdog's `ps` check passes.

4. `persistent_loop.sh` runs in the background, restarting telnetd, RTSP,
   and re-applying mempatches if `app_boot` restarts.

## Finding Your Own Offsets

The memory offsets in `mempatch.sh` work for this specific RV1103B firmware.
If they don't match your camera, extract `app_boot` and analyze it:

```bash
readelf -h squashfs-root/bin/app_boot   # note .data/.bss addresses
strings -a -t x squashfs-root/bin/app_boot | grep -iE 'reboot|killall|send_err|watchdog'
objdump -d squashfs-root/bin/app_boot > app_boot.dis
# Trace string addresses back to global variables via movw/movt + ldr
```

Then edit `mempatch.sh` with your addresses:
- `FLAG_ADDR` — suppression flag (write `0x00000001` to skip reboot)
- `ERR_CNT*_ADDR` — error counters (write `0x00000000` to prevent threshold reboot)

## What's NOT included

- Root password hash
- Cracked credentials
