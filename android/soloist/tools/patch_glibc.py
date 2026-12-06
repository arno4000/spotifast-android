#!/usr/bin/env python3
"""Make the bundled glibc usable under Android's app seccomp filter.

The filter answers set_robust_list (99) and rseq (293) with SIGSYS instead of an
error. glibc issues both during startup, before any handler could be installed,
but copes fine with ENOSYS for either. So replace the `svc #0` of exactly those
two call sites with `mov x0, #-ENOSYS`.

Only executable PT_LOAD segments are scanned, and every file must yield both
call sites (ld.so: one each; libc: set_robust_list is inlined twice), otherwise
the glibc is not the shape we expect and the build must fail rather than ship a
loader that dies with SIGSYS at startup.
"""
import os, struct, sys

SVC = 0xD4000001
MOVN_X0_ENOSYS = 0x928004A0          # movn x0, #37  ->  x0 = -38
TARGETS = {0xD2800C68: "set_robust_list", 0xD28024A8: "rseq"}   # mov x8, #99 / #293
PT_LOAD, PF_X = 1, 1

def is_mov_x8(insn):                  # movz x8/w8, #imm
    return insn & 0x7F80001F == 0x52800008

def exec_ranges(data):
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1 or struct.unpack_from("<H", data, 18)[0] != 183:
        sys.exit("not a little-endian aarch64 ELF64")
    phoff, = struct.unpack_from("<Q", data, 32)
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    for i in range(phnum):
        p_type, p_flags, p_off, _, _, p_filesz = struct.unpack_from("<IIQQQQ", data, phoff + i * phentsize)
        if p_type == PT_LOAD and p_flags & PF_X:
            yield p_off, p_off + p_filesz

def patch(path):
    data = bytearray(open(path, "rb").read())
    found = {name: [] for name in TARGETS.values()}
    for lo, hi in exec_ranges(data):
        for off in range(lo & ~3, hi - 4, 4):
            insn = struct.unpack_from("<I", data, off)[0]
            if insn not in TARGETS:
                continue
            for k in range(1, 16):
                nxt = struct.unpack_from("<I", data, off + 4 * k)[0]
                if nxt == SVC:
                    at = off + 4 * k
                    struct.pack_into("<I", data, at, MOVN_X0_ENOSYS)
                    found[TARGETS[insn]].append(at)
                    print(f"{path}: {TARGETS[insn]} svc at {at:#x} -> ENOSYS")
                    break
                if is_mov_x8(nxt):
                    break
    missing = [n for n, sites in found.items() if not sites]
    if missing:
        sys.exit(f"{path}: no call site found for {', '.join(missing)}")
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.chmod(tmp, os.stat(path).st_mode)
    os.replace(tmp, path)

for path in sys.argv[1:]:
    patch(path)
