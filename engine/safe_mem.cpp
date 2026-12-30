#include "safe_mem.h"

#include <windows.h>

#include <atomic>

// The copy loop is plain assembly so its exact instruction range is known. A fault inside it
// is resumed at pbz_guarded_copy_fail, which returns 0. It is a leaf function that uses only
// volatile registers and never touches the stack, so it needs no unwind data.
// Win64 ABI: rcx = dst, rdx = src, r8 = size; returns eax.
// (Plain `.text`, like the proxy stubs in dllmain.cpp: MinGW's assembler has no .pushsection,
// and GCC emits top-level asm before any function or data, re-selecting sections after it.)
asm(R"(
    .text
    .p2align 4
    .globl pbz_guarded_copy
    .globl pbz_guarded_copy_end
    .globl pbz_guarded_copy_fail
pbz_guarded_copy:
    cmpq    $8, %r8
    jb      2f
1:  movq    (%rdx), %rax
    movq    %rax, (%rcx)
    addq    $8, %rdx
    addq    $8, %rcx
    subq    $8, %r8
    cmpq    $8, %r8
    jae     1b
2:  testq   %r8, %r8
    jz      4f
3:  movzbl  (%rdx), %eax
    movb    %al, (%rcx)
    incq    %rdx
    incq    %rcx
    decq    %r8
    jnz     3b
4:  movl    $1, %eax
    ret
pbz_guarded_copy_end:
pbz_guarded_copy_fail:
    xorl    %eax, %eax
    ret
)");

extern "C" {
int pbz_guarded_copy(void* dst, const void* src, size_t size);
extern const char pbz_guarded_copy_end[];
extern const char pbz_guarded_copy_fail[];
}

namespace pbz {
namespace {

std::atomic<bool> g_handlerInstalled{false};

LONG CALLBACK GuardedCopyHandler(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    DWORD code = er->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_IN_PAGE_ERROR && code != EXCEPTION_GUARD_PAGE)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!IsGuardedCopyAddress(static_cast<uintptr_t>(ep->ContextRecord->Rip))) return EXCEPTION_CONTINUE_SEARCH;
    if (code == EXCEPTION_GUARD_PAGE && er->NumberParameters >= 2) {
        // Touching a guard page clears its guard bit, and guard pages are how thread stacks
        // grow. Put the bit back so the owning thread is unaffected.
        void* page = reinterpret_cast<void*>(er->ExceptionInformation[1]);
        MEMORY_BASIC_INFORMATION mbi;
        DWORD old = 0;
        if (VirtualQuery(page, &mbi, sizeof(mbi)) && !(mbi.Protect & PAGE_GUARD))
            VirtualProtect(page, 1, mbi.Protect | PAGE_GUARD, &old);
    }
    ep->ContextRecord->Rip = reinterpret_cast<DWORD64>(pbz_guarded_copy_fail);
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

void InstallGuardedCopyHandler() {
    if (!g_handlerInstalled.exchange(true)) AddVectoredExceptionHandler(1, GuardedCopyHandler);
}

bool IsGuardedCopyAddress(uintptr_t ip) {
    return ip >= reinterpret_cast<uintptr_t>(&pbz_guarded_copy) &&
           ip < reinterpret_cast<uintptr_t>(pbz_guarded_copy_end);
}

bool GuardedCopySelfTest() {
    void* probe = VirtualAlloc(nullptr, 4096, MEM_RESERVE, PAGE_NOACCESS);
    if (!probe || !g_handlerInstalled.load()) return false;
    uint64_t v = 0;
    bool caught = pbz_guarded_copy(&v, probe, sizeof(v)) == 0;
    VirtualFree(probe, 0, MEM_RELEASE);
    return caught;
}

bool GuardedCopy(void* dst, const void* src, size_t size) {
    if (!src) return false;
    if (!g_handlerInstalled.load(std::memory_order_relaxed)) {
        // Without the handler a fault would crash the game: use the (slower) kernel copy.
        SIZE_T got = 0;
        return ReadProcessMemory(GetCurrentProcess(), src, dst, size, &got) && got == size;
    }
    return pbz_guarded_copy(dst, src, size) != 0;
}

}  // namespace pbz
