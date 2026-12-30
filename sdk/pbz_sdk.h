/*
 * PBZ Hook plugin SDK.
 *
 * PBZ Hook (version.dll in the game folder) is the engine: it loads with the game, draws the
 * overlay, reads Unreal Engine reflection data and installs code hooks. Plugins are ordinary
 * DLLs in PBZHook\plugins\ that use those services through the function table below, the
 * same split as Script Hook V (engine) and its .asi scripts (trainers, mods).
 *
 * A plugin exports two C functions:
 *
 *     PBZ_PLUGIN_EXPORT int  PBZPlugin_Load(PBZPlugin* self, const PBZApi* api);  // 1 = loaded
 *     PBZ_PLUGIN_EXPORT void PBZPlugin_Unload(void);
 *
 * Everything a plugin registers (callbacks, hooks, patches, queued game-thread tasks) is
 * removed by the engine when the plugin unloads, so a plugin can be rebuilt and replaced
 * while the game runs: the engine notices the new file and reloads it.
 *
 * All functions are plain C; strings are UTF-8 unless the type is wchar_t.
 */
#ifndef PBZ_SDK_H
#define PBZ_SDK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PBZ_API_VERSION 1
#define PBZ_PLUGIN_EXPORT __declspec(dllexport)

typedef struct PBZPlugin PBZPlugin;  /* the engine's handle for one loaded plugin */
typedef struct PBZHook PBZHook;      /* a mid-function code hook */
typedef struct PBZPatch PBZPatch;    /* a byte patch */

typedef union PBZXmm {
    float f32[4];
    double f64[2];
    uint32_t u32[4];
    uint64_t u64[2];
} PBZXmm;

/* CPU state at a mid-function hook. A handler may change any register; the changes take
   effect when execution continues. The stack pointer itself can't be changed: use
   PBZHookRsp() to address the hooked function's stack. */
typedef struct PBZHookContext {
    PBZXmm xmm[16];
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t rflags;
    uint64_t internal_[2];
} PBZHookContext;

/* rsp as it was at the hooked instruction. */
static inline uint64_t PBZHookRsp(const PBZHookContext* ctx) {
    return (uint64_t)(uintptr_t)ctx + sizeof(PBZHookContext);
}

/* Return 0 to run the original instruction(s) after the handler, or 1 to skip them; when
   skipping, the handler must emulate everything the overwritten instructions did
   (PBZApi.HookedLength says how many bytes that is). */
typedef int (*PBZMidHookFn)(PBZHookContext* ctx, void* user);

typedef void (*PBZCallback)(void* user);
typedef int (*PBZObjectVisitor)(uintptr_t object, void* user);  /* return 0 to stop */

/* One reflected property (UE FProperty). */
typedef struct PBZPropInfo {
    int32_t offset;          /* -1 when not found */
    int32_t elementSize;
    int32_t arrayDim;
    uint32_t nameIndex;      /* FName comparison index of the property's name */
    uint64_t flags;          /* EPropertyFlags */
    uintptr_t field;         /* the FProperty itself */
    uintptr_t inner;         /* Struct: UScriptStruct*, Object/Class: UClass*, Byte/Enum: UEnum*,
                                Array/Set: element FProperty*, Map: key FProperty* */
    uintptr_t inner2;        /* Map: value FProperty*, Class: meta class */
    uint8_t boolByteOffset;  /* BoolProperty: byte = offset + boolByteOffset */
    uint8_t boolByteMask;    /*   value to OR in for true */
    uint8_t boolFieldMask;   /*   bits that belong to this bool */
    uint8_t reserved_;
    char type[40];           /* FFieldClass name, e.g. "FloatProperty" */
} PBZPropInfo;

typedef void (*PBZPropertyVisitor)(const char* name, const PBZPropInfo* info, void* user);

typedef struct PBZObjectInfo {
    uintptr_t cls;
    uintptr_t outer;
    uint64_t name;       /* FName (comparison index | number << 32) */
    uint32_t flags;      /* EObjectFlags */
    int32_t index;       /* index in the global object array */
    int32_t isDefault;   /* class default object or archetype */
    int32_t reserved_;
} PBZObjectInfo;

