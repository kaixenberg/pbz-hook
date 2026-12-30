#include "plugins.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>

#include "gamethread.h"
#include "hooks.h"
#include "imgui.h"
#include "log.h"
#include "paths.h"
#include "pbz_sdk.h"
#include "safe_mem.h"
#include "ue.h"
#include "ui.h"

namespace {

struct Callback {
    PBZCallback fn;
    void* user;
    std::string tab;
};

}  // namespace

// The engine's record of one plugin file. Plugins only ever see a pointer to it.
struct PBZPlugin {
    std::wstring path;        // PBZHook\plugins\<name>.dll
    std::wstring loadedPath;  // the shadow copy actually loaded (so the original can be replaced)
    std::string file;         // "<name>.dll" for display
    std::string name, version, state;
    HMODULE module = nullptr;
    PBZPluginUnloadFn unload = nullptr;
    uint64_t stamp = 0;          // last write time ^ size of the file that is loaded
    uint64_t pendingStamp = 0;   // a changed file waiting to settle
    DWORD pendingSince = 0;
    bool loading = false;
    std::atomic<bool> active{false};
    std::vector<Callback> ticks, menus, overlays;
};

namespace pbz::plugins {
namespace {

std::shared_mutex g_lock;  // shared: callbacks; exclusive: load/unload
std::vector<std::unique_ptr<PBZPlugin>> g_plugins;
std::atomic<bool> g_reloadRequested{false};
std::atomic<int> g_overlayCount{0};
int g_shadowCounter = 0;

std::string PluginLabel(PBZPlugin* p) { return p->name.empty() ? p->file : p->name; }

// ------------------------------------------------------------------ API implementation

const char* ApiEngineVersion() { return "PBZ Hook 1.0"; }

void ApiLog(PBZPlugin* self, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::string label = self ? PluginLabel(self) : "plugin";
    LogV(label.c_str(), fmt, args);
    va_end(args);
}

const wchar_t* ApiPluginPath(PBZPlugin* self) { return self ? self->path.c_str() : L""; }

void ApiSetPluginInfo(PBZPlugin* self, const char* name, const char* version) {
    if (!self) return;
    if (name) self->name = name;
    if (version) self->version = version;
}

void ApiNotify(const char* text) {
    if (text) ui::Notify(text);
}

bool CanRegister(PBZPlugin* self, const char* what) {
    if (self && self->loading) return true;
    Log("%s: %s must be called from PBZPlugin_Load", self ? PluginLabel(self).c_str() : "plugin", what);
    return false;
}

void ApiOnTick(PBZPlugin* self, PBZCallback fn, void* user) {
    if (fn && CanRegister(self, "OnTick")) self->ticks.push_back({fn, user, {}});
}

void ApiOnMenu(PBZPlugin* self, const char* tab, PBZCallback fn, void* user) {
    if (fn && CanRegister(self, "OnMenu")) self->menus.push_back({fn, user, tab && *tab ? tab : PluginLabel(self)});
}

void ApiOnOverlay(PBZPlugin* self, PBZCallback fn, void* user) {
    if (fn && CanRegister(self, "OnOverlay")) self->overlays.push_back({fn, user, {}});
}

int ApiRunOnGameThread(PBZPlugin* self, PBZCallback fn, void* user) { return gamethread::Post(self, fn, user); }
int ApiIsGameThread() { return gamethread::IsGameThread(); }

void* ApiImGuiContext() { return ui::Context(); }
void ApiImGuiAllocators(void** allocFn, void** freeFn, void** userData) {
    ImGuiMemAllocFunc a = nullptr;
    ImGuiMemFreeFunc f = nullptr;
    void* u = nullptr;
    ImGui::GetAllocatorFunctions(&a, &f, &u);
    if (allocFn) *allocFn = reinterpret_cast<void*>(a);
    if (freeFn) *freeFn = reinterpret_cast<void*>(f);
    if (userData) *userData = u;
}
const char* ApiImGuiVersion() { return IMGUI_VERSION; }
float ApiUIScale() { return ui::Scale(); }
int ApiIsMenuOpen() { return ui::IsMenuOpen(); }
int ApiIsGameForeground() {
    HWND game = gamethread::Window();
    HWND fg = GetForegroundWindow();
    return game && (fg == game || GetAncestor(fg, GA_ROOTOWNER) == game);
}
int ApiWantsTextInput() { return ui::WantsTextInput(); }

int ApiRead(uintptr_t address, void* out, size_t size) {
    return address && out && GuardedCopy(out, reinterpret_cast<const void*>(address), size);
}
// GuardedCopy's fault handler covers its whole copy loop, so a bad destination fails too.
int ApiWrite(uintptr_t address, const void* in, size_t size) {
    return address && in && GuardedCopy(reinterpret_cast<void*>(address), in, size);
}
uintptr_t ApiGameModule() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
uint32_t ApiGameTimestamp() {
    auto base = ApiGameModule();
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return nt->FileHeader.TimeDateStamp;
}
uintptr_t ApiFindPattern(const char* pattern) { return hooks::FindPattern(pattern); }
int ApiInstructionLength(uintptr_t address) { return hooks::InstructionLength(address); }

PBZHook* ApiCreateMidHook(PBZPlugin* self, uintptr_t address, PBZMidHookFn fn, void* user) {
    return self ? hooks::CreateMidHook(self, address, fn, user) : nullptr;
}
int ApiEnableMidHook(PBZHook* hook, int enable) { return hooks::EnableMidHook(hook, enable != 0); }
int ApiHookedLength(PBZHook* hook) { return hooks::HookedLength(hook); }
PBZPatch* ApiCreatePatch(PBZPlugin* self, uintptr_t address, const void* bytes, size_t size) {
    return self ? hooks::CreatePatch(self, address, bytes, size) : nullptr;
}
int ApiEnablePatch(PBZPatch* patch, int enable) { return hooks::EnablePatch(patch, enable != 0); }

int ApiUEReady() { return ue::IsReady(); }
int32_t ApiObjectCount() { return ue::IsReady() ? ue::ObjectCount() : 0; }
uintptr_t ApiObjectAt(int32_t index) { return ue::IsReady() ? ue::ObjectAt(index) : 0; }
void ApiForEachObject(PBZObjectVisitor fn, void* user) {
    if (!fn || !ue::IsReady()) return;
    ue::ForEachObject([&](int32_t, uintptr_t obj) { return fn(obj, user) != 0; });
}
int ApiGetObjectInfo(uintptr_t object, PBZObjectInfo* out) {
    ue::ObjectInfo info;
    if (!out || !ue::GetInfo(object, info)) return 0;
    out->cls = info.cls;
    out->outer = info.outer;
    out->name = info.name;
    out->flags = info.flags;
    out->index = info.index;
    out->isDefault = info.isDefault;
    out->reserved_ = 0;
    return 1;
}
int ApiIsAlive(uintptr_t object, uintptr_t expectedClass) { return ue::IsReady() && ue::IsAlive(object, expectedClass); }
int ApiIsChildOf(uintptr_t cls, uintptr_t base) { return ue::IsChildOf(cls, base); }

int CopyString(const std::string& s, char* buf, size_t size) {
    if (!buf || !size) return 0;
    size_t n = s.size() < size - 1 ? s.size() : size - 1;
    memcpy(buf, s.data(), n);
    buf[n] = 0;
    return !s.empty();
}
int ApiNameToString(uint64_t fname, char* buf, size_t size) { return CopyString(ue::FNameToString(fname), buf, size); }
int ApiObjectName(uintptr_t object, char* buf, size_t size) { return CopyString(ue::NameOf(object), buf, size); }
int ApiObjectPath(uintptr_t object, char* buf, size_t size) { return CopyString(ue::PathOf(object), buf, size); }
uintptr_t ApiFindObject(const char* path) { return ue::IsReady() && path ? ue::FindObjectByPath(path) : 0; }
uintptr_t ApiFindClass(const char* name) { return ue::IsReady() && name ? ue::FindClassByName(name) : 0; }

void ToSdk(const ue::PropInfo& p, PBZPropInfo* out) {
    memset(out, 0, sizeof(*out));
    out->offset = p.offset;
    out->elementSize = p.elementSize;
    out->arrayDim = p.arrayDim;
    out->nameIndex = p.nameIndex;
    out->flags = p.flags;
    out->field = p.field;
    out->inner = p.inner;
    out->inner2 = p.inner2;
    out->boolByteOffset = p.boolByteOffset;
    out->boolByteMask = p.boolByteMask;
    out->boolFieldMask = p.boolFieldMask;
    CopyString(p.type, out->type, sizeof(out->type));
}

int ApiFindProperty(uintptr_t structOrClass, const char* name, PBZPropInfo* out) {
    if (!out) return 0;
    ue::PropInfo p;
    if (ue::IsReady() && name) p = ue::FindProperty(structOrClass, name);
    ToSdk(p, out);
    return static_cast<bool>(p);
}

void ApiForEachProperty(uintptr_t structOrClass, PBZPropertyVisitor fn, void* user) {
    if (!fn || !ue::IsReady()) return;
    ue::ForEachProperty(structOrClass, [&](const std::string& name, const ue::PropInfo& p) {
        PBZPropInfo info;
        ToSdk(p, &info);
        fn(name.c_str(), &info, user);
    });
}

uintptr_t ApiFindFunction(uintptr_t cls, const char* name) { return ue::IsReady() && name ? ue::FindFunction(cls, name) : 0; }
uintptr_t ApiFunctionExec(uintptr_t function) { return ue::IsReady() ? ue::FunctionExec(function) : 0; }
uintptr_t ApiFunctionImpl(uintptr_t function) { return ue::IsReady() ? ue::FunctionImpl(function) : 0; }

int ApiCallFunction(uintptr_t object, uintptr_t function, void* params) {
    if (!gamethread::IsGameThread()) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) Log("CallFunction refused: not on the game thread (use RunOnGameThread)");
        return 0;
    }
    return ue::IsReady() && ue::CallFunction(object, function, params);
}
int ApiCanCallFunctions() { return ue::IsReady() && ue::CanCallFunctions(); }

