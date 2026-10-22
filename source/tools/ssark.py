#!/usr/bin/env python3
"""Split/Second .ark archive reader (read-only analysis tool for the SplitSecondVR project).

Format (worked out from the Steam release, build 385319):
    header   : u32 version (0x10000), u32 table_end, u32 count, u32 0x10
    entries  : count x 20 bytes  { u32 f0, u32 name_hash, u32 flag, u32 offset, u32 size }
               sorted by name_hash; offsets/sizes chain through the file without gaps
    blob     : flag == 1: u32 uncompressed_size + LZSS stream (Okumura: 4096-byte ring, F=18, T=3, ring starts zero-filled,
                          write position N-F, flag bytes LSB first, bit 1 = literal byte, bit 0 = 2-byte match
                          pos = b1 | (b2 & 0xF0) << 4, length = (b2 & 15) + 3)
               flag == 0: stored as is
The SecuROM "dfe" container unpacks the shader archives to %TEMP%\\SplitSecond_Data_DFE\\data_dfe_* in the same format.

Commands:
    ssark.py list    ARK [ARK...]            entries with decoded size and content kind
    ssark.py extract ARK OUTDIR [--magic M] [--max-size N]   write decoded entries as <hash>.<kind>
    ssark.py ctab    ARK|DIR [...] [--grep TEXT]              every shader constant name with stage, register set, register, count
"""
import argparse
import collections
import glob
import os
import struct
import sys


def lzss_decode(src, usize):
    n_ring = 4096
    ring = bytearray(n_ring)
    r = n_ring - 18
    out = bytearray()
    i = 0
    n = len(src)
    while len(out) < usize and i < n:
        flags = src[i]
        i += 1
        for bit in range(8):
            if len(out) >= usize or i >= n:
                break
            if (flags >> bit) & 1:
                c = src[i]
                i += 1
                out.append(c)
                ring[r] = c
                r = (r + 1) & 4095
            else:
                if i + 1 >= n:
                    break
                b1 = src[i]
                b2 = src[i + 1]
                i += 2
                pos = b1 | ((b2 & 0xF0) << 4)
                for k in range((b2 & 15) + 3):
                    c = ring[(pos + k) & 4095]
                    out.append(c)
                    ring[r] = c
                    r = (r + 1) & 4095
    return bytes(out)


class Entry:
    def __init__(self, f0, name_hash, flag, offset, size):
        self.f0, self.hash, self.flag, self.offset, self.size = f0, name_hash, flag, offset, size


def read_table(f):
    version, table_end, count, align = struct.unpack("<4I", f.read(16))
    if version != 0x10000:
        raise ValueError("not an ark: version 0x%x" % version)
    raw = f.read(count * 20)
    return [Entry(*struct.unpack_from("<5I", raw, 20 * i)) for i in range(count)]


def decode(f, e, max_size=None):
    if e.size < 4:
        return b""
    if max_size is not None and e.size > max_size:
        return None
    f.seek(e.offset)
    blob = f.read(e.size)
    if e.flag == 1:
        usize = struct.unpack_from("<I", blob, 0)[0]
        if usize > (256 << 20):
            return None
        return lzss_decode(blob[4:], usize)
    return blob


def kind_of(b):
    k = b[:4]
    return {
        b"<Roo": "xml", b"CXF\0": "cxf", b"RDHS": "rdhs", b"IRDS": "irds", b"!dir": "tweaks", b"SXET": "texs",
        b"GFX\x08": "gfx", b"FEV1": "fev", b"envi": "txt",
    }.get(k, "bin")


def iter_ctabs(buf):
    """Yield (target, [(name, regset, reg, count), ...]) for every D3D9 constant table found in buf."""
    pos = 0
    while True:
        j = buf.find(b"CTAB", pos)
        if j < 0:
            return
        pos = j + 4
        base = j + 4
        if j < 4 or base + 28 > len(buf):
            continue
        size, creator, ver, ncons, cinfo, flags, target = struct.unpack_from("<7I", buf, base)
        if size != 28 or ncons > 512:
            continue
        try:
            tstr = buf[base + target:buf.index(b"\0", base + target)].decode("latin1")
            consts = []
            for c in range(ncons):
                no, rs, ri, rc, _rsv, _ti, _dv = struct.unpack_from("<I4H2I", buf, base + cinfo + 20 * c)
                name = buf[base + no:buf.index(b"\0", base + no)].decode("latin1")
                consts.append((name, rs, ri, rc))
        except (ValueError, struct.error):
            continue
        yield tstr, consts


def cmd_list(args):
    for path in args.ark:
        with open(path, "rb") as f:
            entries = read_table(f)
            print("%s: %d entries" % (path, len(entries)))
            for e in sorted(entries, key=lambda e: e.offset):
                b = decode(f, e, max_size=args.max_size)
                kind = "(skipped)" if b is None else kind_of(b)
                print("  %08x flag=%d offset=%-10d size=%-9d -> %s %s" % (e.hash, e.flag, e.offset, e.size, "-" if b is None else len(b), kind))


def cmd_extract(args):
    os.makedirs(args.outdir, exist_ok=True)
    magic = args.magic.encode().decode("unicode_escape").encode("latin1") if args.magic else None
    with open(args.ark, "rb") as f:
        n = 0
        for e in read_table(f):
            b = decode(f, e, max_size=args.max_size)
            if not b or (magic and not b.startswith(magic)):
                continue
            with open(os.path.join(args.outdir, "%08x.%s" % (e.hash, kind_of(b))), "wb") as o:
                o.write(b)
            n += 1
    print("wrote %d files to %s" % (n, args.outdir))


def cmd_ctab(args):
    files = []
    for p in args.paths:
        files += sorted(glob.glob(os.path.join(p, "*"))) if os.path.isdir(p) else [p]
    names = collections.defaultdict(collections.Counter)
    total = 0
    for path in files:
        with open(path, "rb") as f:
            try:
                entries = read_table(f)
            except ValueError:
                continue
            for e in sorted(entries, key=lambda e: e.offset):
                b = decode(f, e, max_size=args.max_size)
                if not b:
                    continue
                for target, consts in iter_ctabs(b):
                    total += 1
                    for name, rs, ri, rc in consts:
                        names[name][(target[:2], "bifs"[rs] if rs < 4 else rs, ri, rc)] += 1
    print("%d constant tables, %d distinct names" % (total, len(names)))
    for name, regs in sorted(names.items(), key=lambda kv: -sum(kv[1].values())):
        if args.grep and args.grep.lower() not in name.lower():
            continue
        print("%7d %-55s %s" % (sum(regs.values()), name, dict(regs.most_common(3))))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list")
    p.add_argument("ark", nargs="+")
    p.add_argument("--max-size", type=int, default=None)
    p.set_defaults(fn=cmd_list)
    p = sub.add_parser("extract")
    p.add_argument("ark")
    p.add_argument("outdir")
    p.add_argument("--magic", default=None, help="only entries whose decoded data starts with this (python escapes allowed)")
    p.add_argument("--max-size", type=int, default=None)
    p.set_defaults(fn=cmd_extract)
    p = sub.add_parser("ctab")
    p.add_argument("paths", nargs="+")
    p.add_argument("--grep", default=None)
    p.add_argument("--max-size", type=int, default=400000, help="skip entries with a stored size above this (textures, audio)")
    p.set_defaults(fn=cmd_ctab)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
