#!/usr/bin/env python3
"""Index every D3D9 shader in the game's .ark archives by the hash the SplitSecondVR probe prints (FNV-1a over the byte code words,
comments included), so that a capture's `vs=xxxxxxxx ps=xxxxxxxx` can be turned into constant names offline.

    shader_index.py build  OUT.json ARK|DIR [...]     scan archives (resident.ark, %TEMP%\\SplitSecond_Data_DFE, ...)
    shader_index.py lookup OUT.json HASH [HASH...]    print stage, target, constants of shaders
    shader_index.py capture OUT.json CAPTURE.txt [--pass N]   per pass: the shader families used (names, not hashes)
"""
import argparse
import glob
import json
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ssark  # noqa: E402


def shader_words(buf, off):
    """Walk one shader's tokens from its version token; return (hash, tokens end offset, constants) or None."""
    n = len(buf) // 4
    pos = off
    h = 2166136261
    first = True
    guard = 0
    consts = []
    target = ""
    while pos + 4 <= len(buf) and guard < 40000:
        guard += 1
        (word,) = struct.unpack_from("<I", buf, pos)
        h = ((h ^ word) * 16777619) & 0xFFFFFFFF
        if first:
            first = False
            pos += 4
            continue
        if word == 0x0000FFFF:
            return h, pos + 4, consts, target
        if (word & 0xFFFF) == 0xFFFE:
            length = (word >> 16) & 0x7FFF
            if pos + 4 + 4 * length > len(buf):
                return None
            if length >= 2 and buf[pos + 4:pos + 8] == b"CTAB":
                base = pos + 8
                try:
                    size, creator, ver, ncons, cinfo, flags, tgt = struct.unpack_from("<7I", buf, base)
                    target = buf[base + tgt:buf.index(b"\0", base + tgt)].decode("latin1")
                    for c in range(min(ncons, 512)):
                        no, rs, ri, rc, _r, _t, _d = struct.unpack_from("<I4H2I", buf, base + cinfo + 20 * c)
                        consts.append((buf[base + no:buf.index(b"\0", base + no)].decode("latin1"), rs, ri, rc))
                except (struct.error, ValueError):
                    pass
            for k in range(1, length + 1):
                (w2,) = struct.unpack_from("<I", buf, pos + 4 * k)
                h = ((h ^ w2) * 16777619) & 0xFFFFFFFF
            pos += 4 + 4 * length
            continue
        pos += 4 + 4 * ((word >> 24) & 0xF)
    return None


def scan_blob(buf, index):
    for magic, stage in ((b"\x00\x03\xfe\xff", "vs"), (b"\x00\x03\xff\xff", "ps")):
        pos = 0
        while True:
            j = buf.find(magic, pos)
            if j < 0:
                break
            pos = j + 1
            if j + 12 > len(buf) or (buf[j + 4:j + 6] != b"\xfe\xff") or buf[j + 8:j + 12] != b"CTAB":
                continue
            r = shader_words(buf, j)
            if not r:
                continue
            h, end, consts, target = r
            key = "%08x" % h
            if key not in index:
                index[key] = {"stage": stage, "target": target, "consts": consts}


def cmd_build(args):
    files = []
    for p in args.paths:
        files += sorted(glob.glob(os.path.join(p, "*"))) if os.path.isdir(p) else [p]
    index = {}
    for path in files:
        with open(path, "rb") as f:
            try:
                entries = ssark.read_table(f)
            except ValueError:
                continue
            for e in sorted(entries, key=lambda e: e.offset):
                b = ssark.decode(f, e, max_size=args.max_size)
                if b:
                    scan_blob(b, index)
        print(path, len(index), "shaders so far", file=sys.stderr)
    with open(args.out, "w") as o:
        json.dump(index, o)
    print("%d shaders indexed -> %s" % (len(index), args.out))


def describe(index, h):
    s = index.get(h)
    if not s:
        return "?"
    names = [c[0] for c in s["consts"]]
    return "%s[%s]" % (s["stage"], ",".join(names))


def cmd_lookup(args):
    index = json.load(open(args.index))
    for h in args.hashes:
        s = index.get(h.lower())
        if not s:
            print(h, "not found")
            continue
        print(h, s["stage"], s["target"])
        for name, rs, ri, rc in s["consts"]:
            print("    %-50s %s c%d x%d" % (name, "bifs"[rs] if rs < 4 else rs, ri, rc))


def cmd_capture(args):
    index = json.load(open(args.index))
    passes = {}
    cur = None
    for line in open(args.capture, encoding="latin1"):
        m = re.match(r"== pass (\d+): (.*)", line)
        if m:
            cur = int(m.group(1))
            passes[cur] = {"head": m.group(2).strip(), "vs": {}, "ps": {}, "draws": 0}
            continue
        m = re.match(r"D\d+ \S+ \S+ x(\d+) v\d+ vs=([0-9a-f]{8})\*? ps=([0-9a-f]{8})", line)
        if m and cur is not None:
            p = passes[cur]
            p["draws"] += 1
            p["vs"][m.group(2)] = p["vs"].get(m.group(2), 0) + 1
            p["ps"][m.group(3)] = p["ps"].get(m.group(3), 0) + 1
    for n, p in sorted(passes.items()):
        if args.only is not None and n != args.only:
            continue
        print("pass %d: %s  (%d draws)" % (n, p["head"], p["draws"]))
        for stage in ("vs", "ps"):
            fam = {}
            for h, c in p[stage].items():
                d = describe(index, h) if h != "00000000" else "(none)"
                # shorten: names only, first 8
                fam[d] = fam.get(d, 0) + c
            for d, c in sorted(fam.items(), key=lambda kv: -kv[1])[:args.top]:
                print("    %s %4d x %s" % (stage, c, d[:200]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build")
    p.add_argument("out")
    p.add_argument("paths", nargs="+")
    p.add_argument("--max-size", type=int, default=400000)
    p.set_defaults(fn=cmd_build)
    p = sub.add_parser("lookup")
    p.add_argument("index")
    p.add_argument("hashes", nargs="+")
    p.set_defaults(fn=cmd_lookup)
    p = sub.add_parser("capture")
    p.add_argument("index")
    p.add_argument("capture")
    p.add_argument("--pass", dest="only", type=int, default=None)
    p.add_argument("--top", type=int, default=6)
    p.set_defaults(fn=cmd_capture)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