const PBZApi g_api = {
    sizeof(PBZApi),
    PBZ_API_VERSION,
    ApiEngineVersion,
    ApiLog,
    ApiPluginPath,
    ApiSetPluginInfo,
    ApiNotify,
    ApiOnTick,
    ApiOnMenu,
    ApiOnOverlay,
    ApiRunOnGameThread,
    ApiIsGameThread,
    ApiImGuiContext,
    ApiImGuiAllocators,
    ApiImGuiVersion,
    ApiUIScale,
    ApiIsMenuOpen,
    ApiIsGameForeground,
    ApiWantsTextInput,
    ApiRead,
    ApiWrite,
    ApiGameModule,
    ApiGameTimestamp,
    ApiFindPattern,
    ApiInstructionLength,
    ApiCreateMidHook,
    ApiEnableMidHook,
    ApiHookedLength,
    ApiCreatePatch,
    ApiEnablePatch,
    ApiUEReady,
    ApiObjectCount,
    ApiObjectAt,
    ApiForEachObject,
    ApiGetObjectInfo,
    ApiIsAlive,
    ApiIsChildOf,
    ApiNameToString,
    ApiObjectName,
    ApiObjectPath,
    ApiFindObject,
    ApiFindClass,
    ApiFindProperty,
    ApiForEachProperty,
    ApiFindFunction,
    ApiFunctionExec,
    ApiFunctionImpl,
    ApiCallFunction,
    ApiCanCallFunctions,
};

