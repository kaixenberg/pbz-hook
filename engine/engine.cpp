#include "engine.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <unordered_map>

#include "dx12_hook.h"
#include "log.h"
#include "paths.h"
#include "plugins.h"
#include "safe_mem.h"
#include "ue.h"
#include "ui.h"

namespace pbz::engine {
namespace {

std::atomic<bool> g_dumpRequested{false};
std::atomic<bool> g_dumpRunning{false};
std::mutex g_statusMutex;
std::string g_dumpStatus;

void SetDumpStatus(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    g_dumpStatus = s;
}

// ------------------------------------------------------------------ SDK dump

constexpr uint64_t CPF_Parm = 0x80, CPF_OutParm = 0x100, CPF_ReturnParm = 0x400;

void DumpProperties(FILE* f, ue::Ptr st) {
    ue::ForEachProperty(st, [&](const std::string& name, const ue::PropInfo& p) {
        std::string type = ue::PropertyTypeName(p.field);
        if (p.arrayDim > 1) type += "[" + std::to_string(p.arrayDim) + "]";
        fprintf(f, "    +0x%04x %-48s %s (0x%x)\n", p.offset, type.c_str(), name.c_str(), p.elementSize);
    });
}

void DumpFunctions(FILE* f, ue::Ptr cls, uintptr_t base) {
    ue::ForEachFunction(cls, [&](ue::Ptr fn) {
        std::string params;
        ue::ForEachProperty(fn, [&](const std::string& name, const ue::PropInfo& p) {
            if (!(p.flags & CPF_Parm)) return;
            if (!params.empty()) params += ", ";
            params += ue::PropertyTypeName(p.field) + " " + name;
            char off[32];
            snprintf(off, sizeof(off), " @0x%x", p.offset);
            params += off;
            if (p.flags & CPF_ReturnParm) params += " [return]";
            else if (p.flags & CPF_OutParm) params += " [out]";
        });
        uint32_t flags = ue::FunctionFlags(fn);
        fprintf(f, "    fn %s(%s) flags 0x%08x size 0x%x", ue::NameOf(fn).c_str(), params.c_str(), flags,
                ue::StructSize(fn));
        if (flags & 0x400) {  // FUNC_Native
            ue::Ptr impl = ue::FunctionImpl(fn), exec = ue::FunctionExec(fn);
            if (exec) fprintf(f, " exec PBZ.exe+0x%llx", static_cast<unsigned long long>(exec - base));
            if (impl) fprintf(f, " impl PBZ.exe+0x%llx", static_cast<unsigned long long>(impl - base));
        }
        fputc('\n', f);
    });
}

DWORD WINAPI DumpThread(LPVOID) {
    DWORD t0 = GetTickCount();
    std::wstring dir = HookDir() + L"dump\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"sdk.txt";
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) {
        SetDumpStatus("could not write PBZHook\\dump\\sdk.txt");
        g_dumpRunning = false;
        return 0;
    }
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    ue::Ptr classCls = ue::FindObjectByPath("/Script/CoreUObject.Class");
    ue::Ptr structCls = ue::FindObjectByPath("/Script/CoreUObject.ScriptStruct");
    ue::Ptr enumCls = ue::FindObjectByPath("/Script/CoreUObject.Enum");
    int classes = 0, structs = 0, enums = 0;
    fprintf(f, "// PBZ Hook SDK dump: offsets are in bytes; 'impl' is the C++ function a native exec thunk calls.\n");
    ue::ForEachObject([&](int32_t, ue::Ptr obj) {
        ue::ObjectInfo oi;
        if (!ue::GetInfo(obj, oi) || oi.isDefault) return true;
        if (classCls && ue::IsChildOf(oi.cls, classCls)) {
            ue::Ptr super = ue::SuperOf(obj);
            fprintf(f, "\nclass %s : %s [size 0x%x]\n", ue::PathOf(obj).c_str(),
                    super ? ue::NameOf(super).c_str() : "", ue::StructSize(obj));
            DumpProperties(f, obj);
            DumpFunctions(f, obj, base);
            ++classes;
        } else if (structCls && ue::IsChildOf(oi.cls, structCls)) {
            ue::Ptr super = ue::SuperOf(obj);
            fprintf(f, "\nstruct %s%s%s [size 0x%x]\n", ue::PathOf(obj).c_str(), super ? " : " : "",
                    super ? ue::NameOf(super).c_str() : "", ue::StructSize(obj));
            DumpProperties(f, obj);
            ++structs;
        } else if (enumCls && ue::IsChildOf(oi.cls, enumCls)) {
            fprintf(f, "\nenum %s\n", ue::PathOf(obj).c_str());
            ue::ForEachEnumValue(obj, [&](const std::string& name, int64_t value) {
                fprintf(f, "    %s = %lld\n", name.c_str(), static_cast<long long>(value));
            });
            ++enums;
        }
        return true;
    });
    fclose(f);
    char msg[160];
    snprintf(msg, sizeof(msg), "dumped %d classes, %d structs, %d enums in %.1f s", classes, structs, enums,
             (GetTickCount() - t0) / 1000.0);
    Log("SDK dump: %s -> %s", msg, Narrow(path).c_str());
    SetDumpStatus(msg);
    g_dumpRunning = false;
    return 0;
}

void StartDumpIfRequested() {
    if (!g_dumpRequested.exchange(false)) return;
    if (!ue::IsReady()) {
        SetDumpStatus("the game hasn't finished starting");
        return;
    }
    if (g_dumpRunning.exchange(true)) return;
    SetDumpStatus("dumping...");
    HANDLE t = CreateThread(nullptr, 0, DumpThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else g_dumpRunning = false;
}

// ------------------------------------------------------------------ game state

// The menu opens only while a save is loaded: in game or paused. Then the local player
// controller possesses a pawn. On the start menu (map PBZ_StartMenu_CE_WP) the controller has no
// pawn, and during loading screens there is no controller at all.
enum class Play { Starting, Menus, InGame, Unknown };
std::atomic<Play> g_play{Play::Starting};
DWORD g_engineStart = 0;

struct PlayDetector {
    ue::Ptr pcClass = 0;
    int32_t pawnOffset = -1;
    ue::Ptr pc = 0, pcCls = 0;  // the controller found by the last scan
    DWORD nextScan = 0;
    int outOfGame = 0;  // consecutive checks without a pawn
} P;

ue::Ptr LivePawn(ue::Ptr controller) {
    ue::Ptr pawn = 0;
    return ue::Read(controller + P.pawnOffset, pawn) && pawn && ue::IsAlive(pawn) ? pawn : 0;
}

bool InStartMenu(ue::Ptr pawn) {  // a pawn of the start menu's own world doesn't count
    return ue::NameOf(ue::OuterOf(ue::OuterOf(pawn))).find("StartMenu") != std::string::npos;
}

// 1 = a save is loaded, 0 = not, -1 = can't tell.
int DetectInGame() {
    if (!P.pcClass) {
        ue::Ptr pcClass = ue::FindObjectByPath("/Script/Engine.PlayerController");
        ue::Ptr controller = ue::FindObjectByPath("/Script/Engine.Controller");
        ue::PropInfo pawn = controller ? ue::FindProperty(controller, "Pawn") : ue::PropInfo{};
        if (!pcClass || !pawn) return -1;
        P.pcClass = pcClass;
        P.pawnOffset = pawn.offset;
    }
    if (P.pc && ue::IsAlive(P.pc, P.pcCls)) {
        if (ue::Ptr pawn = LivePawn(P.pc)) return InStartMenu(pawn) ? 0 : 1;
    }
    // No pawn on the known controller: look for controllers again, at most every 2 s (a scan
    // goes through every object; on the start menu this is the usual case).
    DWORD now = GetTickCount();
    if (static_cast<int32_t>(now - P.nextScan) < 0) return 0;
    P.nextScan = now + 2000;
    std::unordered_map<ue::Ptr, bool> isController;  // per class; classes repeat a lot
    ue::Ptr withPawn = 0, any = 0;
    ue::ForEachObject([&](int32_t, ue::Ptr obj) {
        ue::ObjectInfo oi;
        if (!ue::GetInfo(obj, oi) || oi.isDefault) return true;
        auto it = isController.find(oi.cls);
        if (it == isController.end()) it = isController.emplace(oi.cls, ue::IsChildOf(oi.cls, P.pcClass)).first;
        if (!it->second || !ue::IsAlive(obj)) return true;
        if (!any) any = obj;
        if (!LivePawn(obj)) return true;
        withPawn = obj;
        return false;
    });
    P.pc = withPawn ? withPawn : any;
    P.pcCls = P.pc ? ue::ClassOf(P.pc) : 0;
    return withPawn && !InStartMenu(LivePawn(withPawn)) ? 1 : 0;
}

void UpdatePlayState() {
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 500) return;
    last = now;
    Play before = g_play.load(), next = before;
    int inGame = ue::IsReady() ? DetectInGame() : -1;
    if (inGame == 1) {
        P.outOfGame = 0;
        next = Play::InGame;
    } else if (inGame == 0) {
        // Leaving the game needs two checks in a row, so a pawn swap (respawn, cutscene) doesn't
        // close the menu.
        if (++P.outOfGame >= 2 || before != Play::InGame) next = Play::Menus;
    } else {
        // Without reflection the game state can't be read: after a minute the menu is allowed
        // anyway, so its PBZ Hook tab can show what went wrong.
        next = now - g_engineStart > 60000 ? Play::Unknown : Play::Starting;
    }
    if (next == before) return;
    g_play = next;
    static const char* const names[] = {"starting", "in the game's menus", "in game (a save is loaded)",
                                        "unknown (game data unreadable)"};
    Log("Game state: %s", names[static_cast<int>(next)]);
    if (next != Play::InGame && next != Play::Unknown) ui::CloseMenu();
}

// The game's own HDR switch, for the overlay's colour detection (see dx12_hook.cpp).
void UpdateGameHdrSetting() {
    static ue::Ptr settingsClass = 0, settings = 0;
    static ue::PropInfo hdrProp;
    static DWORD nextSearch = 0;
    if (!settingsClass) {
        settingsClass = ue::FindObjectByPath("/Script/Engine.GameUserSettings");
        if (!settingsClass) return;
        hdrProp = ue::FindProperty(settingsClass, "bUseHDRDisplayOutput");
    }
    if (!hdrProp) return;
    if (!settings || !ue::IsAlive(settings)) {
        settings = 0;
        DWORD now = GetTickCount();
        if (static_cast<int32_t>(now - nextSearch) < 0) return;
        nextSearch = now + 5000;
        ue::ForEachObject([&](int32_t, ue::Ptr obj) {
            ue::ObjectInfo oi;
            if (ue::GetInfo(obj, oi) && !oi.isDefault && ue::IsChildOf(oi.cls, settingsClass)) {
                settings = obj;
                return false;
            }
            return true;
        });
        if (!settings) return;
    }
    uint8_t byte = 0;
    if (!ue::Read(settings + hdrProp.offset + hdrProp.boolByteOffset, byte)) return;
    uint8_t mask = hdrProp.boolFieldMask ? hdrProp.boolFieldMask : 0xFF;
    int value = (byte & mask) != 0 ? 1 : 0;
    // At startup the settings object holds its defaults (HDR off) for a few seconds before the
    // game applies the saved settings, so a value only counts once it has held for 5 s.
    static int seen = -1;
    static DWORD seenSince = 0;
    DWORD now = GetTickCount();
    if (value != seen) {
        seen = value;
        seenSince = now;
        return;
    }
    if (now - seenSince >= 5000) SetGameHdrSetting(value);
}

// PBZHook\command.txt: one command per line; handy for scripts and testing.
//   dump, reload, capture (save the next frame), menu (show/hide), toast <text>
void CheckCommandFile() {
    std::wstring path = HookDir() + L"command.txt";
    FILE* f = _wfopen(path.c_str(), L"r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        std::string cmd(line);
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) cmd.pop_back();
        if (cmd.empty()) continue;
        Log("Command: %s", cmd.c_str());
        if (cmd == "dump") g_dumpRequested = true;
        else if (cmd == "reload") plugins::RequestReloadAll();
        else if (cmd == "capture") RequestCapture();
        else if (cmd == "menu") ui::Toggle();
        else if (cmd.rfind("toast ", 0) == 0) ui::Notify(cmd.substr(6));
        else Log("Unknown command '%s' (known: dump, reload, capture, menu, toast <text>)", cmd.c_str());
    }
    fclose(f);
    DeleteFileW(path.c_str());
}

