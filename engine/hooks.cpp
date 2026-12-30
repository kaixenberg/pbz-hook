#include "hooks.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include "hde/hde64.h"  // MinHook's instruction length decoder
}
#include "log.h"
#include "paths.h"
#include "safe_mem.h"

// ------------------------------------------------------------------ mid-hook machinery
//
// PBZ.exe's code is surrounded by memory the game has already reserved, so a hook can't
// allocate anything within the ±2 GB a relative jump reaches (MinHook's approach fails here).
// Instead the hooked instructions (at least 6 bytes) are replaced with
//
//     jmp qword ptr [rip+disp32]        ; FF 25, 6 bytes
//
// whose 8-byte target lives in int3 padding between the game's own functions next to the
// hook. The target is a small per-hook thunk in our memory:
//
//     push [rec]                ; hook record, later overwritten with the handler's decision
//     call [pbz_midhook_common] ; saves all registers into a PBZHookContext, calls the handler
//     pushfq
//     cmp qword [rsp+8], 0      ; decision: 0 = run the original instructions
//     jne skip
//     popfq / lea rsp,[rsp+8] / jmp [trampoline]   ; relocated copy of the original code
//   skip:
//     popfq / lea rsp,[rsp+8] / jmp [resume]       ; first byte after the covered instructions
//
// Flags are preserved on every path (lea doesn't touch them) and every call has a matching
// ret. The trampoline ends with an absolute jump back, so it can live anywhere; relative
// branches in the copied code are rewritten as absolute ones.

struct PBZHook {
    uintptr_t address = 0;
    uint8_t* thunk = nullptr;
    uint8_t* trampoline = nullptr;
    uintptr_t pointerSlot = 0;  // 8 bytes in the game's padding holding the thunk address
    int coveredLength = 0;
    uint8_t original[32]{};
    uint8_t patch[32]{};
    std::atomic<PBZMidHookFn> fn{nullptr};
    std::atomic<void*> user{nullptr};
    std::atomic<int> inFlight{0};
    std::atomic<bool> active{false};
    bool installed = false;
    void* owner = nullptr;
};

struct PBZPatch {
    uintptr_t address = 0;
    std::vector<uint8_t> original, replacement;
    bool applied = false;
    void* owner = nullptr;
};

extern "C" uint64_t pbz_midhook_dispatch(PBZHookContext* ctx, PBZHook* hook) {
    uint64_t skip = 0;
    hook->inFlight.fetch_add(1);
    if (hook->active.load()) {
        PBZMidHookFn fn = hook->fn.load();
        if (fn) skip = fn(ctx, hook->user.load()) ? 1 : 0;
    }
    hook->inFlight.fetch_sub(1);
    return skip;
}

// Entry: [rsp] = return address into the thunk, [rsp+8] = hook record (decision slot).
// The PBZHookContext layout in pbz_sdk.h mirrors the push order below.
asm(R"(
    .text
    .p2align 4
    .globl pbz_midhook_common
pbz_midhook_common:
    pushfq
    pushq   %rax
    pushq   %rcx
    pushq   %rdx
    pushq   %rbx
    pushq   %rbp
    pushq   %rsi
    pushq   %rdi
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $0x100, %rsp
    movdqu  %xmm0, 0x00(%rsp)
    movdqu  %xmm1, 0x10(%rsp)
    movdqu  %xmm2, 0x20(%rsp)
    movdqu  %xmm3, 0x30(%rsp)
    movdqu  %xmm4, 0x40(%rsp)
    movdqu  %xmm5, 0x50(%rsp)
    movdqu  %xmm6, 0x60(%rsp)
    movdqu  %xmm7, 0x70(%rsp)
    movdqu  %xmm8, 0x80(%rsp)
    movdqu  %xmm9, 0x90(%rsp)
    movdqu  %xmm10, 0xA0(%rsp)
    movdqu  %xmm11, 0xB0(%rsp)
    movdqu  %xmm12, 0xC0(%rsp)
    movdqu  %xmm13, 0xD0(%rsp)
    movdqu  %xmm14, 0xE0(%rsp)
    movdqu  %xmm15, 0xF0(%rsp)
    movq    %rsp, %rbx
    movq    %rsp, %rcx
    movq    0x188(%rsp), %rdx
    andq    $-16, %rsp
    subq    $0x20, %rsp
    cld
    call    pbz_midhook_dispatch
    movq    %rbx, %rsp
    movq    %rax, 0x188(%rsp)
    movdqu  0x00(%rsp), %xmm0
    movdqu  0x10(%rsp), %xmm1
    movdqu  0x20(%rsp), %xmm2
    movdqu  0x30(%rsp), %xmm3
    movdqu  0x40(%rsp), %xmm4
    movdqu  0x50(%rsp), %xmm5
    movdqu  0x60(%rsp), %xmm6
    movdqu  0x70(%rsp), %xmm7
    movdqu  0x80(%rsp), %xmm8
    movdqu  0x90(%rsp), %xmm9
    movdqu  0xA0(%rsp), %xmm10
    movdqu  0xB0(%rsp), %xmm11
    movdqu  0xC0(%rsp), %xmm12
    movdqu  0xD0(%rsp), %xmm13
    movdqu  0xE0(%rsp), %xmm14
    movdqu  0xF0(%rsp), %xmm15
    addq    $0x100, %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rdi
    popq    %rsi
    popq    %rbp
    popq    %rbx
    popq    %rdx
    popq    %rcx
    popq    %rax
    popfq
    ret
)");

