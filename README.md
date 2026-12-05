# RV1103 Towsen IP Camera — Local RTSP Access

Get local RTSP video streams from the **7MOOBOX BCR2 V10 / Towsen IP camera**
(Rockchip RV1103B, Cortex-A7) without requiring the vendor cloud app or paid
subscription.

This camera pushes users toward a mobile-app-only setup and a paid cloud
service, but the local RTSP server (`/moobox/mortsp`) already exists in the
firmware — it just isn't started by default. This project documents how to
unlock it.

## What Works

| Feature | Status |
|---------|--------|
| Root shell via telnet (ports 23, 2323) | ✅ |
| RTSP main stream (HEVC/H.265, 2560×1440) | ✅ `rtsp://<ip>:8554/stream0:0` |
| RTSP sub stream (AVC/H.264, 640×360) | ✅ `rtsp://<ip>:8554/stream0:1` |
| Persistent across reboots | ✅ via SD card `test_shell/` scripts |
| AI object detection | ❌ RKNN models missing/corrupt |

## Prerequisites

- SPI flash programmer (e.g., CH341A) — only needed for initial firmware dump
- SD card (FAT32/exFAT)
- VLC Media Player or any RTSP client
- Telnet client

## Quick Start

1. Flash the SD card with the scripts from `persistent-access/`
2. Insert SD card into camera, power on
3. Wait ~30 seconds for boot
4. Connect: `telnet <camera-ip> 23`
5. Open VLC: `rtsp://<camera-ip>:8554/stream0:1`

## What's in this repo

```
firmware-extraction/   # How to dump and extract the SPI flash (EROFS rootfs)
persistent-access/     # SD card scripts for telnet + RTSP
rtsp/                  # Simple HTML viewer for the RTSP streams
findings/              # Notes on AI features and other discoveries
```

## How it works

The camera's init system runs `/usr/bin/check_test_shell.sh` at boot, which
mounts the SD card and executes all `*.sh` scripts in
`/mnt/sdcard/test_shell/` (on this camera it mounts at `/tmp/sdcard/`).
This gives us root execution without modifying the firmware.

The scripts run alphabetically. The main entry point is
`persistent-access/01_persistent_listener.sh`, which:

1. Waits for network IP (`01_persistent_listener.sh` — wait logic inlined)
2. Mounts `/dev/pts` (required for telnetd to allocate terminals)
3. Applies memory patches to suppress reboot (`mempatch.sh`)
4. Creates a fake `/bin/app_media` process so `app_watchdog` doesn't kill
   `app_boot` (`watchdog_neutralize.sh`)
5. Starts telnetd on port 23 with multiple fallback approaches (`telnetd.sh`)
6. Starts a netcat listener on port 2323
7. Starts `mortsp` RTSP server on port 8554 (`rtsp.sh`)
8. Starts a persistent background loop that restarts anything that dies
   (`persistent_loop.sh`)

**Important:** The reboot-prevention memory offsets in `mempatch.sh` are
included for this specific RV1103B firmware. They may differ on other
firmware versions — use `readelf`, `strings`, and `objdump` on your own
`app_boot` binary to find your own if needed.

## RTSP Stream URLs

```
rtsp://<camera-ip>:8554/stream0:0   # Main stream, HEVC 2560×1440
rtsp://<camera-ip>:8554/stream0:1   # Sub stream, AVC 640×360
```

## AI Features

The camera is marketed with AI capabilities, but the RKNN model files required
for Rockchip NPU inference are missing or corrupt on this firmware. Object
detection (`ROCKIVA`) fails to initialize. Only basic IVS motion detection
works. See `findings/ai-features.md` for details.

## ⚠️ What's NOT in this repo

- Root password hash
- Cracked credentials

These are intentionally omitted to prevent abuse against other devices.

## License

MIT — see LICENSE file. This research was performed on personally owned
hardware for educational purposes. Use at your own risk.

## Credits

Reverse engineering performed on personally owned 7MOOBOX BCR2 V10 hardware.
Firmware dumped via CH341A + flashrom. Analysis performed with objdump,
readelf, strings, and Python capstone.