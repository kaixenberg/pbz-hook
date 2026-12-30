"""Read-only inspection of the running PBZ.exe (diagnostics for the overlay's engine detection).

Usage: python -I tools/memscan.py objarray
"""
import ctypes
import ctypes.wintypes as wt
import struct
import subprocess
import sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
PROCESS_VM_READ, PROCESS_QUERY_INFORMATION = 0x10, 0x400


def find_game():
    out = subprocess.check_output(
        ["powershell", "-NoProfile", "-Command",
         "$p=Get-Process PBZ; \"$($p.Id) $($p.MainModule.BaseAddress.ToInt64())\""], text=True)
    pid, base = out.split()
    return int(pid), int(base)


class Proc:
    def __init__(self):
        self.pid, self.base = find_game()
        self.h = k32.OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, False, self.pid)
        if not self.h:
            raise OSError(ctypes.get_last_error())

    def read(self, addr, size):
        buf = ctypes.create_string_buffer(size)
        got = ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.h, ctypes.c_void_p(addr), buf, size, ctypes.byref(got)):
            return None
        return buf.raw[: got.value]

    def u64(self, a):
        b = self.read(a, 8)
        return struct.unpack("<Q", b)[0] if b else None

    def u32(self, a):
        b = self.read(a, 4)
        return struct.unpack("<I", b)[0] if b else None

    def sections(self):
        hdr = self.read(self.base, 0x1000)
        e = struct.unpack_from("<I", hdr, 0x3C)[0]
        nsec = struct.unpack_from("<H", hdr, e + 6)[0]
        optsize = struct.unpack_from("<H", hdr, e + 20)[0]
        off = e + 24 + optsize
        out = []
        for i in range(nsec):
            name, vsize, va, _, _, _, _, _, _, ch = struct.unpack_from("<8sIIIIIIHHI", hdr, off + 40 * i)
            out.append((name.rstrip(b"\0").decode("latin1"), self.base + va, vsize, ch))
        return out


def is_ptr(v):
    return 0x10000 <= v < 0x7FFFFFFF0000 and v & 7 == 0


def objarray(p):
    for name, start, size, ch in p.sections():
        if not ch & 0x80000000:  # writable
            continue
        print(f"scan {name} {start:#x} +{size:#x}")
        step = 1 << 20
        for chunk in range(start, start + size, step):
            data = p.read(chunk, min(step + 32, start + size - chunk))
            if not data:
                continue
            for o in range(0, len(data) - 32, 8):
                objs, pre, mx, num, mxc, numc = struct.unpack_from("<QQiiii", data, o)
                if not (0x1000 < num <= mx <= 0x10000000 and 0 < numc <= mxc <= 0x4000):
                    continue
                if not is_ptr(objs):
                    continue
                c0 = p.u64(objs)
                if not c0 or not is_ptr(c0):
                    continue
                a = chunk + o
                print(f"  cand {name}+{a - start:#x} (exe+{a - p.base:#x}) objs={objs:#x} pre={pre:#x} "
                      f"max={mx} num={num} maxch={mxc} numch={numc} chunk0={c0:#x}")
                for size_ in (24, 16, 32):
                    idx = []
                    for i in range(0, 6):
                        ob = p.u64(c0 + i * size_)
                        ii = p.u32(ob + 0xC) if ob and is_ptr(ob) else None
                        idx.append((hex(ob) if ob else ob, ii))
                    print(f"     item{size_}: {idx}")


def objarray2(p):
    """Structural search: P -> chunk table -> items whose objects carry InternalIndex == i."""
    secs = {n: (s, z) for n, s, z, _ in p.sections()}
    start, size = secs[".sbss"]
    data = p.read(start, size)
    cache = {}
    for o in range(0, len(data) - 8, 8):
        objs = struct.unpack_from("<Q", data, o)[0]
        if not is_ptr(objs):
            continue
        if objs not in cache:
            cache[objs] = p.u64(objs)
        c0 = cache[objs]
        if not c0 or not is_ptr(c0):
            continue
        blob = p.read(c0, 48 * 8)
        if not blob:
            continue
        for stride in (16, 24, 32, 40, 48):
            obs = [struct.unpack_from("<Q", blob, i * stride)[0] for i in (1, 2, 3)]
            if not all(is_ptr(x) for x in obs):
                continue
            hdrs = [p.read(x, 0x40) for x in obs]
            if not all(hdrs):
                continue
            for idxoff in range(0x8, 0x40, 4):
                if all(struct.unpack_from("<I", h, idxoff)[0] == i for h, i in zip(hdrs, (1, 2, 3))):
                    a = start + o
                    ctx = struct.unpack_from("<8i", data, o + 8)
                    print(f"HIT exe+{a - p.base:#x} objs={objs:#x} chunk0={c0:#x} stride={stride} idxoff={idxoff:#x} "
                          f"following ints={ctx}")