extern "C" void pbz_midhook_common();

static_assert(sizeof(PBZHookContext) == 0x190, "PBZHookContext must match pbz_midhook_common");

namespace pbz::hooks {
namespace {

constexpr size_t kThunkSize = 0x50;
constexpr int kJumpSize = 6;  // FF 25 disp32
const uint8_t kThunkCode[0x30] = {
    0xFF, 0x35, 0x2A, 0x00, 0x00, 0x00,  // 00 push qword [rip+0x2A]  -> rec      (0x30)
    0xFF, 0x15, 0x2C, 0x00, 0x00, 0x00,  // 06 call qword [rip+0x2C]  -> common   (0x38)
    0x9C,                                // 0C pushfq
    0x48, 0x83, 0x7C, 0x24, 0x08, 0x00,  // 0D cmp qword [rsp+8], 0
    0x75, 0x0C,                          // 13 jne 0x21
    0x9D,                                // 15 popfq
    0x48, 0x8D, 0x64, 0x24, 0x08,        // 16 lea rsp, [rsp+8]
    0xFF, 0x25, 0x1F, 0x00, 0x00, 0x00,  // 1B jmp qword [rip+0x1F]   -> trampoline (0x40)
    0x9D,                                // 21 popfq
    0x48, 0x8D, 0x64, 0x24, 0x08,        // 22 lea rsp, [rsp+8]
    0xFF, 0x25, 0x1B, 0x00, 0x00, 0x00,  // 27 jmp qword [rip+0x1B]   -> resume     (0x48)
    0xCC, 0xCC, 0xCC,                    // 2D
};

std::mutex g_mutex;  // creation / enabling / release (not taken on the hook fast path)
std::vector<std::unique_ptr<PBZHook>> g_hooks;
std::vector<std::unique_ptr<PBZPatch>> g_patches;
uint8_t* g_codePage = nullptr;
size_t g_codeUsed = 0;

// Executable memory for thunks and trampolines (never freed: a thread may still be in one).
uint8_t* AllocCode(size_t size) {
    const size_t kPage = 64 * 1024;
    size = (size + 15) & ~static_cast<size_t>(15);
    if (!g_codePage || g_codeUsed + size > kPage) {
        g_codePage = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        g_codeUsed = 0;
        if (!g_codePage) return nullptr;
    }
    uint8_t* p = g_codePage + g_codeUsed;
    g_codeUsed += size;
    return p;
}

bool IsExecutable(uintptr_t a) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    DWORD p = mbi.Protect & 0xFF;
    return p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY || p == PAGE_EXECUTE;
}

// Suspends every other thread of the process and checks that none of them is executing
// inside [lo, hi), so a multi-byte patch is never seen half-written.
class Freezer {
public:
    ~Freezer() { Thaw(); }
    bool Freeze(uintptr_t lo, uintptr_t hi) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            std::vector<DWORD> ids;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) return false;
            THREADENTRY32 te{sizeof(te)};
            DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) ids.push_back(te.th32ThreadID);
            CloseHandle(snap);
            threads_.reserve(ids.size());  // no allocation once threads are suspended
            bool busy = false;
            for (DWORD id : ids) {
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
                if (!h) continue;
                if (SuspendThread(h) == static_cast<DWORD>(-1)) {
                    CloseHandle(h);
                    continue;
                }
                threads_.push_back(h);
                alignas(16) CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(h, &ctx) && ctx.Rip >= lo && ctx.Rip < hi) busy = true;
            }
            if (!busy) return true;
            Thaw();
            Sleep(1);
        }
        return false;
    }
    void Thaw() {
        for (HANDLE h : threads_) {
            ResumeThread(h);
            CloseHandle(h);
        }
        threads_.clear();
    }