typedef struct PBZApi {
    uint32_t size;     /* sizeof(PBZApi) as compiled into the engine */
    uint32_t version;  /* PBZ_API_VERSION of the engine */

    /* ---- engine and plugin ------------------------------------------------------------ */
    const char* (*EngineVersion)(void);
    void (*Log)(PBZPlugin* self, const char* fmt, ...);        /* -> PBZHook\PBZHook.log */
    const wchar_t* (*PluginPath)(PBZPlugin* self);             /* the DLL in PBZHook\plugins */
    void (*SetPluginInfo)(PBZPlugin* self, const char* name, const char* version);
    void (*Notify)(const char* text);                          /* short message, top right */

    /* ---- callbacks: register them from PBZPlugin_Load ---------------------------------- */
    void (*OnTick)(PBZPlugin* self, PBZCallback fn, void* user);   /* engine thread, ~100 Hz */
    void (*OnMenu)(PBZPlugin* self, const char* tabName, PBZCallback fn, void* user); /* menu tab */
    void (*OnOverlay)(PBZPlugin* self, PBZCallback fn, void* user); /* every frame (HUD) */
    /* Runs fn on the game thread during its next message pump (outside the world tick):
       the safe place to call game functions. Returns 0 if the game window isn't known yet. */
    int (*RunOnGameThread)(PBZPlugin* self, PBZCallback fn, void* user);
    int (*IsGameThread)(void);

    /* ---- overlay and input ------------------------------------------------------------- */
    void* (*ImGuiContext)(void);   /* NULL until the overlay has started */
    void (*ImGuiAllocators)(void** allocFn, void** freeFn, void** userData);
    const char* (*ImGuiVersion)(void);
    float (*UIScale)(void);
    int (*IsMenuOpen)(void);
    int (*IsGameForeground)(void);
    int (*WantsTextInput)(void);   /* a text field in the menu has focus: don't act on hotkeys */

    /* ---- memory -------------------------------------------------------------------------- */
    int (*Read)(uintptr_t address, void* out, size_t size);         /* 0 instead of crashing */
    int (*Write)(uintptr_t address, const void* in, size_t size);
    uintptr_t (*GameModule)(void);           /* PBZ.exe base address */
    uint32_t (*GameTimestamp)(void);         /* PBZ.exe build timestamp */
    /* Finds a byte pattern ("48 8B ?? ?? 00 00") in the game's code. The result is cached per
       game build, so only the first launch after an update scans. 0 if not found. */
    uintptr_t (*FindPattern)(const char* pattern);
    int (*InstructionLength)(uintptr_t address);   /* 0 if it can't be decoded */

    /* ---- code hooks and patches (created disabled) -------------------------------------- */
    PBZHook* (*CreateMidHook)(PBZPlugin* self, uintptr_t address, PBZMidHookFn fn, void* user);
    int (*EnableMidHook)(PBZHook* hook, int enable);
    int (*HookedLength)(PBZHook* hook);      /* bytes of original code the hook covers */
    PBZPatch* (*CreatePatch)(PBZPlugin* self, uintptr_t address, const void* bytes, size_t size);
    int (*EnablePatch)(PBZPatch* patch, int enable);

    /* ---- Unreal Engine reflection --------------------------------------------------------- */
    int (*UEReady)(void);
    int32_t (*ObjectCount)(void);
    uintptr_t (*ObjectAt)(int32_t index);
    void (*ForEachObject)(PBZObjectVisitor fn, void* user);
    int (*GetObjectInfo)(uintptr_t object, PBZObjectInfo* out);
    /* Still registered and not garbage; with expectedClass != 0, also still that class. */
    int (*IsAlive)(uintptr_t object, uintptr_t expectedClass);
    int (*IsChildOf)(uintptr_t cls, uintptr_t base);
    int (*NameToString)(uint64_t fname, char* buf, size_t size);
    int (*ObjectName)(uintptr_t object, char* buf, size_t size);
    int (*ObjectPath)(uintptr_t object, char* buf, size_t size);   /* "/Script/Engine.Actor" */
    uintptr_t (*FindObject)(const char* path);
    uintptr_t (*FindClass)(const char* shortName);    /* first class/struct with this name */
    int (*FindProperty)(uintptr_t structOrClass, const char* name, PBZPropInfo* out);
    void (*ForEachProperty)(uintptr_t structOrClass, PBZPropertyVisitor fn, void* user);
    uintptr_t (*FindFunction)(uintptr_t cls, const char* name);   /* searches super classes */
    uintptr_t (*FunctionExec)(uintptr_t function);   /* native exec thunk (UFunction::Func) */
    uintptr_t (*FunctionImpl)(uintptr_t function);   /* C++ function the thunk calls, or 0 */
    /* UObject::ProcessEvent: calls a UFunction with a parameter block laid out as the
       function's properties describe. Game thread only (see RunOnGameThread). */
    int (*CallFunction)(uintptr_t object, uintptr_t function, void* params);
    int (*CanCallFunctions)(void);
} PBZApi;

typedef int (*PBZPluginLoadFn)(PBZPlugin* self, const PBZApi* api);
typedef void (*PBZPluginUnloadFn)(void);

#ifdef __cplusplus
}  /* extern "C" */

/* ---------------------------------------------------------------- C++ conveniences */
#include <string>

namespace pbzsdk {

inline std::string ObjectName(const PBZApi* api, uintptr_t object) {
    char buf[256];
    return api->ObjectName(object, buf, sizeof(buf)) ? std::string(buf) : std::string();
}

inline std::string ObjectPath(const PBZApi* api, uintptr_t object) {
    char buf[1024];
    return api->ObjectPath(object, buf, sizeof(buf)) ? std::string(buf) : std::string();
}

inline std::string NameToString(const PBZApi* api, uint64_t fname) {
    char buf[256];
    return api->NameToString(fname, buf, sizeof(buf)) ? std::string(buf) : std::string();
}

template <class T>
bool Read(const PBZApi* api, uintptr_t address, T& out) {
    return address && api->Read(address, &out, sizeof(T));
}

template <class T>
bool Write(const PBZApi* api, uintptr_t address, const T& value) {
    return address && api->Write(address, &value, sizeof(T));
}

}  // namespace pbzsdk

#endif /* __cplusplus */

#endif /* PBZ_SDK_H */