NAMEPOOL_RVA = 0xDD86AD0  # &Blocks[0], from PBZOverlay.log


def name_of(p, cmp_index):
    blocks = p.base + NAMEPOOL_RVA
    blk, off = cmp_index >> 16, (cmp_index & 0xFFFF) * 2
    if blk > 8192:
        return None
    bp = p.u64(blocks + blk * 8)
    if not bp:
        return None
    h = p.read(bp + off, 2 + 256)
    if not h:
        return None
    hdr = struct.unpack_from("<H", h)[0]
    ln = hdr >> 6
    if ln == 0 or ln > 250:
        return None
    if hdr & 1:
        return None
    s = h[2:2 + ln]
    return s.decode("latin1") if all(32 <= c < 127 for c in s) else None


def inspect(p):
    rva = int(sys.argv[2], 16)
    a = p.base + rva
    print("qwords around:")
    for i in range(-4, 8):
        v = p.u64(a + i * 8)
        lo, hi = v & 0xFFFFFFFF, v >> 32
        print(f"  {i * 8:+#05x}: {v:#018x}   ints({lo}, {hi})")
    objs = p.u64(a)
    c0 = p.u64(objs)
    stride = int(sys.argv[3]) if len(sys.argv) > 3 else 16
    for i in range(0, 6):
        item = p.read(c0 + i * stride, stride)
        ob = struct.unpack_from("<Q", item)[0]
        print(f"item {i}: {item.hex()}")
        if not is_ptr(ob):
            continue
        hdr = p.read(ob, 0x48)
        line = []
        for off in range(0, 0x48, 4):
            v = struct.unpack_from("<I", hdr, off)[0]
            n = name_of(p, v)
            line.append(f"{off:#x}={v:#x}" + (f"'{n}'" if n else ""))
        print("   ", " ".join(line))


def findarr(p):
    """Find the chunk table from a known object pointer whose InternalIndex is at +0xC."""
    obj = int(sys.argv[2], 16)
    idx = p.u32(obj + 0xC)
    chunk, within = idx // 65536, idx % 65536
    print(f"object {obj:#x} index {idx} -> chunk {chunk}, slot {within}")
    for n, start, size, _ in p.sections():
        data = p.read(start, size)
        if not data:
            continue
        cache = {}
        for o in range(0, len(data) - 8, 8):
            objs = struct.unpack_from("<Q", data, o)[0]
            if not is_ptr(objs):
                continue
            if objs not in cache:
                cache[objs] = p.u64(objs + chunk * 8)
            ck = cache[objs]
            if not ck or not is_ptr(ck):
                continue
            for stride in (16, 24, 32):
                if p.u64(ck + within * stride) == obj:
                    a = start + o
                    ints = struct.unpack_from("<6i", data, o + 8) if o + 32 <= len(data) else ()
                    print(f"HIT {n} exe+{a - p.base:#x} objs={objs:#x} stride={stride} following ints={ints}")


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_uint64), ("AllocationBase", ctypes.c_uint64),
                ("AllocationProtect", wt.DWORD), ("PartitionId", wt.WORD), ("RegionSize", ctypes.c_uint64),
                ("State", wt.DWORD), ("Protect", wt.DWORD), ("Type", wt.DWORD)]


k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]


def regions(p, rw_only=True):
    a = 0
    mbi = MBI()
    while a < 0x7FFFFFFF0000 and k32.VirtualQueryEx(p.h, ctypes.c_void_p(a), ctypes.byref(mbi), ctypes.sizeof(mbi)):
        if mbi.State == 0x1000 and mbi.Protect in (0x04, 0x40) and not mbi.Protect & 0x100:
            yield mbi.BaseAddress, mbi.RegionSize, mbi.Type
        a = mbi.BaseAddress + mbi.RegionSize


def findref(p):
    """Find items in the object array by searching memory for the object's address."""
    obj = int(sys.argv[2], 16)
    idx = p.u32(obj + 0xC)
    needle = struct.pack("<Q", obj)
    hits = 0
    for base, size, typ in regions(p):
        step = 64 << 20
        for c in range(base, base + size, step):
            data = p.read(c, min(step, base + size - c))
            if not data:
                continue
            i = data.find(needle)
            while i != -1:
                if i % 8 == 0:
                    h = c + i
                    for stride in (16, 24, 32):
                        nxt = p.u64(h + stride)
                        if nxt and is_ptr(nxt) and p.u32(nxt + 0xC) == idx + 1:
                            hits += 1
                            print(f"ITEM {h:#x} stride={stride} region={base:#x}+{size:#x} type={typ:#x} "
                                  f"item={p.read(h, stride).hex()}")
                i = data.find(needle, i + 1)
    print("done", hits)