private:
    std::vector<HANDLE> threads_;
};

bool WriteCode(uintptr_t address, const uint8_t* bytes, size_t size, bool freeze = true) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(address), size, PAGE_EXECUTE_READWRITE, &old)) return false;
    bool ok = false;
    if (freeze) {
        Freezer f;
        if (f.Freeze(address, address + size)) {
            memcpy(reinterpret_cast<void*>(address), bytes, size);
            ok = true;
        }
    } else {
        memcpy(reinterpret_cast<void*>(address), bytes, size);
        ok = true;
    }
    VirtualProtect(reinterpret_cast<LPVOID>(address), size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), size);
    return ok;
}

// 8 bytes of int3 padding (between two of the game's functions) near `address`: a run of at
// least 12 0xCC bytes, of which the middle 8 are used. Runs already used hold a pointer now,
// so they are no longer found.
uintptr_t FindPointerSlot(uintptr_t address) {
    const size_t kRange = 8 * 1024 * 1024, kChunk = 64 * 1024;
    std::vector<uint8_t> buf(kChunk + 16);
    for (int dir = 0; dir < 2; ++dir) {
        for (size_t done = 0; done < kRange; done += kChunk) {
            uintptr_t start = dir == 0 ? address + 64 + done : address - done - kChunk;
            if (!IsExecutable(start) || !IsExecutable(start + kChunk + 15)) break;
            if (!GuardedCopy(buf.data(), reinterpret_cast<const void*>(start), kChunk + 16)) break;
            size_t run = 0;
            for (size_t i = 0; i < kChunk + 16; ++i) {
                run = buf[i] == 0xCC ? run + 1 : 0;
                if (run == 12) return start + i - 11 + 2;
            }
        }
    }
    return 0;
}

void EmitAbsJump(std::vector<uint8_t>& out, uintptr_t target) {
    const uint8_t jmp[6] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp qword [rip+0]
    out.insert(out.end(), jmp, jmp + 6);
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(target >> (8 * i)));
}

// Copies the covered instructions for execution elsewhere, rewriting relative branches as
// absolute ones. Fails on RIP-relative operands (the copy may be too far from their data).
bool BuildTrampoline(uintptr_t address, const uint8_t* code, int covered, std::vector<uint8_t>& out,
                     std::string& why) {
    for (int pos = 0; pos < covered;) {
        hde64s hs;
        unsigned len = hde64_disasm(code + pos, &hs);
        if (!len || (hs.flags & F_ERROR)) {
            why = "undecodable instruction";
            return false;
        }
        uintptr_t ip = address + static_cast<uintptr_t>(pos), next = ip + len;
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5) {
            why = "RIP-relative instruction in the hooked bytes";
            return false;
        }
        uint8_t op = hs.opcode;
        if (op == 0xEB || op == 0xE9) {  // jmp rel8 / rel32
            int64_t rel = op == 0xEB ? static_cast<int8_t>(hs.imm.imm8) : static_cast<int32_t>(hs.imm.imm32);
            EmitAbsJump(out, next + static_cast<uintptr_t>(rel));
        } else if ((op & 0xF0) == 0x70 || (op == 0x0F && (hs.opcode2 & 0xF0) == 0x80)) {  // jcc
            bool shortForm = (op & 0xF0) == 0x70;
            uint8_t cc = shortForm ? (op & 0x0F) : (hs.opcode2 & 0x0F);
            int64_t rel = shortForm ? static_cast<int8_t>(hs.imm.imm8) : static_cast<int32_t>(hs.imm.imm32);
            out.push_back(static_cast<uint8_t>(0x70 | (cc ^ 1)));  // inverted condition skips the jump
            out.push_back(14);
            EmitAbsJump(out, next + static_cast<uintptr_t>(rel));
        } else if (op == 0xE8) {  // call rel32 -> call [rip+2]; jmp +8; dq target
            uintptr_t target = next + static_cast<uintptr_t>(static_cast<int64_t>(static_cast<int32_t>(hs.imm.imm32)));
            const uint8_t call[8] = {0xFF, 0x15, 0x02, 0, 0, 0, 0xEB, 0x08};
            out.insert(out.end(), call, call + 8);
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(target >> (8 * i)));
        } else if (hs.flags & F_RELATIVE) {
            why = "unsupported relative instruction in the hooked bytes";
            return false;
        } else {
            out.insert(out.end(), code + pos, code + pos + len);
        }
        pos += static_cast<int>(len);
    }
    EmitAbsJump(out, address + static_cast<uintptr_t>(covered));
    return true;
}

