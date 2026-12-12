#!/usr/bin/env python3
"""
Firmware image tool for the RV1103 / 7MOOBOX BCR2 camera.

Layout (16 MiB NOR flash), from FIRMWARE_BREAKDOWN.md:

  0x000000  64K   env       U-Boot environment
  0x010000  256K  idblock
  0x050000  256K  uboot
  0x090000  384K  meta
  0x0F0000  512K  factory   calibration data
  0x170000  512K  param     WiFi creds + vendor cloud config
  0x1F0000  512K  config    (blank)
  0x270000  3M    boot      FIT: kernel + DTB (signed, leave alone)
  0x570000  5M    rootfs    FIT: gzip'd EROFS ramdisk   <-- we replace this
  0xA70000  3648K userdata  squashfs (proprietary apps, monolithic app_boot)
  0xE00000  2M    model     RKNN models

The rootfs partition is a bare FIT (FDT) whose single image holds a gzip'd
ramdisk. The image's hash node carries uboot-ignore=1 and the conf signature
has no `value`, so U-Boot does not verify the ramdisk; swapping it only
requires fixing up `data-size` (and, cosmetically, the sha256 hash).

Commands:
  inspect   show partitions + FIT details
  extract   dump ramdisk.gz (+ decompressed) from a firmware image
  repack    build a new 16 MiB image with a new initramfs gzip in rootfs
"""
import argparse, hashlib, gzip, io, json, os, struct, sys, shutil

MAGIC_FDT   = 0xd00dfeed
FDT_BEGIN_NODE = 1
FDT_END_NODE   = 2
FDT_PROP       = 3
FDT_NOP        = 4
FDT_END        = 9

PARTITIONS = [
    ("env",      0x000000, 0x010000),
    ("idblock",  0x010000, 0x040000),
    ("uboot",    0x050000, 0x040000),
    ("meta",     0x090000, 0x060000),
    ("factory",  0x0F0000, 0x080000),
    ("param",    0x170000, 0x080000),
    ("config",   0x1F0000, 0x080000),
    ("boot",     0x270000, 0x300000),
    ("rootfs",   0x570000, 0x500000),
    ("userdata", 0xA70000, 0x390000),
    ("model",    0xE00000, 0x200000),
]
ROOTFS_OFF  = 0x570000
ROOTFS_SIZE = 0x500000
IMG_SIZE    = 0x1000000

def die(msg):
    sys.exit("fw.py: error: %s" % msg)

def sha256(b):
    return hashlib.sha256(b).hexdigest()

def align4(n):
    return (n + 3) & ~3

# ---------- FDT (FIT) parsing with byte offsets ----------

def parse_fdt(buf):
    """Return list of dicts: {path, name, value(bytes), val_off, val_len}."""
    if len(buf) < 40:
        die("FIT too small")
    (magic, totalsize, off_struct, off_strings, off_rsvmap,
     version, last_comp, bootcpu, size_strings, size_struct) = struct.unpack(">10I", buf[:40])
    if magic != MAGIC_FDT:
        die("bad FIT magic 0x%08x (not a Flattened Device Tree)" % magic)
    if totalsize > len(buf):
        die("FIT totalsize (%d) exceeds partition size (%d)" % (totalsize, len(buf)))

    def pstr(off):
        end = buf.index(b"\0", off)
        return buf[off:end].decode("utf-8", "replace")

    props, stack = [], []
    p = off_struct
    end_struct = off_struct + size_struct
    struct_end = off_struct + size_struct
    while p < end_struct:
        tok = struct.unpack_from(">I", buf, p)[0]
        p += 4
        if tok == FDT_BEGIN_NODE:
            name = pstr(p)
            stack.append(name)
            p += align4(len(name.encode()) + 1)
        elif tok == FDT_END_NODE:
            stack.pop()
        elif tok == FDT_PROP:
            ln, nameoff = struct.unpack_from(">II", buf, p)
            val_off = p + 8
            name = pstr(off_strings + nameoff)
            path = "/" + "/".join(s for s in stack if s)
            props.append(dict(path=path, name=name, value=buf[val_off:val_off+ln],
                              val_off=val_off, val_len=ln))
            p = val_off + align4(ln)
        elif tok == FDT_NOP:
            pass
        elif tok == FDT_END:
            break
        else:
            die("unknown FDT token 0x%x at 0x%x" % (tok, p - 4))
    return dict(totalsize=totalsize, size_strings=size_strings, size_struct=size_struct,
                props=props)