def findq(p):
    """Find every 8-aligned occurrence of a qword in writable memory (module sections included)."""
    val = int(sys.argv[2], 16)
    needle = struct.pack("<Q", val)
    for base, size, typ in regions(p):
        step = 64 << 20
        for c in range(base, base + size, step):
            data = p.read(c, min(step, base + size - c))
            if not data:
                continue
            i = data.find(needle)
            while i != -1:
                if i % 8 == 0:
                    h = c + i
                    where = f"exe+{h - p.base:#x}" if p.base <= h < p.base + 0x20000000 else "heap"
                    around = struct.unpack_from("<6q", data, max(0, i - 16)) if i >= 16 and i + 32 <= len(data) else ()
                    print(f"AT {h:#x} ({where}) region={base:#x} type={typ:#x} around(q-2..q+3)={[hex(x) for x in around]}")
                i = data.find(needle, i + 1)


def iter_objects(p):
    for base, size, _ in regions(p):
        if size < 65536 * 24:
            continue
        hdr = p.read(base, 8)
        if not hdr or struct.unpack_from("<Q", hdr)[0] != 0x10000:
            continue
        data = p.read(base + 16, 65536 * 24)
        for i in range(65536):
            ob = struct.unpack_from("<Q", data, i * 24)[0]
            if ob:
                yield ob


def obj_name(p, ob):
    v = p.read(ob + 0x18, 8)
    if not v:
        return None
    idx, num = struct.unpack("<II", v)
    n = name_of(p, idx)
    return n if not num or n is None else f"{n}_{num - 1}"


def obj_path(p, ob):
    parts = []
    for _ in range(16):
        if not ob or not is_ptr(ob):
            break
        parts.append(obj_name(p, ob) or "?")
        ob = p.u64(ob + 0x20)
    return ".".join(reversed(parts))


def find_by_name(p, name):
    return [ob for ob in iter_objects(p) if obj_name(p, ob) == name]


def fields(p):
    """Dump UScriptStruct Vector and its first child FFields to work out the FField layout."""
    for ob in find_by_name(p, sys.argv[2] if len(sys.argv) > 2 else "Vector"):
        path = obj_path(p, ob)
        cls = p.u64(ob + 0x10)
        print(f"{path}  obj={ob:#x}  class={obj_name(p, cls)}")
        if not path.startswith("/Script/CoreUObject"):
            continue
        hdr = p.read(ob, 0xC0)
        for off in range(0x28, 0xC0, 8):
            v = struct.unpack_from("<Q", hdr, off)[0]
            desc = ""
            if is_ptr(v):
                n = obj_name(p, v)
                fc = p.u64(v + 8)
                fcn = name_of(p, p.u32(fc)) if fc and is_ptr(fc) else None
                desc = f"obj name={n!r}  (+8 -> {fcn!r})"
            print(f"   +{off:#04x}: {v:#018x} {desc}")


def dumpfield(p):
    """Dump raw FField memory with name decoding: python memscan.py dumpfield <addr>"""
    a = int(sys.argv[2], 16)
    for _ in range(int(sys.argv[3]) if len(sys.argv) > 3 else 3):
        raw = p.read(a, 0x80)
        print(f"FField {a:#x}")
        for off in range(0, 0x80, 4):
            v = struct.unpack_from("<I", raw, off)[0]
            n = name_of(p, v)
            q = struct.unpack_from("<Q", raw, off)[0] if off % 8 == 0 else None
            extra = ""
            if q and is_ptr(q):
                fcn = name_of(p, p.u32(q) or 0)
                extra = f"  ptr -> first dword name {fcn!r}"
            print(f"   +{off:#04x}: {v:#010x} {repr(n) if n else ''}{extra}")
        nxt = None
        for no in (0x18, 0x20, 0x28):
            cand = struct.unpack_from("<Q", raw, no)[0]
            if is_ptr(cand) and p.u64(cand + 8) == struct.unpack_from("<Q", raw, 8)[0]:
                nxt = cand
                print(f"   next field via +{no:#x}")
                break
        if not nxt:
            break
        a = nxt


def chunkinfo(p):
    """Show VirtualQuery details for each chunk region."""
    mbi = MBI()
    for base, size, typ in regions(p):
        if size < 65536 * 24:
            continue
        hdr = p.read(base, 16)
        if not hdr or struct.unpack_from("<Q", hdr)[0] != 0x10000:
            continue
        k32.VirtualQueryEx(p.h, ctypes.c_void_p(base), ctypes.byref(mbi), ctypes.sizeof(mbi))
        print(f"{base:#x} size={mbi.RegionSize:#x} allocBase={mbi.AllocationBase:#x} protect={mbi.Protect:#x} "
              f"allocProtect={mbi.AllocationProtect:#x} type={mbi.Type:#x} hdr={hdr.hex()}")