// ------------------------------------------------------------------ loading

uint64_t FileStamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    uint64_t t = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    uint64_t size = (static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    return t ^ (size * 0x9E3779B97F4A7C15ull);
}

std::wstring ShadowDir() { return PluginDir() + L".loaded\\"; }

void CleanShadowDir() {
    CreateDirectoryW(ShadowDir().c_str(), nullptr);
    SetFileAttributesW(ShadowDir().c_str(), FILE_ATTRIBUTE_HIDDEN);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((ShadowDir() + L"*.dll").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do DeleteFileW((ShadowDir() + fd.cFileName).c_str());  // fails harmlessly for copies still in use
    while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Called with g_lock held exclusively.
void Unload(PBZPlugin* p) {
    if (!p->module) return;
    Log("Unloading plugin %s", PluginLabel(p).c_str());
    p->active = false;
    if (p->unload) p->unload();
    hooks::ReleaseOwner(p);
    gamethread::ReleaseOwner(p);
    g_overlayCount -= static_cast<int>(p->overlays.size());
    p->ticks.clear();
    p->menus.clear();
    p->overlays.clear();
    FreeLibrary(p->module);
    p->module = nullptr;
    p->unload = nullptr;
    DeleteFileW(p->loadedPath.c_str());
    p->state = "unloaded";
}

// Called with g_lock held exclusively.
void Load(PBZPlugin* p) {
    p->stamp = FileStamp(p->path);
    p->pendingStamp = 0;
    p->name.clear();
    p->version.clear();
    std::wstring stem = p->path.substr(p->path.find_last_of(L'\\') + 1);
    stem = stem.substr(0, stem.size() - 4);
    p->loadedPath = ShadowDir() + stem + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                    std::to_wstring(++g_shadowCounter) + L".dll";
    if (!CopyFileW(p->path.c_str(), p->loadedPath.c_str(), FALSE)) {
        p->state = "could not copy the file (still being written?)";
        p->stamp = 0;  // retry on the next check
        return;
    }
    p->module = LoadLibraryW(p->loadedPath.c_str());
    if (!p->module) {
        p->state = "LoadLibrary failed (error " + std::to_string(GetLastError()) + ")";
        DeleteFileW(p->loadedPath.c_str());
        Log("Plugin %s: %s", p->file.c_str(), p->state.c_str());
        return;
    }
    auto load = reinterpret_cast<PBZPluginLoadFn>(reinterpret_cast<void*>(GetProcAddress(p->module, "PBZPlugin_Load")));
    p->unload = reinterpret_cast<PBZPluginUnloadFn>(reinterpret_cast<void*>(GetProcAddress(p->module, "PBZPlugin_Unload")));
    if (!load) {
        p->state = "not a PBZ Hook plugin (no PBZPlugin_Load export)";
        Log("Plugin %s: %s", p->file.c_str(), p->state.c_str());
        FreeLibrary(p->module);
        p->module = nullptr;
        DeleteFileW(p->loadedPath.c_str());
        return;
    }
    p->loading = true;
    int ok = load(p, &g_api);
    p->loading = false;
    if (!ok) {
        p->state = "refused to start (see the log)";
        Log("Plugin %s: %s", p->file.c_str(), p->state.c_str());
        if (p->unload) p->unload();
        hooks::ReleaseOwner(p);
        gamethread::ReleaseOwner(p);
        p->ticks.clear();
        p->menus.clear();
        p->overlays.clear();
        FreeLibrary(p->module);
        p->module = nullptr;
        DeleteFileW(p->loadedPath.c_str());
        return;
    }
    g_overlayCount += static_cast<int>(p->overlays.size());
    p->state = "running";
    p->active = true;
    Log("Loaded plugin %s %s (%s)", PluginLabel(p).c_str(), p->version.c_str(), p->file.c_str());
}

std::vector<std::wstring> PluginFiles() {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((PluginDir() + L"*.dll").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(PluginDir() + fd.cFileName);
    while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

}  // namespace

void LoadAll() {
    CleanShadowDir();
    std::unique_lock<std::shared_mutex> lock(g_lock);
    for (const std::wstring& path : PluginFiles()) {
        auto p = std::make_unique<PBZPlugin>();
        p->path = path;
        p->file = Narrow(path.substr(path.find_last_of(L'\\') + 1));
        Load(p.get());
        g_plugins.push_back(std::move(p));
    }
    if (g_plugins.empty()) Log("No plugins in %s", Narrow(PluginDir()).c_str());
}

void UnloadAll() {
    std::unique_lock<std::shared_mutex> lock(g_lock);
    for (auto& p : g_plugins) Unload(p.get());
}

void Tick() {
    std::shared_lock<std::shared_mutex> lock(g_lock);
    for (auto& p : g_plugins) {
        if (!p->active) continue;
        for (const Callback& cb : p->ticks) cb.fn(cb.user);
    }
}

void CheckForChanges() {
    bool reloadAll = g_reloadRequested.exchange(false);
    std::vector<std::wstring> files = PluginFiles();
    std::unique_lock<std::shared_mutex> lock(g_lock);
    DWORD now = GetTickCount();
    for (auto it = g_plugins.begin(); it != g_plugins.end();) {
        PBZPlugin* p = it->get();
        bool exists = false;
        for (const std::wstring& f : files) exists = exists || _wcsicmp(f.c_str(), p->path.c_str()) == 0;
        if (!exists) {
            Log("Plugin file removed: %s", p->file.c_str());
            Unload(p);
            it = g_plugins.erase(it);
            continue;
        }
        uint64_t stamp = FileStamp(p->path);
        if (reloadAll) {
            Unload(p);
            Load(p);
        } else if (stamp != p->stamp) {
            // Wait until the file has stopped changing for a second (a copy may be in progress).
            if (stamp != p->pendingStamp) {
                p->pendingStamp = stamp;
                p->pendingSince = now;
            } else if (now - p->pendingSince >= 1000) {
                Log("Plugin file changed: %s", p->file.c_str());
                Unload(p);
                Load(p);
            }
        }
        ++it;
    }
    for (const std::wstring& f : files) {
        bool known = false;
        for (auto& p : g_plugins) known = known || _wcsicmp(f.c_str(), p->path.c_str()) == 0;
        if (known) continue;
        auto p = std::make_unique<PBZPlugin>();
        p->path = f;
        p->file = Narrow(f.substr(f.find_last_of(L'\\') + 1));
        Log("New plugin file: %s", p->file.c_str());
        Load(p.get());
        g_plugins.push_back(std::move(p));
    }
}

void RequestReloadAll() { g_reloadRequested = true; }

void DrawMenuTabs() {
    std::shared_lock<std::shared_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return;  // a plugin is being (re)loaded
    for (auto& p : g_plugins) {
        if (!p->active) continue;
        for (const Callback& cb : p->menus) {
            ImGui::PushID(p.get());
            if (ImGui::BeginTabItem(cb.tab.c_str())) {
                cb.fn(cb.user);
                ImGui::EndTabItem();
            }
            ImGui::PopID();
        }
    }
}

void DrawOverlays() {
    std::shared_lock<std::shared_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return;
    for (auto& p : g_plugins) {
        if (!p->active) continue;
        for (const Callback& cb : p->overlays) cb.fn(cb.user);
    }
}

bool HasOverlays() { return g_overlayCount.load() > 0; }

std::vector<Status> List() {
    std::vector<Status> out;
    std::shared_lock<std::shared_mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return out;
    for (auto& p : g_plugins) out.push_back({p->file, p->name, p->version, p->state});
    return out;
}

}  // namespace pbz::plugins
