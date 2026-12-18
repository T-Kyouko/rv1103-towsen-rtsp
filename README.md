# RV1103 Towsen IP Camera — Local RTSP Access

Remove the vendor cloud dependency from the **7MOOBOX BCR2 V10 / Towsen IP
camera** (Rockchip RV1103B, Cortex-A7) and run it fully locally: root telnet
shell, local RTSP streams with audio, and none of the vendor `app_*`
control binaries.

The stock firmware eventually boots its own stack (`app_boot`,
`app_watchdog`, `mortsp`, …) which phones home to a paid cloud service. The
**modified firmware** in this repo replaces that stack:

- a tiny freestanding daemon (`mcu_heart`) emulates the heartbeat the
  camera's WiFi-module MCU needs, so the board is not watchdog-reset,
- WiFi association + DHCP are driven through the MCU the same way stock
  firmware does (credentials are read from the camera's param partition at
  runtime — never baked into the firmware),
- our own RTSP server (`rtspd`) takes over the video feed that the stock
  `mortsp` used to serve, fed by `app_media` acting purely as the
  sensor/ISP/encode engine (it contains no reboot/watchdog logic of its
  own — audited).

You can install it **without opening the camera**, using the stock OTA
updater over the SD card (next section), or by flashing the full image with
a CH341A programmer.

## What Works

| Feature | Status |
|---------|--------|
| Root shell via telnet (port 23) | ✅ |
| RTSP main stream (HEVC/H.265, 2560×1440 + audio) | ✅ `rtsp://<ip>:554/chn0` |
| RTSP sub stream (AVC/H.264, 640×360 + audio) | ✅ `rtsp://<ip>:554/chn1` |
| Persistent across reboots | ✅ modified rootfs in SPI flash |
| No vendor cloud / `app_*` control binaries | ✅ removed (see below) |
| AI person detection boxes | ✅ working, drawn by `app_media` (see [AI findings](findings/ai-features.md)) |

## Installing via the stock OTA updater (no programmer needed)