def chunks(p):
    """List regions that look like object-array chunks (header 0x10000, then 24-byte items)."""
    for base, size, typ in regions(p):
        if size < 65536 * 24:
            continue
        hdr = p.read(base, 16 + 24)
        if not hdr or struct.unpack_from("<Q", hdr)[0] != 0x10000:
            continue
        ob = struct.unpack_from("<Q", hdr, 16)[0]
        idx = p.u32(ob + 0xC) if is_ptr(ob) else None
        print(f"CHUNK {base:#x} size={size:#x} first item obj={ob:#x} index={idx} "
              f"-> chunk #{idx // 65536 if idx is not None else '?'}")


CHUNK_BASES = [0x2da70000, 0x29d650000, 0x2c8590000, 0xf54490000, 0xfab800000]


def enc(p, rw_heap=False):
    """Look for an encoded chunk table: adjacent qwords x0,x1 with x0^x1 or x0-x1 matching chunk0/1."""
    tests = []
    for adj in (0, 0x10):
        c0, c1, c2 = (CHUNK_BASES[i] + adj for i in range(3))
        tests.append((adj, "xor", c0 ^ c1, c1 ^ c2))
        tests.append((adj, "sub", (c0 - c1) & (2**64 - 1), (c1 - c2) & (2**64 - 1)))
    targets = [(n, s, z) for n, s, z, _ in p.sections() if n in (".sbss",)]
    if len(sys.argv) > 2:
        targets += [("heap", b, z) for b, z, _ in regions(p) if z <= 64 << 20]
    for name, start, size in targets:
        data = p.read(start, size)
        if not data or len(data) < 24:
            continue
        q = struct.unpack_from(f"<{len(data) // 8}Q", data)
        for i in range(len(q) - 2):
            a, b, c = q[i], q[i + 1], q[i + 2]
            for adj, kind, d01, d12 in tests:
                if kind == "xor" and a ^ b == d01 and b ^ c == d12 or \
                   kind == "sub" and (a - b) & (2**64 - 1) == d01 and (b - c) & (2**64 - 1) == d12:
                    key = a ^ (CHUNK_BASES[0] + adj) if kind == "xor" else (a - CHUNK_BASES[0] - adj) & (2**64 - 1)
                    h = start + i * 8
                    print(f"{kind} adj={adj:#x} table at {h:#x} ({name}) key={key:#x} "
                          f"prev qwords={[hex(x) for x in q[max(0, i - 4):i]]}")


def modules(p):
    out = subprocess.check_output(
        ["powershell", "-NoProfile", "-Command",
         "(Get-Process -Id %d).Modules | ForEach-Object { '{0}|{1}|{2}' -f $_.ModuleName, $_.BaseAddress.ToInt64(), "
         "$_.ModuleMemorySize }" % p.pid], text=True)
    mods = []
    for line in out.splitlines():
        if line.count("|") == 2:
            n, b, s = line.split("|")
            mods.append((n, int(b), int(s)))
    return mods


def where(mods, a):
    for n, b, s in mods:
        if b <= a < b + s:
            return f"{n}+{a - b:#x}"
    return "heap/other"


def follow(p, mods, a, depth=0):
    code = p.read(a, 16)
    print("  " * depth + f"{where(mods, a)}: {code.hex(' ')}")
    if depth > 4 or not code:
        return
    if code[0] == 0xE9:
        follow(p, mods, a + 5 + struct.unpack_from("<i", code, 1)[0], depth + 1)
    elif code[:2] == b"\xff\x25":
        follow(p, mods, p.u64(a + 6 + struct.unpack_from("<i", code, 2)[0]), depth + 1)
    elif code[:2] == b"\x48\xb8" and code[10:12] == b"\xff\xe0":  # mov rax, imm64; jmp rax
        follow(p, mods, struct.unpack_from("<Q", code, 2)[0], depth + 1)


def hooks(p):
    mods = modules(p)
    for mod, off in (("dxgi.dll", 0x81F0), ("dxgi.dll", 0x86D0), ("D3D12Core.dll", 0x39820)):
        base = [b for n, b, s in mods if n.lower() == mod.lower()][0]
        print(f"== {mod}+{off:#x}")
        follow(p, mods, base + off)
        path = f"C:\\Windows\\System32\\{mod}"
        f = open(path, "rb").read()
        e = struct.unpack_from("<I", f, 0x3C)[0]
        n = struct.unpack_from("<H", f, e + 6)[0]
        o = e + 24 + struct.unpack_from("<H", f, e + 20)[0]
        for i in range(n):
            _, vs, va, _, rp = struct.unpack_from("<8sIIII", f, o + 40 * i)
            if va <= off < va + vs:
                print(f"  on disk: {f[rp + off - va: rp + off - va + 16].hex(' ')}")


if __name__ == "__main__":
    globals()[sys.argv[1]](Proc())