// ------------------------------------------------------------------ patterns

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> known;  // 1 = must match
    size_t anchorPos = 0, anchorLen = 0;
    std::string normalized;
};

bool ParsePattern(const char* text, Pattern& p) {
    const char* s = text;
    while (*s) {
        while (*s == ' ' || *s == '\t') ++s;
        if (!*s) break;
        const char* start = s;
        while (*s && *s != ' ' && *s != '\t') ++s;
        std::string tok(start, s);
        if (tok == "?" || tok == "??" || tok == "*") {
            p.bytes.push_back(0);
            p.known.push_back(0);
            p.normalized += p.normalized.empty() ? "??" : " ??";
            continue;
        }
        if (tok.size() > 2) return false;
        char* end = nullptr;
        unsigned long v = strtoul(tok.c_str(), &end, 16);
        if (*end || v > 0xFF) return false;
        p.bytes.push_back(static_cast<uint8_t>(v));
        p.known.push_back(1);
        char hex[4];
        snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(v));
        p.normalized += p.normalized.empty() ? std::string(hex) : std::string(" ") + hex;
    }
    if (p.bytes.empty()) return false;
    // Anchor: the longest run of known bytes, searched first.
    for (size_t i = 0; i < p.bytes.size();) {
        if (!p.known[i]) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < p.bytes.size() && p.known[j]) ++j;
        if (j - i > p.anchorLen) {
            p.anchorPos = i;
            p.anchorLen = j - i;
        }
        i = j;
    }
    return p.anchorLen > 0;
}

bool MatchAt(const uint8_t* data, const Pattern& p) {
    for (size_t i = 0; i < p.bytes.size(); ++i)
        if (p.known[i] && data[i] != p.bytes[i]) return false;
    return true;
}

struct CodeRange {
    uintptr_t start, end;
};

std::vector<CodeRange> GameCodeRanges() {
    std::vector<CodeRange> out;
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec)
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)
            out.push_back({base + sec->VirtualAddress, base + sec->VirtualAddress + sec->Misc.VirtualSize});
    // Largest first: that's where compiled game code lives.
    std::sort(out.begin(), out.end(), [](const CodeRange& a, const CodeRange& b) { return a.end - a.start > b.end - b.start; });
    return out;
}

uintptr_t Scan(const Pattern& p) {
    const size_t kChunk = 4 * 1024 * 1024;
    const size_t overlap = p.bytes.size();
    std::vector<uint8_t> buf(kChunk + overlap);
    const uint8_t* anchor = p.bytes.data() + p.anchorPos;
    for (const CodeRange& r : GameCodeRanges()) {
        for (uintptr_t a = r.start; a < r.end; a += kChunk) {
            size_t want = std::min<size_t>(kChunk + overlap, r.end - a);
            if (!GuardedCopy(buf.data(), reinterpret_cast<const void*>(a), want)) {
                // Part of this chunk is unreadable: fall back to page-sized copies.
                size_t got = 0;
                while (got + 4096 <= want && GuardedCopy(buf.data() + got, reinterpret_cast<const void*>(a + got), 4096)) got += 4096;
                want = got;
            }
            if (want < p.bytes.size()) continue;
            const uint8_t* begin = buf.data();
            const uint8_t* end = begin + want;
            const uint8_t* it = begin + p.anchorPos;
            while (true) {
                it = std::search(it, end, std::boyer_moore_horspool_searcher(anchor, anchor + p.anchorLen));
                if (it == end) break;
                const uint8_t* start = it - p.anchorPos;
                if (start + p.bytes.size() <= end && MatchAt(start, p)) return a + static_cast<uintptr_t>(start - begin);
                ++it;
            }
        }
    }
    return 0;
}

uint64_t Fnv1a(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::wstring CacheSection() {
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return L"PBZ.exe-" + std::to_wstring(nt->FileHeader.TimeDateStamp);
}

}  // namespace