def get_prop(fit, path, name):
    for pr in fit["props"]:
        if pr["path"] == path and pr["name"] == name:
            return pr
    return None

def _be32(v):
    return int.from_bytes(v, "big") if v is not None else 0

def fit_summary(buf):
    fit = parse_fdt(buf)
    out = {}
    def val(path, name):
        pr = get_prop(fit, path, name)
        return pr["value"] if pr else None
    out["totalsize"] = fit["totalsize"]
    out["description"] = (val("/", "description") or b"").split(b"\0")[0].decode()
    for f in ("data-size", "data-position", "load", "comp", "preload", "decomp-async"):
        v = val("/images/ramdisk", f)
        out[f] = _be32(v) if v is not None else None
    for f in ("compression", "type", "arch", "os"):
        v = val("/images/ramdisk", f)
        out[f] = v.split(b"\0")[0].decode("utf-8", "replace") if v is not None else None
    h = get_prop(fit, "/images/ramdisk/hash", "value")
    out["hash_algo"] = (val("/images/ramdisk/hash", "algo") or b"").split(b"\0")[0].decode()
    out["hash_value"] = h["value"].hex() if h else None
    out["hash_uboot_ignore"] = bool(_be32(val("/images/ramdisk/hash", "uboot-ignore") or b"\0\0\0\0"))
    sig = get_prop(fit, "/configurations/conf/signature", "value")
    out["signature_present"] = sig is not None
    out["sign_images"] = (val("/configurations/conf/signature", "sign-images") or b"").split(b"\0")[0].decode()
    return out, fit

# ---------- commands ----------

def cmd_inspect(args):
    fw = open(args.firmware, "rb").read()
    print("Firmware: %s (%d bytes)" % (args.firmware, len(fw)))
    print("%-9s %-9s %-9s %s" % ("name", "offset", "size", "first bytes"))
    for name, off, size in PARTITIONS:
        print("%-9s 0x%07x  0x%07x  %s" % (name, off, size, fw[off:off+8].hex()))
    fit = fw[ROOTFS_OFF:ROOTFS_OFF + 0x1000]
    info, _ = fit_summary(fit)
    print("\nRootfs FIT:")
    for k, v in info.items():
        print("  %-18s %s" % (k, v))
    doff = ROOTFS_OFF + (info["data-position"] or 0x800)
    dsize = info["data-size"]
    data = fw[doff:doff+dsize]
    print("  ramdisk offset     0x%07x (abs), %d bytes" % (doff, dsize))
    print("  ramdisk sha256     %s" % sha256(data))
    print("  hash matches FIT   %s" % (sha256(data) == info["hash_value"]))
    print("  first bytes        %s" % data[:8].hex())

def cmd_extract(args):
    fw = open(args.firmware, "rb").read()
    info, _ = fit_summary(fw[ROOTFS_OFF:ROOTFS_OFF + 0x1000])
    doff = ROOTFS_OFF + info["data-position"]
    data = fw[doff:doff + info["data-size"]]
    os.makedirs(args.out, exist_ok=True)
    gz = os.path.join(args.out, "ramdisk.gz")
    open(gz, "wb").write(data)
    print("wrote %s (%d bytes)" % (gz, len(data)))
    if args.decompress:
        raw = gzip.decompress(data)
        out = os.path.join(args.out, "ramdisk.bin")
        open(out, "wb").write(raw)
        print("wrote %s (%d bytes, EROFS magic %s)" % (out, len(raw), raw[1024:1024+4].hex()))

