#!/usr/bin/env python3
"""Pack a Towsen/7MOOBOX OTA update package (accepted by stock `ota`/`minota`).

Format (reverse-engineered from minota + app_boot FUN_0001dcb4/FUN_0004b69c):
  header 64B:
    +0x08 u32 FW_SIZE   payload size (bytes after header)
    +0x0c u32 FW_CRC32  zlib crc32(payload)
    +0x10 u32 HW_VER
    +0x14 u32 SW_VER    must != 0x30404 (minota hardcoded current version)
    +0x18 u32 COUNT     partition entries
    +0x3c u32 HDR_CRC   crc32(header[0:60])
  entry table: COUNT x 64B:
    +0x00 char name[16] (prefix "MCU" = special MCU updater; avoid)
    +0x10 u32 DSIZ  uncompressed size
    +0x14 u32 DCRC  crc32(uncompressed data)
    +0x18 u32 chunk-table file offset (absolute)
    +0x20 u32 FSIZ  uncompressed size (flasher chunk-count = ceil(/1MiB))
    +0x24 u32 FCRC  crc32(uncompressed data) (verified on-device: flasher
                    compares inflated-data CRC against this field)
    +0x28 u32 MNUM  mtd index
    +0x2c u32 MOST  flash offset in partition
  per partition at +0x18: ceil(FSIZ/1MiB) chunks, each:
    {u32 uncompressed_len, u32 compressed_len} + zlib stream
No signature - CRC32 only. SD-card install: file named BC7* in /upgrade/.
"""
import argparse, binascii, struct, zlib

PARTS = {  # name: (mtd_index, fw_offset, fw_size, default_name)
    "rootfs":  (8, 0x570000, 0x500000, "rootfs"),
    "boot":    (7, 0x050000, 0x300000, "boot"),
    "userdata": (9, 0xA70000, 0x390000, "userdata"),
    "model":   (10, 0xE00000, 0x200000, "model"),
}

def crc(b): return binascii.crc32(b) & 0xFFFFFFFF

def build(fw, parts, swver, hwver):
    regions = []   # (entry_fields..., chunk_bytes)
    for pname in parts:
        mtd, off, size, name = PARTS[pname]
        data = fw[off:off+size]
        assert len(data) == size, pname
        chunks = []
        for i in range(0, size, 0x100000):
            chunk = data[i:i+0x100000]
            comp = zlib.compress(chunk, 9)
            chunks.append(struct.pack("<II", len(chunk), len(comp)) + comp)
        region = b"".join(chunks)
        regions.append((name, mtd, size, crc(data), region))
    count = len(regions)
    header_len = 64
    table_len = count * 64
    # layout: header | entries | regions back-to-back
    offsets = []
    pos = header_len + table_len
    for (_, _, _, _, region) in regions:
        offsets.append(pos); pos += len(region)
    payload_len = pos - header_len
    entries = b""
    for (name, mtd, size, dcrc, region), off in zip(regions, offsets):
        e = bytearray(64)
        e[0:len(name)] = name.encode()
        struct.pack_into("<I", e, 0x10, size)          # DSIZ
        struct.pack_into("<I", e, 0x14, dcrc)          # DCRC
        struct.pack_into("<I", e, 0x18, off)           # chunk offset
        struct.pack_into("<I", e, 0x20, size)          # FSIZ (uncompressed total)
        struct.pack_into("<I", e, 0x24, dcrc)          # FCRC = crc32(uncompressed)
        struct.pack_into("<I", e, 0x28, mtd)           # MNUM
        struct.pack_into("<I", e, 0x2c, 0)             # MOST
        entries += e
    payload = entries + b"".join(r for (_, _, _, _, r) in regions)
    assert len(payload) == payload_len
    h = bytearray(64)
    struct.pack_into("<I", h, 0x08, payload_len)
    struct.pack_into("<I", h, 0x0c, crc(payload))
    struct.pack_into("<I", h, 0x10, hwver)
    struct.pack_into("<I", h, 0x14, swver)
    struct.pack_into("<I", h, 0x18, count)
    struct.pack_into("<I", h, 0x3c, crc(bytes(h[:60])))
    return bytes(h) + payload

def selfcheck(pkg):
    # simulate minota FUN_14208 + FUN_147d4/FUN_12ae4 reads
    assert crc(pkg[:60]) == struct.unpack_from("<I", pkg, 0x3c)[0], "header crc"
    fsize, fcrc, _, _, count = struct.unpack_from("<IIIII", pkg, 8)
    # note: +0x10 hwver, +0x14 swver included above offset order: fsize@8 fcrc@0xc hw@0x10 sw@0x14 count@0x18
    payload = pkg[64:64+fsize]
    assert len(payload) == fsize and crc(payload) == fcrc, "fw crc/size"
    for i in range(count):
        e = pkg[64+i*64:64+(i+1)*64]
        name = e[:16].split(b"\0")[0].decode()
        dsiz, dcrc, coff = struct.unpack_from("<III", e, 0x10)
        fsiz, fcrc_e, mnum, most = struct.unpack_from("<IIII", e, 0x20)
        nchunks = (fsiz + 0xFFFFF) >> 20
        pos = coff; out = b""
        while len(out) < fsiz:
            ulen, clen = struct.unpack_from("<II", pkg, pos); pos += 8
            out += zlib.decompress(pkg[pos:pos+clen]); pos += clen
        assert len(out) == fsiz, (name, len(out), fsiz)
        assert crc(out) == dcrc, name
        assert fcrc_e == dcrc, name
        print(f"  entry {name}: mtd{mnum}+{most:#x} {fsiz}B in {nchunks} chunks OK")
    print("selfcheck PASS")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--firmware", default="fw_telnet.bin")
    ap.add_argument("--partitions", default="rootfs")
    ap.add_argument("-o", "--out", default="BC7telnet.bin")
    ap.add_argument("--swver", type=lambda x: int(x, 0), default=0x20261211)
    ap.add_argument("--hwver", type=lambda x: int(x, 0), default=0x00030404)
    a = ap.parse_args()
    fw = open(a.firmware, "rb").read()
    parts = a.partitions.split(",")
    pkg = build(fw, parts, a.swver, a.hwver)
    selfcheck(pkg)
    open(a.out, "wb").write(pkg)
    print(f"{a.out}: {len(pkg)} bytes, partitions={parts}, swver={a.swver:#x}")

if __name__ == "__main__":
    main()
