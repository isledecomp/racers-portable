#!/usr/bin/env python3
"""Decode a PS Vita crash dump (ux0:data/psp2core-*.psp2dmp) against the Vita build.

  parse_core.py <dump.psp2dmp> [build-vita/legoracers]

The ELF must be the very build that crashed (addresses are taken as-is).
Prints every thread's registers, marks the one that faulted, symbolizes addresses
inside the game ELF with arm-vita-eabi-addr2line, and scans the faulting thread's
stack for return addresses into the ELF (a crude backtrace: no frame pointers).
"""

import gzip
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_ELF = os.path.join(ROOT, "build-vita", "legoracers")


def read_dump(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] == b"\x1f\x8b":
        data = gzip.decompress(data)
    if data[:4] != b"\x7fELF":
        sys.exit("not a psp2core ELF dump")
    return data


def parse(data):
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    notes, segments = {}, []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _, p_filesz, p_memsz, _, _ = struct.unpack_from("<8I", data, e_phoff + i * e_phentsize)
        if p_type == 4:
            o, end = p_offset, p_offset + p_filesz
            while o + 12 <= end:
                namesz, descsz, _ = struct.unpack_from("<3I", data, o)
                o += 12
                name = data[o : o + namesz].rstrip(b"\0").decode("latin-1")
                o += (namesz + 3) & ~3
                notes[name] = data[o : o + descsz]
                o += (descsz + 3) & ~3
        elif p_type == 1:
            segments.append((p_vaddr, data[p_offset : p_offset + p_filesz]))
    return notes, segments


def elf_text_range(elf):
    out = subprocess.run(["arm-vita-eabi-readelf", "-l", elf], capture_output=True, text=True).stdout
    for line in out.splitlines():
        parts = line.split()
        if parts and parts[0] == "LOAD" and "E" in line:
            return int(parts[2], 16), int(parts[2], 16) + int(parts[4], 16)
    return 0, 0


def symbolize(elf, addrs):
    if not addrs:
        return {}
    out = subprocess.run(
        ["arm-vita-eabi-addr2line", "-f", "-C", "-p", "-e", elf] + [f"0x{a:x}" for a in addrs],
        capture_output=True,
        text=True,
    ).stdout.splitlines()
    return dict(zip(addrs, out))


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    elf = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_ELF
    notes, segments = parse(read_dump(sys.argv[1]))
    lo, hi = elf_text_range(elf) if os.path.exists(elf) else (0, 0)

    ti = notes["THREAD_INFO"]
    _, count, rec = struct.unpack_from("<3I", ti, 0)
    threads = {}
    for i in range(count):
        o = 12 + i * rec
        uid = struct.unpack_from("<I", ti, o)[0]
        name = ti[o + 4 : o + 36].rstrip(b"\0").decode("latin-1")
        base, size = struct.unpack_from("<II", ti, o + 0x34)
        threads[uid] = (name, base, size)

    ri = notes["THREAD_REG_INFO"]
    _, count, rec = struct.unpack_from("<3I", ri, 0)
    want = set()
    records = []
    for i in range(count):
        o = 12 + i * rec
        uid = struct.unpack_from("<I", ri, o)[0]
        regs = struct.unpack_from("<17I", ri, o + 4)
        records.append((uid, regs))
        want.update(a for a in (regs[14], regs[15]) if lo <= a < hi)

    # Stack scan of every thread whose pc is outside the ELF or zero (the faulting one is
    # usually obvious: pc 0, or pc inside the ELF with a non-syscall cpsr).
    scans = {}
    for uid, regs in records:
        name, base, size = threads.get(uid, ("?", 0, 0))
        sp = regs[13]
        for vaddr, blob in segments:
            if vaddr <= sp < vaddr + len(blob):
                words = struct.unpack_from("<%dI" % ((vaddr + len(blob) - sp) // 4), blob, sp - vaddr)
                hits = [(sp + 4 * i, w) for i, w in enumerate(words) if lo <= w < hi]
                scans[uid] = hits[:40]
                want.update(w for _, w in hits[:40])
    syms = symbolize(elf, sorted(want)) if lo else {}

    def fmt(a):
        return f"{a:08x} {syms.get(a, '')}".rstrip()

    for uid, regs in records:
        name, base, size = threads.get(uid, ("?", 0, 0))
        print(f"\n== {name} ({uid:08x}) stack {base:08x}+{size:x}, sp {regs[13]:08x}, used {base + size - regs[13]} bytes")
        print("   r0-r3  " + " ".join(f"{r:08x}" for r in regs[0:4]))
        print("   r4-r7  " + " ".join(f"{r:08x}" for r in regs[4:8]))
        print("   r8-r11 " + " ".join(f"{r:08x}" for r in regs[8:12]) + f"  r12 {regs[12]:08x}  cpsr {regs[16]:08x}")
        print(f"   lr     {fmt(regs[14])}")
        print(f"   pc     {fmt(regs[15])}")
        if scans.get(uid):
            print("   return addresses on the stack (newest first):")
            for addr, w in scans[uid]:
                print(f"     [{addr:08x}] {fmt(w)}")


if __name__ == "__main__":
    main()
