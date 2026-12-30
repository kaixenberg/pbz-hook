"""Minimal minidump reader: exception, faulting module+offset, and a raw stack scan.

Usage: python -I tools/minidump.py <file.dmp>
"""
import struct
import sys


def read_str(d, rva):
    n = struct.unpack_from("<I", d, rva)[0]
    return d[rva + 4: rva + 4 + n].decode("utf-16-le", "replace")


def main(path):
    d = open(path, "rb").read()
    sig, ver, nstreams, dir_rva = struct.unpack_from("<4sIII", d, 0)
    streams = {}
    for i in range(nstreams):
        typ, size, rva = struct.unpack_from("<III", d, dir_rva + 12 * i)
        streams[typ] = (size, rva)

    mods = []
    if 4 in streams:
        _, rva = streams[4]
        n = struct.unpack_from("<I", d, rva)[0]
        for i in range(n):
            base, size, _, _, name_rva = struct.unpack_from("<QIIII", d, rva + 4 + 108 * i)
            mods.append((base, size, read_str(d, name_rva).split("\\")[-1]))

    def where(a):
        for b, s, n in mods:
            if b <= a < b + s:
                return f"{n}+{a - b:#x}"
        return None

    threads = {}
    if 3 in streams:
        _, rva = streams[3]
        n = struct.unpack_from("<I", d, rva)[0]
        for i in range(n):
            tid, _, _, _, teb, stk_start, stk_size, stk_rva, ctx_size, ctx_rva = struct.unpack_from(
                "<IIIIQQIIII", d, rva + 4 + 48 * i)
            threads[tid] = (stk_start, stk_size, stk_rva, ctx_size, ctx_rva)

    if 6 not in streams:
        print("no exception stream")
        return
    _, rva = streams[6]
    tid = struct.unpack_from("<I", d, rva)[0]
    code, flags, rec, addr, nparams = struct.unpack_from("<IIQQI", d, rva + 8)
    params = struct.unpack_from("<15Q", d, rva + 8 + 32)
    ctx_size, ctx_rva = struct.unpack_from("<II", d, rva + 8 + 152)
    print(f"thread {tid}: exception {code:#x} at {addr:#x} ({where(addr)})")
    if code == 0xC0000005:
        print(f"  access violation: {'write' if params[0] == 1 else 'read' if params[0] == 0 else 'exec'} "
              f"of {params[1]:#x}")
    # CONTEXT (x64): Rip at 0xF8, Rsp at 0x98
    rip = struct.unpack_from("<Q", d, ctx_rva + 0xF8)[0]
    rsp = struct.unpack_from("<Q", d, ctx_rva + 0x98)[0]
    regs = ["Rax", "Rcx", "Rdx", "Rbx", "Rsp", "Rbp", "Rsi", "Rdi", "R8", "R9", "R10", "R11", "R12", "R13", "R14",
            "R15"]
    vals = struct.unpack_from("<16Q", d, ctx_rva + 0x78)
    print("  rip", hex(rip), where(rip))
    print("  " + " ".join(f"{r}={v:#x}" for r, v in zip(regs, vals)))
    print("modules of interest:", [(n, hex(b)) for b, s, n in mods if n.lower() in ("version.dll", "pbz.exe")])
    if tid in threads:
        stk_start, stk_size, stk_rva, _, _ = threads[tid]
        off = max(0, rsp - stk_start)
        print("return-address candidates on the stack:")
        shown = 0
        for o in range(off, min(stk_size, off + 0x3000), 8):
            v = struct.unpack_from("<Q", d, stk_rva + o)[0]
            w = where(v)
            if w and not w.lower().startswith(("ntdll", "kernelbase", "kernel32")) or (w and shown < 3):
                print(f"   rsp+{o - off:#06x}: {v:#x} {w}")
                shown += 1
                if shown > 30:
                    break


if __name__ == "__main__":
    main(sys.argv[1])