DWORD WINAPI EngineThread(LPVOID) {
    g_engineStart = GetTickCount();
    Log("Engine thread started");
    Log("Guarded memory reads: %s", GuardedCopySelfTest() ? "working" : "NOT working");
    plugins::LoadAll();
    DWORD nextInit = 0, lastCheck = 0;
    int attempts = 0;
    for (;;) {
        DWORD now = GetTickCount();
        if (!ue::IsReady() && static_cast<int32_t>(now - nextInit) >= 0) {
            if (ue::Initialize()) Log("Unreal Engine reflection ready (%d objects)", ue::ObjectCount());
            else nextInit = GetTickCount() + (++attempts < 30 ? 2000 : 10000);
        }
        plugins::Tick();
        UpdatePlayState();
        if (now - lastCheck >= 1000) {
            lastCheck = now;
            if (ue::IsReady()) {
                ue::CanCallFunctions();  // finishes the UFunction probe once loaded
                UpdateGameHdrSetting();
            }
            plugins::CheckForChanges();
            CheckCommandFile();
            if (ConfigChangedOnDisk()) {
                Log("PBZHook.ini was edited: settings reloaded");
                ui::ReloadSettings();
            }
        }
        StartDumpIfRequested();
        Sleep(10);
    }
}

}  // namespace

void Start() {
    HANDLE t = CreateThread(nullptr, 0, EngineThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void RequestDump() { g_dumpRequested = true; }

bool MenuAllowed() {
    Play p = g_play.load();
    return p == Play::InGame || p == Play::Unknown;
}

const char* MenuBlockedReason() {
    return g_play.load() == Play::Starting ? "PBZ Hook is still starting" : "The menu opens once a save is loaded";
}

std::string DumpStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_dumpStatus;
}

}  // namespace pbz::engine
