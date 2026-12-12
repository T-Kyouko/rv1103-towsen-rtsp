# Firmware Extraction Guide

The RV1103 Towsen camera stores its rootfs as an EROFS image inside a gzip
initramfs on the 16MB SPI flash. Here's how to extract it.

## 1. Dump the SPI flash

Using a CH341A programmer and flashrom:

```bash
flashrom -p ch341a_spi -r firmware.bin -c "XM25QH128D"
```

This produces a 16MB `firmware.bin`.

## 2. Locate the initramfs

The rootfs partition starts at flash offset `0x570000`. Inside it, there's a
gzip-compressed initramfs at offset `0x570800`:

```bash
# Extract the gzip initramfs from the flash dump
dd if=firmware.bin of=initramfs.gz bs=1 skip=$((0x570800)) count=$((0x25626b))

# Decompress
gunzip -c initramfs.gz > initramfs.cpio

# Skip the first 1024 bytes of zeros, then you have EROFS
dd if=initramfs.cpio of=rootfs.erofs bs=1 skip=1024
```

## 3. Mount/extract EROFS

EROFS isn't natively mountable on most systems without kernel support. You can
extract files using `erofs-utils` if available, or parse the image manually.

## 4. Key files found in the rootfs

| File | Purpose |
|------|---------|
| `/etc/passwd` | root:x:0:0 |
| `/etc/shadow` | root MD5 crypt hash |
| `/etc/inittab` | init system configuration |
| `/usr/bin/check_test_shell.sh` | SD card test script runner |
| `/tb/app_media` | Main media/video daemon |
| `/moobox/mortsp` | RTSP server |
| `/moobox/ir` | IR LED control binary |
| `/moobox/led` | LED control binary |

## Partition Layout

```
Offset       Size        Description
0x000000     0x10000     U-Boot env
0x010000     0x40000     ID Block
0x050000     0x40000     U-Boot
0x090000     0x60000     Meta
0x0F0000     0x80000     Factory
0x170000     0x80000     Param
0x1F0000     0x80000     Config (all zeros)
0x270000     0x300000    Boot / kernel
0x570000     0x500000    Rootfs / initramfs
0xA70000     0x390000    Userdata (squashfs) — mtd9, mounted at /moobox
0xE00000     0x200000    Model / OEM — mtd10
```

## Tools Used

- `flashrom` — SPI flash dumping
- `dd` / `gunzip` — initramfs extraction
- `objdump`, `readelf`, `strings` — binary analysis
- `python3` + `capstone` — ARM disassembly
