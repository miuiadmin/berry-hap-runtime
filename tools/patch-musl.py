#!/usr/bin/env python3
"""将 aarch64 ld-musl-aarch64.so.1 的拦截系统调用 svc #0 静态改写为 .stubs 跳板（支持 4096 / 16384 页大小）。"""
import argparse, re, struct, sys

INSN_SVC_0 = 0xD4000001
INSN_B_OP = 0x14000000
INSN_BL_OP = 0x94000000
INSN_NOP = 0xD503201F


def branch(op: int, delta: int) -> int:
    assert -(1 << 27) <= delta < (1 << 27) and (delta & 3) == 0, f"branch out of range: {delta}"
    return op | ((delta >> 2) & 0x03FFFFFF)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--libc", required=True)
    ap.add_argument("--out-libc", required=True)
    ap.add_argument("--out-stubs", required=True)
    ap.add_argument("--entry", required=True, help="rt_entry hex address (e.g. 0x2000010000)")
    ap.add_argument("--calls-h", required=True, help="path to runtime/calls.h")
    ap.add_argument("--page-size", type=int, default=4096, choices=[4096, 16384])
    args = ap.parse_args()

    rt_entry = int(args.entry.strip(), 16)
    calls_src = open(args.calls_h, "r").read()
    ours = {int(m.group(1)) for m in re.finditer(r"X\((\d+)\)", calls_src)}

    data = bytearray(open(args.libc, "rb").read())
    assert data[:4] == b"\x7fELF", "not an ELF"
    phoff, = struct.unpack_from("<Q", data, 32)
    phnum, = struct.unpack_from("<H", data, 56)

    segs = []
    for i in range(phnum):
        p = phoff + 56 * i
        t, fl, off, va, _, fsz, msz, _ = struct.unpack_from("<IIQQQQQQ", data, p)
        segs.append((t, fl, off, va, fsz, msz))

    pmask = args.page_size - 1
    end_va = (max(va + msz for t, _, _, va, _, msz in segs if t == 1) + pmask) & ~pmask

    stubs = bytearray()
    stubs += struct.pack("<Q", rt_entry)
    stubs += struct.pack(
        "<IIII",
        0xA9BF47F0,
        0x58000010 | ((-3 & 0x7FFFF) << 5),
        0xD61F0200,
        INSN_NOP,
    )

    patched = skipped = 0
    for t, fl, off, va, fsz, _ in segs:
        if t != 1 or not (fl & 1):
            continue
        for i in range(fsz // 4):
            w, = struct.unpack_from("<I", data, off + 4 * i)
            if w != INSN_SVC_0:
                continue
            nr = -1
            for k in range(1, 24):
                if i < k:
                    break
                y, = struct.unpack_from("<I", data, off + 4 * (i - k))
                m = y & 0xFFE0001F
                if m in (0xD2800008, 0x52800008):
                    nr = (y >> 5) & 0xFFFF
                    break
                if (y & 31) == 8 and ((y >> 24) & 0x7F) in (0x2A, 0x11, 0x0B):
                    break
            if nr >= 0 and nr not in ours:
                skipped += 1
                continue
            stub_off = len(stubs)
            site_va = va + 4 * i
            stub_va = end_va + stub_off
            stubs += struct.pack(
                "<IIII",
                0xA9BF7BFD,
                branch(INSN_BL_OP, 8 - (stub_off + 4)),
                0xA8C17BFD,
                branch(INSN_B_OP, (site_va + 4) - (stub_va + 12)),
            )
            struct.pack_into("<I", data, off + 4 * i, branch(INSN_B_OP, stub_va - site_va))
            patched += 1

    open(args.out_libc, "wb").write(data)
    open(args.out_stubs, "wb").write(stubs)
    print(f"Patched {args.libc}: {patched} intercepted, {skipped} passthrough, stubs={len(stubs)}B @ 0x{end_va:x}")


if __name__ == "__main__":
    main()