bool Initialize() { return true; }

uintptr_t FindPattern(const char* text) {
    Pattern p;
    if (!text || !ParsePattern(text, p)) {
        Log("Invalid pattern: %s", text ? text : "(null)");
        return 0;
    }
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::wstring cache = HookDir() + L"PBZHook.cache", section = CacheSection();
    wchar_t key[24];
    swprintf(key, 24, L"%016llx", static_cast<unsigned long long>(Fnv1a(p.normalized)));
    wchar_t value[32]{};
    GetPrivateProfileStringW(section.c_str(), key, L"", value, 32, cache.c_str());
    if (value[0]) {
        uintptr_t rva = static_cast<uintptr_t>(wcstoull(value, nullptr, 16));
        if (rva == 0) return 0;  // cached "not found" for this game build
        std::vector<uint8_t> here(p.bytes.size());
        if (GuardedCopy(here.data(), reinterpret_cast<const void*>(base + rva), here.size()) && MatchAt(here.data(), p))
            return base + rva;
    }
    DWORD t0 = GetTickCount();
    uintptr_t found = Scan(p);
    Log("Pattern %s: %s (%lu ms)", p.normalized.c_str(), found ? "found" : "NOT FOUND", GetTickCount() - t0);
    swprintf(value, 32, L"%llx", static_cast<unsigned long long>(found ? found - base : 0));
    WritePrivateProfileStringW(section.c_str(), key, value, cache.c_str());
    return found;
}

int InstructionLength(uintptr_t address) {
    uint8_t buf[32]{};
    if (!GuardedCopy(buf, reinterpret_cast<const void*>(address), 16)) return 0;
    hde64s hs;
    unsigned len = hde64_disasm(buf, &hs);
    return (hs.flags & F_ERROR) ? 0 : static_cast<int>(len);
}

PBZHook* CreateMidHook(void* owner, uintptr_t address, PBZMidHookFn fn, void* user) {
    if (!address || !fn) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& h : g_hooks) {
        if (h->address != address) continue;
        if (h->owner) {
            Log("Mid-hook at %p already belongs to another plugin", reinterpret_cast<void*>(address));
            return nullptr;
        }
        // Left behind by an unloaded plugin (e.g. the same plugin before a reload): reuse it.
        h->owner = owner;
        h->user = user;
        h->fn = fn;
        return h.get();
    }
    for (auto& p : g_patches) {
        if (address < p->address + p->original.size() && p->address < address + 16) {
            Log("Mid-hook at %p overlaps a patch", reinterpret_cast<void*>(address));
            return nullptr;
        }
    }
    if (!IsExecutable(address)) return nullptr;
    uint8_t code[48]{};
    if (!GuardedCopy(code, reinterpret_cast<const void*>(address), 32)) return nullptr;
    int covered = 0;
    while (covered < kJumpSize) {
        hde64s hs;
        unsigned len = hde64_disasm(code + covered, &hs);
        if (!len || (hs.flags & F_ERROR)) return nullptr;
        covered += static_cast<int>(len);
    }
    if (covered > 32) return nullptr;
    std::string why;
    std::vector<uint8_t> tramp;
    if (!BuildTrampoline(address, code, covered, tramp, why)) {
        Log("Mid-hook at %p: %s", reinterpret_cast<void*>(address), why.c_str());
        return nullptr;
    }
    uintptr_t slot = FindPointerSlot(address);
    if (!slot) {
        Log("Mid-hook at %p: no padding found nearby for the jump target", reinterpret_cast<void*>(address));
        return nullptr;
    }
    uint8_t* thunk = AllocCode(kThunkSize);
    uint8_t* trampoline = AllocCode(tramp.size());
    if (!thunk || !trampoline) return nullptr;
    auto h = std::make_unique<PBZHook>();
    h->address = address;
    h->thunk = thunk;
    h->trampoline = trampoline;
    h->pointerSlot = slot;
    h->coveredLength = covered;
    h->owner = owner;
    h->fn = fn;
    h->user = user;
    memcpy(h->original, code, static_cast<size_t>(covered));
    memcpy(trampoline, tramp.data(), tramp.size());
    memcpy(thunk, kThunkCode, sizeof(kThunkCode));
    uintptr_t slots[4] = {reinterpret_cast<uintptr_t>(h.get()), reinterpret_cast<uintptr_t>(&pbz_midhook_common),
                          reinterpret_cast<uintptr_t>(trampoline), address + static_cast<uintptr_t>(covered)};
    memcpy(thunk + 0x30, slots, sizeof(slots));
    FlushInstructionCache(GetCurrentProcess(), thunk, kThunkSize);
    FlushInstructionCache(GetCurrentProcess(), trampoline, tramp.size());
    // The jump: FF 25 disp32 -> [slot] = thunk; the rest of the covered bytes become int3.
    auto disp = static_cast<int32_t>(static_cast<int64_t>(slot) - static_cast<int64_t>(address + kJumpSize));
    h->patch[0] = 0xFF;
    h->patch[1] = 0x25;
    memcpy(h->patch + 2, &disp, 4);
    for (int i = kJumpSize; i < covered; ++i) h->patch[i] = 0xCC;
    uintptr_t target = reinterpret_cast<uintptr_t>(thunk);
    if (!WriteCode(slot, reinterpret_cast<const uint8_t*>(&target), 8, false)) {
        Log("Mid-hook at %p: writing the jump target failed", reinterpret_cast<void*>(address));
        return nullptr;
    }
    g_hooks.push_back(std::move(h));
    return g_hooks.back().get();
}

