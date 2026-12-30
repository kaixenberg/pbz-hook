// PBZ Hook entry point. PBZ.exe imports VERSION.dll, so Windows loads this file from the game
// folder before the system copy. Every version.dll export is forwarded to the real system DLL;
// the engine (overlay, reflection, plugins) starts on its own threads once the game has
// created its window and DirectX 12 device.
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "dx12_hook.h"
#include "engine.h"
#include "hooks.h"
#include "log.h"
#include "paths.h"
#include "safe_mem.h"

extern "C" {
// Filled in DllMain before the game can call any version.dll function.
void* g_versionProcs[17];
}

// jmp [g_versionProcs + i*8]: forwards the call with all registers and stack untouched.
#define PBZ_PROXY(index, name)                                \
    asm(".text\n"                                             \
        ".globl proxy_" #name "\n"                            \
        "proxy_" #name ":\n"                                  \
        "    jmp *(g_versionProcs + 8*" #index ")(%rip)\n");

PBZ_PROXY(0, GetFileVersionInfoA)
PBZ_PROXY(1, GetFileVersionInfoByHandle)
PBZ_PROXY(2, GetFileVersionInfoExA)
PBZ_PROXY(3, GetFileVersionInfoExW)
PBZ_PROXY(4, GetFileVersionInfoSizeA)
PBZ_PROXY(5, GetFileVersionInfoSizeExA)
PBZ_PROXY(6, GetFileVersionInfoSizeExW)
PBZ_PROXY(7, GetFileVersionInfoSizeW)
PBZ_PROXY(8, GetFileVersionInfoW)
PBZ_PROXY(9, VerFindFileA)
PBZ_PROXY(10, VerFindFileW)
PBZ_PROXY(11, VerInstallFileA)
PBZ_PROXY(12, VerInstallFileW)
PBZ_PROXY(13, VerLanguageNameA)
PBZ_PROXY(14, VerLanguageNameW)
PBZ_PROXY(15, VerQueryValueA)
PBZ_PROXY(16, VerQueryValueW)

namespace {

const char* const kVersionExports[17] = {
    "GetFileVersionInfoA",     "GetFileVersionInfoByHandle", "GetFileVersionInfoExA",
    "GetFileVersionInfoExW",   "GetFileVersionInfoSizeA",    "GetFileVersionInfoSizeExA",
    "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeW",  "GetFileVersionInfoW",
    "VerFindFileA",            "VerFindFileW",               "VerInstallFileA",
    "VerInstallFileW",         "VerLanguageNameA",           "VerLanguageNameW",
    "VerQueryValueA",          "VerQueryValueW",
};

bool LoadRealVersionDll() {
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 16) return false;
    wcscat_s(path, L"\\version.dll");
    HMODULE real = LoadLibraryW(path);
    if (!real) return false;
    for (int i = 0; i < 17; ++i) {
        g_versionProcs[i] = reinterpret_cast<void*>(GetProcAddress(real, kVersionExports[i]));
        if (!g_versionProcs[i]) return false;
    }
    return true;
}

bool IsGameProcess() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"PBZ.exe") == 0;
}

// Crash diagnostics: log serious exceptions (first chance) with module+offset, and any return
// addresses into this DLL found on the stack. Resolve offsets with dist\version.syms (nm lists
// addresses with the DLL's image base added).
HMODULE g_self = nullptr;
std::atomic<int> g_exceptionsLogged{0};

const char* ModuleOffset(uintptr_t a, char* buf, size_t n) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<const char*>(a), &m)) {
        snprintf(buf, n, "%p", reinterpret_cast<void*>(a));
        return buf;
    }
    char path[MAX_PATH];
    GetModuleFileNameA(m, path, MAX_PATH);
    const char* name = strrchr(path, '\\');
    snprintf(buf, n, "%s+0x%llx", name ? name + 1 : path,
             static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(m)));
    return buf;
}

LONG CALLBACK CrashLogger(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Faults inside GuardedCopy are expected (reading freed game memory) and handled.
    if (pbz::IsGuardedCopyAddress(static_cast<uintptr_t>(ep->ContextRecord->Rip))) return EXCEPTION_CONTINUE_SEARCH;
    // Everything except routine first-chance noise (C++ throw, thread naming, debug output).
    // 0x80000004 (single step) is the game's protection probing for debuggers: ignore.
    bool serious = code != 0xE06D7363 && code != 0x406D1388 && code != 0x40010006 && code != 0x4001000A &&
                   code != 0x80000004 && code != 0x80000003 &&
                   code != 0x000006BA /* RPC server unavailable */ && code != 0x000006A6;
    if (!serious || g_exceptionsLogged.fetch_add(1) >= 12) return EXCEPTION_CONTINUE_SEARCH;
    char where[300], target[64] = "";
    uintptr_t addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        snprintf(target, sizeof(target), " (%s %p)", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                 reinterpret_cast<void*>(ep->ExceptionRecord->ExceptionInformation[1]));
    pbz::Log("EXCEPTION %08lx at %s%s, thread %lu", code, ModuleOffset(addr, where, sizeof(where)), target,
             GetCurrentThreadId());
    // Stack scan for our own frames.
    MODULEINFO mi{};
    GetModuleInformation(GetCurrentProcess(), g_self, &mi, sizeof(mi));
    uintptr_t lo = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), hi = lo + mi.SizeOfImage;
    const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(ep->ContextRecord->Rsp);
    int found = 0;
    for (int i = 0; i < 2048 && found < 12; ++i) {
        uintptr_t v = 0;
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, sizeof(v), &got)) break;
        if (v >= lo && v < hi) {
            pbz::Log("  stack[%d]: version.dll+0x%llx", i, static_cast<unsigned long long>(v - lo));
            ++found;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI StartupThread(LPVOID) {
    pbz::Log("PBZ Hook starting (game folder %s)", pbz::Narrow(pbz::GameDir()).c_str());
    AddVectoredExceptionHandler(1, CrashLogger);
    // Registered second with "call first", so it runs before CrashLogger.
    pbz::InstallGuardedCopyHandler();
    pbz::hooks::Initialize();
    if (!pbz::WaitForGameRenderer()) {
        pbz::Log("Game renderer not detected (DirectX 12 required); overlay disabled");
        pbz::engine::Start();
        return 0;
    }
    bool overlay = pbz::InstallDx12Hooks();
    if (!overlay) pbz::Log("Failed to install DirectX 12 hooks; overlay disabled");
    pbz::engine::Start();
    if (!overlay) return 0;
    for (DWORD wait : {5000, 10000, 15000, 30000}) {
        Sleep(wait);
        pbz::LogHookStats();
    }
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        if (!LoadRealVersionDll()) return FALSE;
        if (IsGameProcess()) {
            g_self = inst;
            pbz::InitPaths(inst);
            pbz::LogInit(pbz::HookDir().c_str());
            HANDLE t = CreateThread(nullptr, 0, StartupThread, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
    return TRUE;
}