The stock firmware's SD-card OTA path accepts our custom package as-is. The
updater (`ota` → `app_boot`, plus the standalone `minota`) verifies packages
with **CRC32 only — there is no signature check** — so a package built for
this camera model flashes cleanly. Reverse-engineered format details are in
`custom-firmware/make_ota.py` and summarised under
[Building your own](#building-your-own) below.

1. Format an SD card (FAT32 or exFAT).
2. Create a folder named `upgrade` in the root of the card. Use an
   **otherwise empty card** — the stock firmware also runs anything it finds
   in `test_shell/`, so don't mix old helper scripts in.
3. Copy **`BC7telnet.bin`** (in this repo, md5
   `6d1714da83c23b354e8a3fd9307723e2`) into that folder — i.e. the file
   must end up at `upgrade/BC7telnet.bin`. The file name must start with
   `BC7` — that's what the stock boot script looks for. Verify the md5
   after copying.
4. Insert the card, then power the camera on (power-cycle, not just reboot
   from the app — the card must be present at power-on). The stock script
   scans `upgrade/` within the first seconds of boot, and looks for `BC7*`
   there.
5. Wait ~3 minutes max. The camera flashes the rootfs partition only (the
   bootloader, kernel, and userdata are untouched) and reboots into the
   modified firmware. During the flash the camera is unreachable; it comes
   back as the custom firmware shortly after.
6. Connect: `telnet <camera-ip> 23`, or open
   `rtsp://<camera-ip>:554/chn1` in VLC. (Measured on BCR2 V10: boot log
   started and network was back at ~25–30 s after power-on; telnet and
   RTSP were open then.)

   There is also a **status dashboard** at `http://<camera-ip>:8080/` which
   plays the sub-stream in the browser and shows battery, RSSI, temperature,
   SD usage and the heartbeat state — see [Status dashboard](#status-dashboard-and-browser-video).

**What you'll see on the card afterwards:** the `upgrade/` folder is empty
(the stock script deletes the package after staging it), and the card root
has `boot.log`, `heart.log`, `rtspd.log` and `dmesg.log` appended/rewritten
every 10 s by the new firmware. `heart.log` showing `src=mtd5` (or
`src=sdcard` if you added a `wifi.conf`) confirms WiFi came up. If telnet
and RTSP never open, pull the card and read `boot.log`/`dmesg.log` — that
is what they are for.

**Before flashing, baseline-check the stock camera:** telnet (23) should
be closed; the vendor app works. After the OTA telnet, RTSP (554), the
web dashboard (8080) and ONVIF (80) should be open, and the vendor app
will no longer work (its back-end services are gone) — that's expected.

### WiFi credentials (provisioning after flashing)

The modified firmware reads WiFi credentials at runtime — **none are baked
into the image**. Resolution order:

1. **`wifi.conf` on the SD card** — `ssid=<network>` / `psk=<password>`,
   one per line, `#` comments and blank lines ok (see `wifi.conf.example`
   in this repo). The file on the card root appears in the booted camera
   at `/tmp/sdcard/wifi.conf`.
2. **The camera's param partition** (`/dev/mtd5`, SSID @1025, PSK @1153) —
   i.e. the credentials the camera already used with the stock firmware and
   vendor app. On an already-provisioned camera, **no action needed**.

`mcu_heart` tries the SD file first, then the param partition. It re-reads
both on **every reconnect attempt**, so a `wifi.conf` that appears later
(card mounted late, inserted, or edited) is picked up without a reboot.
`wifi.conf` wins over the partition, so a card lets you re-home a camera to
a different network; removing it makes the camera fall back to the partition
credentials.

**Self-heal.** The camera is often mounted somewhere you can't reach, so it
recovers on its own: it reacts to the MCU's WiFi-disconnect event and also
polls whether `iot0` still holds an address, then re-associates and
re-applies the lease. Verified on hardware by clearing the interface
address — the camera had its address, route and DNS back within 10 s, and
the log showed it re-reading the credential source (`src=sdcard`, or
`src=mtd5` when the SD file was hidden).

Verified on hardware (BCR2 V10, OTA-flashed image): with `wifi.conf` on the
card the boot log reports `src=sdcard`, the MCU returns the lease, and
address/route/DNS are applied; with the file removed the same boot reports
`src=mtd5`.

### **Static IP (optional).** Add `ip=`, `mask=`, `gw=` and `dns=` lines to
`wifi.conf` and `mcu_heart` will use those instead of the addresses the
MCU obtains via DHCP (see the commented example in `wifi.conf.example`).
Choose an address your DHCP server won't hand out elsewhere. Changes are
picked up within ~30 s (a watchdog re-reads the file and reconnects).
Quirk: pinging the static address gets no reply — the MCU only answers
ICMP at its own DHCP lease — but telnet/RTSP/ONVIF/dashboard all work.

Freeing the SD card: opt-in persistence to the param partition

If the camera will be mounted somewhere you can't easily reach, you can have
the SD-card credentials copied into the camera's own param partition
(`/dev/mtd5`) so the card can be taken out afterwards. This is **opt-in** —
add a line to `wifi.conf`:

```
ssid=YourNetworkName
psk=YourPassword
persist=1        # write these into /dev/mtd5, then the card can be removed
```

`mcu_heart` then rewrites just the 4 KiB flash block holding the credentials
and reads it back to verify, logging `persist: credentials written to
/dev/mtd5 and verified`. Afterwards the camera connects with `src=mtd5` and
the card is no longer needed. If the partition already holds the same
credentials it skips the write entirely (`persist: mtd5 already holds these
credentials, skipping write`), so re-flashing the card doesn't wear the
flash. `persist=force` rewrites even when the contents match.

Details and caveats, because this touches raw flash:

- Only the credential fields are changed. The block is read first and written
  back otherwise byte-identical; verification on hardware showed exactly one
  byte differing (a flag) when the credentials were already in place, so the
  partition's other contents — **including the camera's SN and MAC** — are
  preserved.
- The param partition has no journal. A power cut in the middle of the 4 KiB
  erase/write can leave that block undefined. That is the reason this is
  opt-in rather than automatic, and why it matters if the camera is out of
  reach.
- The layout (`base + 0` flag, `+1` SSID 128 B, `+129` PSK 128 B, `+257`
  flag) comes from the stock `app_boot` binary; stock firmware also keeps a
  checksum/other state in the same block, so after persisting from this
  firmware a return to stock provisioning may need the app to re-save WiFi.
- Remove the `persist=` line once done, or leave it — with matching
  credentials the write is skipped either way.

The vendor app cannot provision a camera running this firmware (it expects
the stock firmware's services), so **this SD-card file is the way to change
or recover WiFi credentials** — e.g. a camera that was paired by the Towsen
app to a network you don't control, or stale credentials in the partition.

How the stock chain works: `check_sd_ota.sh` finds the `BC7*` file →
`iot heart 0` (disables the MCU watchdog for the duration of the flash) →
`ota -f` stages it as `/tmp/soc_fw.bin` and sets `/tmp/enableota` →
`check_minota.sh` runs `minota -f /tmp/soc_fw.bin`, which CRC-checks the
package, inflates it chunk by chunk, writes `/dev/mtd8`, verifies, and
reboots. The modified firmware keeps both watcher scripts in its `rcS`, so
later updates can be applied the same way.

> **Recovery:** the OTA package writes only the rootfs partition. If anything
> goes wrong, reflash **your own** stock dump with a CH341A:
> `flashrom -p ch341a_spi -c "XM25QH128D" -w firmware_backup.bin`.
> Dump it first (`flashrom -p ch341a_spi -c "XM25QH128D" -r firmware_backup.bin`)
> and keep it private: it contains the camera's WiFi credentials in the param
> partition, so it is deliberately **not** included in this repository. The
> full modified image can likewise be flashed directly:
> `flashrom -p ch341a_spi -c "XM25QH128D" -w fw_telnet.bin` (built from your
> stock dump with `custom-firmware/fw.py`; only the rootfs partition differs).

## What changed in the modified firmware

Only the rootfs (EROFS) partition differs from stock; everything else in the
16 MiB image is byte-identical. Changes, in boot order (`rcS`):

1. **Vendor control stack removed.** `app_boot`, `app_watchdog`, `mortsp`
   and the other `app_*` binaries are never started. (The binaries still
   sit in the userdata squashfs; they're simply not executed.)
2. **`app_media` kept — as a pure media engine.** Rockchip's ISP/MPP stack
   (rkaiq 3A, encoder) is statically linked inside `app_media` with no
   standalone libraries on the device, so we keep running it, first thing
   at boot, purely to produce encoded frames on a localhost feed
   (TCP 5002 + UDP 5001). A full-binary audit found no reboot or watchdog
   logic in it; all reset timers lived in `app_boot`.
3. **Boots the hardware the stock way:** MTD/SPI-NOR modules → `mdev` →
   mount `/moobox` (userdata) → SD/mmc modules → AIC8800 WiFi driver.
4. **`mcu_heart` replaces `app_boot`.** A ~few-KB freestanding daemon
   speaks the vendor MCU protocol over netlink (proto 30, pid 100):
   the 1 Hz heartbeat (`0xb0`) plus status poll (`0x2d`) the external MCU
   needs to not reset the board. It reads WiFi credentials at runtime
   (SD-card `wifi.conf` first, falling back to `/dev/mtd5`) and issues the
   MCU's connect command (`0x60`); the MCU associates and DHCPs internally,
   then reports the lease (`EV_NET`), which `mcu_heart` applies
   (address/route/DNS) and ACKs. It also supervises the link: on the MCU's
   disconnect event or when `iot0` loses its address it re-reads the
   credentials and reconnects, so an unreachable camera recovers by itself.
   Note the kernel has no cfg80211/nl80211/wext, so `wpa_supplicant`/`iw`
   cannot drive this radio — the driver's private ioctl path was tested and
   does **not** produce a usable association; the MCU path above is the
   working one.
5. **`rtspd` replaces `mortsp`.** Our own RTSP server reassembles
   `app_media`'s chunk-framed feed (16-byte chunk header, magic `0x6868`;
   25-byte frame header with channel/type/timestamp) and serves:
   - `/chn0` — main channel, **HEVC** + G.711 audio
   - `/chn1` — sub channel, **H.264 640×360** + audio

   RTP goes out over UDP (or TCP-interleaved). Because the AIC8800 WiFi
   drops UDP bursts, the server paces frames by RTP timestamp and paces
   FU fragments (3 ms) — that took UDP delivery from ~30 % to near-lossless.
6. **SD-card logging:** when a card is automounted, boot state, heartbeat
   log, rtspd log and `dmesg` are mirrored to it every 10 s, so a failed
   boot can be diagnosed by pulling the card (no UART needed).
7. **Stock OTA watchers kept** (`check_sd_ota.sh`, `check_minota.sh`) so the
   camera stays updatable via SD card. `mcu_heart` is never killed during
   an update, so the heartbeat continues through the flash.
8. **Root telnet shell on port 23** (`telnetd -l /bin/sh`).

## RTSP Stream URLs (modified firmware)

```
rtsp://<camera-ip>:554/chn0   # Main stream, HEVC 2560×1440 + audio
rtsp://<camera-ip>:554/chn1   # Sub stream, AVC 640×360 + audio
```

(With the legacy SD-script method below, stock `mortsp` serves the same
cameras as `stream0:0` / `stream0:1`.)

## The camera also syncs its clock by SNTP (in `alertd`: `pool.ntp.org`,
retries until the network is up, then hourly) — previously it booted to a
bogus 2021 date. The dashboard battery card shows the MCU boot reason
(poweron/poweroff/reset/…) parsed from the MCU status event, and the raw
PIR temperature ADC field (this hardware reports 0 — shown as-is).
**Automatic recovery (permanent).** `rcS` now supervises `rtspd` (the RTSP
server on 554) and restarts it if it ever exits, and a log janitor caps every
`/tmp` log at 256 KB every 10 s. This matters because `/tmp` is a 10 MB tmpfs
whose pages count as RAM: previously unbounded logs filled it, pushed the SoC
into OOM (killing `app_media`/`rtspd`), and with no `rtspd` supervisor the
web UI stayed up while video silently died after ~24 h. Both are now baked
into the firmware, so a reboot or a crashed `rtspd` self-heals.

A debug hook in `mcu_heart` accepts `/tmp/setled` (first integer =
SetBatLed value); on mains power every tested value (0–6) left the LED
solid blue, i.e. the LED appears to be MCU-driven automatically.

Status dashboard and browser video

`http://<camera-ip>:8080/` — a small web server (`webmon`) that needs no app
and no cloud:

| Endpoint | What |
|---|---|
| `/` | dashboard: live video + battery, network, system, storage, heartbeat, processes |
| `/api/status` | the same data as JSON |
| `/init.mp4`, `/stream.mp4` | fragmented MP4 of the sub-stream, for MSE players |
| `/bat.txt` | raw MCU status (state, voltage, current, RSSI) |
| `/snapshot.jpg` | one-shot 640×360 JPEG snapshot from `app_media`'s encoder |
| `/api/ir?mode=day\|night\|wl` | force IR mode: day (IR-cut in, illuminators off), night, or white-light |

It is deliberately **sub-stream only** (chn1, 640×360 H.264): browsers can't
play RTSP, so `webmon` muxes the sub-stream into fragmented MP4 and the page
plays it with MediaSource. The 4K/HEVC main stream is never touched.

How it fits together, and the limits found on this hardware:

- `webmon` is an **RTSP client of `rtspd`** (`/chn1`, interleaved TCP), not a
  consumer of `app_media` directly — `app_media` accepts a single feed client
  and `rtspd` already owns it.
- SPS/PPS are taken from `rtspd`'s SDP (`sprop-parameter-sets`), so the init
  segment is correct even on a late join; a background child refreshes it every
  20 s and survives `rtspd` restarts.
- The camera has ~23 MB RAM, so the page is intentionally light and the muxer
  buffers are small.
- `app_media` has been observed to exit by itself (~35 s after boot), which
  silently kills all video; `rcS` therefore supervises it — but only restarts
  it after 3 consecutive misses, because an eager restart loop exhausted the
  process table on this box.
- Wireless byte counters read 0: the MCU owns the WiFi link, so `iot0`'s
  netdev counters never move. Battery is reported by the MCU as voltage and a
  charge state; there is **no true percentage** in the protocol, so the
  dashboard maps voltage linearly (2.7 V = 0%, 4.2 V = 100%) and decodes the
  MCU charge-state bitfield the same way stock `app_boot` does.

## Alerts (email / webhook / speaker)

`alertd` watches the battery, SD card, AI detections and boot state, and
notifies you over whichever channels you configure in **`alert.conf`** on
the SD card root (see `alert.conf.example`):

- **HTTP webhook** — JSON POST (`{"event":"battery_low",…}`) to any LAN
  endpoint: self-hosted ntfy/Gotify, a Home Assistant webhook, or a tiny
  script on any always-on LAN host. With `ping=300` it also sends a
  heartbeat, so the receiving service can alert you if the camera dies.
- **Email** — plain SMTP to a LAN relay (`smtp=…`, `email=…`); no TLS/auth
  exists on the camera, so point it at a local relay (e.g. postfix), not
  Gmail. SMS works through your carrier's email-to-SMS gateway address
  used as the recipient, or by having the webhook receiver call your
  SMS/push service of choice.
- **Speaker tones** — ⚠️ currently **disabled by default**: the
  audio-output start (`AO_START`) alertd sends writes app_media's sensor
  ROI sysfs with the args we use, which kills the video feed ~17 s after
  boot (verified 2026-12-14; even stock mortsp then gets no video; only a
  reboot with tones off recovers). Webhook/email are unaffected. The tone
  patterns / per-event keys (`speak_person`, `speak_battery`, `speak_sd`,
  `speak_boot`, `person_cooldown`) remain in the config, but leave
  `speak=0` until mortsp-compatible AO_START parameters are found.

Events: `boot`, `battery_low` (≤ ~23% while discharging, repeats 6-hourly)
+ `battery_ok` recovery, `sd_low` (<5% free), `sd_absent`, `person`
(AI detection edge), `heartbeat`. Per-event toggles and a volume knob are
in `alert.conf`; changes are picked up within a minute, no reboot.

## ONVIF

A minimal ONVIF responder (`custom-firmware/onvifd.c`) runs on port 80 with
WS-Discovery on UDP 3702, so camera apps can **autodiscover** the camera
instead of needing a full RTSP URL typed in:

- Discovery (Probe → ProbeMatches) advertises
  `http://<camera-ip>:80/onvif/device_service`.
- SOAP services implemented: device info/capabilities/services, media
  profiles + stream URIs, imaging settings/options, and a notification-free
  events pull-point. No authentication (the RTSP server has none either).
- Two profiles are offered, **sub-stream first**: `profile_sub`
  (H.264 640×360 → `rtsp://<ip>:554/chn1`) and `profile_main`
  (H.265 2560×1440 → `rtsp://<ip>:554/chn0`). Several apps default to
  Profiles[0] and cannot decode HEVC, hence the ordering.
- For manual add in an app: IP `<camera-ip>`, ONVIF port **80**.
- Plain RTSP clients that only accept IP + port also work on **554**:
  root/unknown paths and common aliases (`/stream1`, `subtype=1`, …)
  resolve to the H.264 sub-stream; use `/chn0` explicitly for the HEVC main.

## SD recording

`recorder` (auto-started by `rcS`) records the H.264 sub-stream as rolling
60-second fMP4 segments (`seg_NNNNNN.mp4`) into `/rec/` on the SD card,
pruning *before* opening each new segment, oldest-first, once the folder passes ~70% of the card (AI event snapshots are likewise capped at 200 files, and the SD boot log at ~1 MB), so the card cannot fill up and stall recording. It idles
quietly when no card is mounted, so insert a card sized for a few days of
sub-stream footage (roughly 5–10 GB/day at 640×360) and it just runs. This
is a standalone fallback — for vehicles/plates hosts should record the
main stream, see below.

Practical notes for mounting the camera in a window watching a driveway:
the PIR is useless through glass, and the IR illuminators reflect off the
window at night — use the dashboard's **IR Day** button after dark and rely
on street/porch light (colour picture, no blow-out), or use IR Night only
in an open doorway/outside. Plate reads need the main stream on a host
(e.g. Frigate recording `chn0` while detecting on `chn1`); the on-camera
JPEG snapshot is 640×360 and best used for event thumbnails/alerts.

## AI Features

Person-detection bounding boxes (the blue rectangle that follows people in
frame) **do work** on the modified firmware — on *both* streams — even
though no RKNN model files exist anywhere on the device: the models are
embedded inside `app_media`. Our earlier conclusion that AI was broken
because model files were "missing/corrupt" was wrong. Details:
[`findings/ai-features.md`](findings/ai-features.md).

The detection *metadata* is now exposed too. `rtspd` enables `app_media`'s
AI reporting (IPC `AI_START`) and captures the per-frame detection messages
app_media sends on its internal feed: object count, class type and box
coordinates (640×360 space) about every 266 ms while something is in frame.
It publishes the latest sighting to the dashboard/`/api/status`
(`"ai":{"count":…,"age_s":…,"types":…}` — type **0 = person**; types 1 and 3
exist for other RockIVA classes, likely vehicles, not yet mapped) and
auto-saves a JPEG snapshot when a scene goes from empty to occupied
(`/ai_<time>.jpg` on the SD card, throttled to one per 30 s).

## Legacy method: SD-card test_shell scripts (no flash modification)

`persistent-access/` contains the original approach: SD-card scripts run at
boot by the stock `/usr/bin/check_test_shell.sh` on the *unmodified*
firmware. It starts stock `mortsp`, gains telnet via memory patches to
`app_boot` and a fake `app_media` process for the watchdog. It's kept for
reference and for trying things without flashing, but it fights the stock
stack (respawning loops, reboot suppression patches); **the modified
firmware above is the supported path.**

## Firmware extraction

How the SPI flash was dumped and the EROFS rootfs extracted:
[`firmware-extraction/flashrom-erofl-extract.md`](firmware-extraction/flashrom-erofl-extract.md).

## Building your own

Sources for everything that differs from stock live in `custom-firmware/`:

| File | What |
|------|------|
| `rcS` | Replacement init (install as `/etc/init.d/rcS` in the EROFS rootfs) |
| `mcu_heart.c` | Freestanding (no libc) heartbeat + WiFi bring-up daemon (self-heal, optional credential persistence) |
| `rtspd.c` | RTSP server (musl static build) |
| `webmon.c` | Status dashboard + fMP4/MSE browser video (musl static) |
| `onvifd.c` | Minimal ONVIF responder: WS-Discovery + SOAP on :80 (musl static) |
| `recorder.c` | Rolling fMP4 segment recorder to SD (musl static) |
| `alertd.c` | Battery/SD/person/boot alerts: webhook, email, speaker tones (musl static) |
| `fw.py` | Inspect/repack the 16 MiB image (FIT patching, self-verifying) |
| `make_ota.py` | Pack an OTA update file (`BC7*.bin`) from a full firmware image |

Toolchains used: `arm-linux-gnu-gcc` for the freestanding daemon (note:
`-fno-builtin` is required or GCC turns hand-written string functions into
infinite self-calls) and an `arm-linux-musleabihf` musl cross-compiler for
`rtspd`. Building the EROFS needs `mkfs.erofs` (erofs-utils).

```bash
# 1. Build the daemons (paths per your toolchain install)
mcu_heart: arm-linux-gnu-gcc -static -nostdlib -Os -fno-builtin \
             -fno-stack-protector -o mcu_heart mcu_heart.c -lgcc
rtspd:     arm-linux-musleabihf-gcc -static -O2 -Wall -pthread -o rtspd rtspd.c

# 2. Install into the extracted stock EROFS tree, replace etc/init.d/rcS,
#    then rebuild + repack the full image:
mkfs.erofs -b 4096 -T 0 -U 00000000-0000-0000-0000-000000000000 -x-1 \
  rootfs_telnet.erofs erofs_stock
gzip -9 -n -c rootfs_telnet.erofs > rootfs_telnet.erofs.gz
python3 fw.py repack --force --firmware firmware_backup.bin \
  --ramdisk rootfs_telnet.erofs.gz -o fw_telnet.bin

# 3. Pack the OTA update (rootfs-only is enough and safest):
python3 make_ota.py --firmware fw_telnet.bin --hwver 0x80000 -o BC7telnet.bin
```

> ⚠️ The full `fw_telnet.bin` image inherits the base dump's param
> partition — including any WiFi SSID/PSK provisioned on *that* camera.
> Distribute **`BC7telnet.bin` only** (rootfs-only, credentials are read
> from the target camera's own param partition at runtime).

OTA package format, for reference: 64-byte header (payload size/CRC,
HW version, SW version, entry count, header CRC over the first 60 bytes) →
64-byte per-partition entries (name, sizes, data CRCs, chunk-table offset,
MTD index, flash offset) → per-partition chunks of
`{u32 uncompressed_len, u32 compressed_len}` + zlib stream, 1 MiB at a
time. Gates: `HW_VER` must equal `0x80000` (this model's constant in
`minota`), `SW_VER` must differ from stock `0x30404`. Entry names starting
with `MCU` go to a separate MCU updater — don't use them.

## What's in this repo

```
BC7telnet.bin          # OTA update package (installs the modified firmware)
custom-firmware/       # rcS, mcu_heart.c, rtspd.c, webmon.c, onvifd.c, recorder.c, alertd.c, fw.py, make_ota.py
firmware-extraction/   # CH341A dump + EROFS extraction guide
persistent-access/     # Legacy SD-card hack (superseded, kept for reference)
rtsp/                  # Simple HTML viewer for the RTSP streams
findings/              # AI features and other discoveries
wifi.conf.example      # Template for SD-card WiFi provisioning
```

## ⚠️ What's NOT in this repo

- Root password hash
- Cracked credentials

These are intentionally omitted to prevent abuse against other devices.

## License

MIT — see LICENSE file. This research was performed on personally owned
hardware for educational purposes. Use at your own risk.

## Credits

Reverse engineering performed on personally owned 7MOOBOX BCR2 V10 hardware.
Firmware dumped via CH341A + flashrom. Analysis with Ghidra (headless),
objdump, readelf, strings, Python, and live on-device probing over telnet.