bool EnableMidHook(PBZHook* hook, bool enable) {
    if (!hook) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!hook->owner) return false;
    hook->active = enable;
    if (enable == hook->installed) return true;
    const uint8_t* bytes = enable ? hook->patch : hook->original;
    if (!WriteCode(hook->address, bytes, static_cast<size_t>(hook->coveredLength))) {
        Log("%s hook at %p failed", enable ? "Enabling" : "Disabling", reinterpret_cast<void*>(hook->address));
        return false;
    }
    hook->installed = enable;
    return true;
}

int HookedLength(PBZHook* hook) { return hook ? hook->coveredLength : 0; }

PBZPatch* CreatePatch(void* owner, uintptr_t address, const void* bytes, size_t size) {
    if (!address || !bytes || !size || size > 64) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& p : g_patches) {
        bool overlaps = address < p->address + p->original.size() && p->address < address + size;
        if (!overlaps) continue;
        if (p->owner || p->address != address || p->original.size() != size) {
            Log("Patch at %p overlaps an existing patch", reinterpret_cast<void*>(address));
            return nullptr;
        }
        p->owner = owner;
        p->replacement.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
        return p.get();
    }
    for (auto& h : g_hooks) {
        if (address < h->address + static_cast<uintptr_t>(h->coveredLength) && h->address < address + size) {
            Log("Patch at %p overlaps a mid-hook", reinterpret_cast<void*>(address));
            return nullptr;
        }
    }
    auto p = std::make_unique<PBZPatch>();
    p->address = address;
    p->original.resize(size);
    if (!IsExecutable(address) || !GuardedCopy(p->original.data(), reinterpret_cast<const void*>(address), size))
        return nullptr;
    p->replacement.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
    p->owner = owner;
    g_patches.push_back(std::move(p));
    return g_patches.back().get();
}

bool EnablePatch(PBZPatch* patch, bool enable) {
    if (!patch) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!patch->owner) return false;
    if (enable == patch->applied) return true;
    const std::vector<uint8_t>& bytes = enable ? patch->replacement : patch->original;
    if (!WriteCode(patch->address, bytes.data(), bytes.size())) {
        Log("Writing patch at %p failed", reinterpret_cast<void*>(patch->address));
        return false;
    }
    patch->applied = enable;
    return true;
}

void ReleaseOwner(void* owner) {
    std::vector<PBZHook*> released;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& h : g_hooks) {
            if (h->owner != owner) continue;
            h->active = false;
            if (h->installed && WriteCode(h->address, h->original, static_cast<size_t>(h->coveredLength)))
                h->installed = false;
            h->fn = nullptr;
            h->owner = nullptr;
            released.push_back(h.get());
        }
        for (auto& p : g_patches) {
            if (p->owner != owner) continue;
            if (p->applied && WriteCode(p->address, p->original.data(), p->original.size())) p->applied = false;
            p->owner = nullptr;
        }
    }
    // A thread may still be inside a handler that started before the hook was disabled.
    for (PBZHook* h : released) {
        for (int i = 0; i < 2000 && h->inFlight.load() != 0; ++i) Sleep(1);
        if (h->inFlight.load() != 0) Log("Hook at %p still busy after 2 s", reinterpret_cast<void*>(h->address));
    }
}

}  // namespace pbz::hooks