def cmd_repack(args):
    fw = open(args.firmware, "rb").read()
    if len(fw) != IMG_SIZE:
        die("expected a %d-byte firmware image, got %d" % (IMG_SIZE, len(fw)))
    new_gz = open(args.ramdisk, "rb").read()
    if new_gz[:2] != b"\x1f\x8b":
        die("%s is not gzip data" % args.ramdisk)
    try:
        decomp_len = len(gzip.decompress(new_gz))
    except Exception as e:
        die("gzip decompression failed: %s" % e)

    old_fit_region = fw[ROOTFS_OFF:ROOTFS_OFF + 0x1000]
    info, fit = fit_summary(old_fit_region)
    dpos = info["data-position"]
    if ROOTFS_OFF + dpos + len(new_gz) > ROOTFS_OFF + ROOTFS_SIZE:
        die("new ramdisk (%d bytes) does not fit in rootfs partition" % len(new_gz))

    hash_pr = get_prop(fit, "/images/ramdisk/hash", "value")
    dsize_pr = get_prop(fit, "/images/ramdisk", "data-size")
    if hash_pr is None or dsize_pr is None:
        die("could not locate data-size / hash properties in FIT")

    out = bytearray(fw)
    # 1) patch data-size (must stay 4 bytes)
    struct.pack_into(">I", out, ROOTFS_OFF + dsize_pr["val_off"], len(new_gz))
    # 2) patch sha256 of the new gzip payload
    new_hash = hashlib.sha256(new_gz).digest()
    out[ROOTFS_OFF + hash_pr["val_off"]: ROOTFS_OFF + hash_pr["val_off"] + 32] = new_hash
    # 3) clear old payload and write new one, pad the rest with 0xFF
    data_abs = ROOTFS_OFF + dpos
    out[data_abs:ROOTFS_OFF + ROOTFS_SIZE] = b"\xff" * (ROOTFS_OFF + ROOTFS_SIZE - data_abs)
    out[data_abs:data_abs + len(new_gz)] = new_gz

    if os.path.exists(args.out) and not args.force:
        die("%s exists (use --force to overwrite)" % args.out)
    open(args.out, "wb").write(out)

    print("ramdisk: %d -> %d bytes (decompressed %d)" % (info["data-size"], len(new_gz), decomp_len))
    print("sha256(image data) = %s" % sha256(new_gz))
    print("wrote %s" % args.out)

    # ---- verification pass ----
    chk = open(args.out, "rb").read()
    cinfo, _ = fit_summary(chk[ROOTFS_OFF:ROOTFS_OFF + 0x1000])
    ok = True
    if cinfo["data-size"] != len(new_gz):
        print("  FAIL: data-size mismatch"); ok = False
    if cinfo["hash_value"] != sha256(new_gz):
        print("  FAIL: hash mismatch"); ok = False
    if chk[ROOTFS_OFF + dpos: ROOTFS_OFF + dpos + len(new_gz)] != new_gz:
        print("  FAIL: payload mismatch"); ok = False
    same = sum(1 for i in range(0, IMG_SIZE, 4096) if fw[i:i+4096] == chk[i:i+4096])
    print("  4K pages identical to source firmware: %d/%d" % (same, IMG_SIZE // 4096))
    for name, off, size in PARTITIONS:
        if name == "rootfs":
            continue
        if fw[off:off+size] != chk[off:off+size]:
            print("  FAIL: partition %s changed!" % name); ok = False
    print("  verification: %s" % ("PASS" if ok else "FAIL"))
    if not ok:
        sys.exit(2)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    d = os.path.dirname(__file__)
    default_fw = os.path.normpath(os.path.join(d, "..", "..", "firmware", "firmware.bin"))

    p = sub.add_parser("inspect", help="show partitions and FIT details")
    p.add_argument("--firmware", default=default_fw)
    p.set_defaults(func=cmd_inspect)

    p = sub.add_parser("extract", help="dump the rootfs ramdisk")
    p.add_argument("--firmware", default=default_fw)
    p.add_argument("-o", "--out", default=os.path.join(d, "work"))
    p.add_argument("--decompress", action="store_true")
    p.set_defaults(func=cmd_extract)

    p = sub.add_parser("repack", help="rebuild firmware with a new initramfs")
    p.add_argument("--firmware", default=default_fw)
    p.add_argument("--ramdisk", required=True, help="gzip'd initramfs (cpio.gz) to embed")
    p.add_argument("-o", "--out", required=True)
    p.add_argument("--force", action="store_true")
    p.set_defaults(func=cmd_repack)

    args = ap.parse_args()
    args.func(args)

if __name__ == "__main__":
    main()
