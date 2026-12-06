#!/usr/bin/env python3
"""Minimal InstallShield 5 cabinet extractor (data1.hdr + data1.cab, single volume)."""
import os, struct, sys, zlib

MAX_FILE_GROUP_COUNT = 71
MAX_COMPONENT_COUNT = 71
FILE_SPLIT, FILE_OBFUSCATED, FILE_COMPRESSED, FILE_INVALID = 1, 2, 4, 8

def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def cstr(b, o):
    e = b.index(b"\0", o)
    return b[o:e].decode("latin-1")

def parse_header(hdr):
    sig, version, volume_info, desc_off, desc_size = struct.unpack_from("<4sIIII", hdr, 0)
    assert sig == b"ISc(", sig
    major = (version >> 12) & 0xf if version >> 24 == 1 else version
    p = desc_off + 0xc
    file_table_offset = u32(hdr, p); p += 8
    file_table_size = u32(hdr, p); p += 4
    file_table_size2 = u32(hdr, p); p += 4
    directory_count = u32(hdr, p); p += 4
    p += 8
    file_count = u32(hdr, p); p += 4
    file_table_offset2 = u32(hdr, p); p += 4
    ft = desc_off + file_table_offset
    count = directory_count + file_count
    offsets = [u32(hdr, ft + 4 * i) for i in range(count)]
    dirs = [cstr(hdr, ft + offsets[i]) for i in range(directory_count)]
    files = []
    for i in range(file_count):
        q = ft + offsets[directory_count + i]
        name_offset = u32(hdr, q); q += 4
        directory_index = u32(hdr, q); q += 4
        flags = u16(hdr, q); q += 2
        expanded_size = u32(hdr, q); q += 4
        compressed_size = u32(hdr, q); q += 4
        q += 0x14
        data_offset = u32(hdr, q); q += 4
        name = cstr(hdr, ft + name_offset)
        files.append(dict(name=name, dir=dirs[directory_index] if directory_index < len(dirs) else "?",
                          flags=flags, expanded=expanded_size, compressed=compressed_size, offset=data_offset))
    return dict(version=hex(version), dirs=dirs, files=files)

def inflate_chunk(data):
    for wbits in (zlib.MAX_WBITS, -zlib.MAX_WBITS):
        try:
            d = zlib.decompressobj(wbits)
            out = d.decompress(data)
            return out
        except zlib.error:
            continue
    raise RuntimeError("chunk did not inflate")

def extract(cab, f, out_path):
    with open(cab, "rb") as src, open(out_path, "wb") as dst:
        src.seek(f["offset"])
        if not (f["flags"] & FILE_COMPRESSED):
            dst.write(src.read(f["expanded"])); return
        left = f["compressed"]; written = 0
        while left > 0:
            n = struct.unpack("<H", src.read(2))[0]
            chunk = src.read(n)
            out = inflate_chunk(chunk)
            dst.write(out); written += len(out)
            left -= 2 + n
        assert written == f["expanded"], (f["name"], written, f["expanded"])

if __name__ == "__main__":
    hdr_path, cab_path, cmd = sys.argv[1], sys.argv[2], sys.argv[3]
    hdr = open(hdr_path, "rb").read()
    h = parse_header(hdr)
    if cmd == "list":
        print("version", h["version"], "dirs:", h["dirs"])
        for f in h["files"]:
            print(f"{f['expanded']:>10} {f['compressed']:>10} flags={f['flags']:02x} off={f['offset']:<10} {f['dir']}\\{f['name']}")
    elif cmd == "extract":
        out_dir = sys.argv[4]
        patterns = [p.lower() for p in sys.argv[5:]]
        for f in h["files"]:
            if f["flags"] & FILE_INVALID: continue
            low = f["name"].lower()
            if patterns and not any(low == p or low.endswith(p) for p in patterns): continue
            dest = os.path.join(out_dir, f["name"])
            print("extract", f["dir"], f["name"], f["expanded"])
            extract(cab_path, f, dest)
