# Persistent Access Scripts

SD card scripts that run at boot via `/usr/bin/check_test_shell.sh`. The camera's
init system mounts the SD card and executes all `*.sh` scripts in
`/mnt/sdcard/test_shell/`.

## Files

| File | Purpose |
|------|---------|
| `00_pwn_camera.sh` | Main script: mounts /dev/pts, starts telnetd + RTSP |
| `find-offsets.sh` | Helper to find reboot-prevention memory offsets |

## Usage

1. Copy `00_pwn_camera.sh` to your SD card at `test_shell/00_pwn_camera.sh`
2. Make it executable: `chmod +x test_shell/00_pwn_camera.sh`
3. Insert SD card into camera, power on
4. Wait ~30 seconds, then telnet in: `telnet <camera-ip> 23`

## RTSP Streams

```
rtsp://<camera-ip>:8554/stream0:0   # Main stream, HEVC 2560×1440
rtsp://<camera-ip>:8554/stream0:1   # Sub stream, AVC 640×360
```

## Reboot Prevention (Optional)

The script `00_pwn_camera.sh` includes a commented-out reboot-prevention loop
that writes to `app_boot`'s memory via `/proc/$pid/mem`. The exact memory
offsets vary by firmware version.

To find your own offsets:

```bash
./find-offsets.sh squashfs-root/bin/app_boot
```

Then edit `00_pwn_camera.sh` and uncomment the reboot-prevention section with
your addresses.

## What's NOT included

- Root password hash
- Exact memory offsets (they differ by firmware version)
- Cracked credentials

These are intentionally omitted. See `find-offsets.sh` if you need to find
your own offsets.
