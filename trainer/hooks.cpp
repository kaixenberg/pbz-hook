// Code hooks. The hook sites are the game functions FLiNG's trainer patches, located by byte
// pattern (the engine caches the results per game build); the handlers are this plugin's own.
// A hook is only enabled while a feature that needs it is on.
#include <windows.h>

#include <cstring>

#include "trainer.h"

namespace trainer {
namespace {

using Ptr = uintptr_t;

// ------------------------------------------------------------------ handler parameters

// Written by UpdateHooks (engine thread), read by the handlers on game threads.
struct Params {
    std::atomic<bool> god{false}, weaponCd{false}, oneHitBreak{false}, breakOn{false}, oneHitKill{false},
        damageOn{false}, defenseOn{false}, shachiOn{false}, essenceOn{false}, dustOn{false}, noMedicine{false},
        noItemUse{false}, moveOn{false}, aiOn{false}, jumpOn{false}, gravityOn{false}, fovOn{false}, flyOn{false},
        flyRestore{false};
    std::atomic<float> breakMult{1}, damageMult{1}, defenseMult{1}, shachiRate{1}, essenceRate{1}, dustMult{1},
        moveMult{1}, aiSpeed{1}, jumpMult{1}, gravityMult{1}, fov{0};
} P;

constexpr auto kRelaxed = std::memory_order_relaxed;

// Displacements read from the hooked instructions themselves.
int32_t g_godDisp, g_jumpDisp, g_gravityDisp, g_fovDisp, g_flyDisp, g_timeDisp, g_propStack;

// Objects at the hook sites are ones the game is using right now, so their headers can be
// read directly. UObject: ClassPrivate at +0x10, OuterPrivate at +0x20.
inline Ptr ClassFast(Ptr obj) { return *reinterpret_cast<Ptr*>(obj + 0x10); }
inline Ptr OuterFast(Ptr obj) { return *reinterpret_cast<Ptr*>(obj + 0x20); }

inline void SetXmmFloat(PBZXmm& x, float v) {
    // movss xmm, [mem] clears the rest of the register.
    memcpy(&x.u32[0], &v, 4);
    x.u32[1] = x.u32[2] = x.u32[3] = 0;
}

// Class -> "is a Character" cache for the component-tick hook (runs thousands of times a
// frame). Each slot is one word: class pointer | result bit, so readers never see half an entry.
std::atomic<uint64_t> g_classCache[1024];

bool IsCharacter(Ptr cls) {
    if (!cls) return false;
    size_t h = static_cast<size_t>((cls >> 3) * 0x9E3779B97F4A7C15ull >> 54);
    for (int probe = 0; probe < 8; ++probe) {
        std::atomic<uint64_t>& slot = g_classCache[(h + probe) & 1023];
        uint64_t v = slot.load(kRelaxed);
        if ((v & ~7ull) == cls) return v & 1;
        if (v == 0) {
            bool r = api->IsChildOf(cls, g_shared.characterClass.load(kRelaxed)) != 0;
            uint64_t expected = 0;
            slot.compare_exchange_strong(expected, cls | (r ? 1 : 0));
            return r;
        }
    }
    return api->IsChildOf(cls, g_shared.characterClass.load(kRelaxed)) != 0;
}

// ------------------------------------------------------------------ handlers

// mov rdi, [rdx+disp]: the object a hit is about to be applied to. Clearing it makes the game
// skip the hit when it involves the player.
int OnGodMode(PBZHookContext* c, void*) {
    Ptr target = *reinterpret_cast<Ptr*>(c->rdx + g_godDisp);
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (P.god.load(kRelaxed) && pawn && (target == pawn || c->rdx == pawn || OuterFast(c->rdx) == pawn)) target = 0;
    c->rdi = target;
    return 1;
}

// addss xmm6, [rsi+rdi+34h]: the weapon swap cooldown.
int OnWeaponCooldown(PBZHookContext* c, void*) {
    if (P.weaponCd.load(kRelaxed)) *reinterpret_cast<float*>(c->rsi + c->rdi + 0x34) = 0.1f;
    return 0;
}

// movss xmm3, [rax+rcx*8+38h]: one gameplay-effect modifier about to be applied to the
// attribute set in rdi. +0x20/+0x28 is the attribute's name path, +0x38 the magnitude
// (negative = damage).
int OnDamage(PBZHookContext* c, void*) {
    Ptr target = c->rdi;
    if (!target) return 0;
    Ptr entry = c->rax + c->rcx * 8;
    float* magnitude = reinterpret_cast<float*>(entry + 0x38);
    float v = *magnitude;
    if (!(v < 0) || *reinterpret_cast<int32_t*>(entry + 0x28) < 1) return 0;
    Ptr names = *reinterpret_cast<Ptr*>(entry + 0x20);
    uint32_t attribute = 0;
    if (!names || !api->Read(names, &attribute, 4)) return 0;
    uint32_t health = g_shared.nameHealth.load(kRelaxed), shachi = g_shared.nameShachi.load(kRelaxed);
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (pawn && OuterFast(target) == pawn) {
        float d = P.defenseMult.load(kRelaxed);
        if (attribute != health || !P.defenseOn.load(kRelaxed) || d <= 0) return 0;
        v /= d;
    } else if (attribute == health) {
        if (P.damageOn.load(kRelaxed)) v *= P.damageMult.load(kRelaxed);
        if (P.oneHitKill.load(kRelaxed)) v = -999999.0f;
    } else if (attribute == shachi) {
        if (P.breakOn.load(kRelaxed)) v *= P.breakMult.load(kRelaxed);
        if (P.oneHitBreak.load(kRelaxed)) v = -999999.0f;
    } else {
        return 0;
    }
    *magnitude = v;
    return 0;
}

// Right after `movss xmm0, [rcx+0Ch]` read an attribute's current value (the function's return
// value); rdi = attribute set, rcx = the attribute's data.
int OnAttributeRead(PBZHookContext* c, void*) {
    if (P.dustOn.load(kRelaxed) && c->rdi == g_shared.attrSet.load(kRelaxed) &&
        static_cast<int64_t>(c->rcx - c->rdi) == g_shared.offMindDust.load(kRelaxed)) {
        float v = c->xmm[0].f32[0];
        c->xmm[0].f32[0] = (v + 1.0f) * P.dustMult.load(kRelaxed) - 1.0f;  // "additive" multiplier: 0 = x1
    }
    return 0;
}

// mov ecx, 0 before `sub eax, esi`: eax = amount owned, esi = amount being removed.
int OnItemDecrease(PBZHookContext* c, void*) {
    if (!P.noItemUse.load(kRelaxed)) return 0;
    auto have = static_cast<int32_t>(static_cast<uint32_t>(c->rax)), use = static_cast<int32_t>(static_cast<uint32_t>(c->rsi));
    if (have > use) c->rax = static_cast<uint32_t>(have + use);
    return 0;
}

// movsxd rbx, [rax+44h] / add rbx, r14: an attribute's base value is about to be set; rax =
// the attribute's FProperty (Offset_Internal at +0x44), r14 = attribute set, the new value is
// a local at [rsp+g_propStack].
int OnAttributeChange(PBZHookContext* c, void*) {
    Ptr prop = c->rax, set = c->r14;
    if (!prop || !set || set != g_shared.attrSet.load(kRelaxed)) return 0;
    int32_t off = *reinterpret_cast<int32_t*>(prop + 0x44);
    float* newValue = reinterpret_cast<float*>(PBZHookRsp(c) + static_cast<uint64_t>(g_propStack));
    float oldValue = *reinterpret_cast<float*>(set + off + 8);  // FGameplayAttributeData::BaseValue
    float delta = *newValue - oldValue;
    if (off == g_shared.offShachi.load(kRelaxed) && P.shachiOn.load(kRelaxed) && delta < 0) {
        float r = P.shachiRate.load(kRelaxed);
        if (r >= 0) *newValue = oldValue + delta * r;
    } else if (off == g_shared.offEssence.load(kRelaxed) && P.essenceOn.load(kRelaxed) && delta > 0) {
        float r = P.essenceRate.load(kRelaxed);
        if (r > 0) *newValue = oldValue + delta * r;
    }
    return 0;
}

// Shortly after the movement component's virtual GetMaxSpeed() returned in xmm0 (nothing in
// between touches xmm0); rbx = component.
int OnMaxSpeed(PBZHookContext* c, void*) {
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (P.moveOn.load(kRelaxed) && pawn && OuterFast(c->rbx) == pawn) c->xmm[0].f32[0] *= P.moveMult.load(kRelaxed);
    return 0;
}

// movss xmm1, [rbx+68h]: a component tick reads its owner's CustomTimeDilation; rbx = owner.
int OnComponentTimeDilation(PBZHookContext* c, void*) {
    Ptr actor = c->rbx;
    if (!actor || actor == g_shared.pawn.load(kRelaxed) || !P.aiOn.load(kRelaxed)) return 0;
    if (IsCharacter(ClassFast(actor))) *reinterpret_cast<float*>(actor + g_timeDisp) = P.aiSpeed.load(kRelaxed);
    return 0;
}

// movsd xmm1, [rbx+disp]: the Z of a pending launch (how this game makes characters jump).
int OnLaunchZ(PBZHookContext* c, void*) {
    double v = *reinterpret_cast<double*>(c->rbx + g_jumpDisp);
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (P.jumpOn.load(kRelaxed) && pawn && OuterFast(c->rbx) == pawn) v *= P.jumpMult.load(kRelaxed);
    c->xmm[1].f64[0] = v;
    c->xmm[1].u64[1] = 0;
    return 1;
}

// movss xmm6, [rcx+disp]: GravityScale in the movement component's GetGravityZ().
int OnGravityScale(PBZHookContext* c, void*) {
    float v = *reinterpret_cast<float*>(c->rcx + g_gravityDisp);
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (P.gravityOn.load(kRelaxed) && pawn && OuterFast(c->rcx) == pawn) v *= P.gravityMult.load(kRelaxed);
    SetXmmFloat(c->xmm[6], v);
    return 1;
}

// movss xmm0, [rcx+disp]: the camera manager's locked FOV, read by GetFOVAngle(); a value
// above zero is used as the view's field of view.
int OnFieldOfView(PBZHookContext* c, void*) {
    float v = *reinterpret_cast<float*>(c->rcx + g_fovDisp);
    float fov = P.fov.load(kRelaxed);
    if (P.fovOn.load(kRelaxed) && fov > 0) v = fov;
    SetXmmFloat(c->xmm[0], v);
    return 1;
}

// cmp byte [rbx+disp], 2 in the movement update; rbx = movement component, disp = MovementMode.
int OnMovementMode(PBZHookContext* c, void*) {
    Ptr pawn = g_shared.pawn.load(kRelaxed);
    if (!pawn || OuterFast(c->rbx) != pawn) return 0;
    auto* mode = reinterpret_cast<uint8_t*>(c->rbx + g_flyDisp);
    if (P.flyOn.load(kRelaxed)) *mode = 5;               // MOVE_Flying
    else if (P.flyRestore.exchange(false)) *mode = 1;    // MOVE_Walking (falls if in the air)
    return 0;
}

// UPBZBackPackSubsystem::UseMedicine(FName MedicineID, int32 Num): Num is in r8.
int OnUseMedicine(PBZHookContext* c, void*) {
    if (P.noMedicine.load(kRelaxed)) c->r8 = 0;
    return 0;
}

// static GetPropData(FName PropID): the inventory screen asks for the item it shows.
int OnGetPropData(PBZHookContext* c, void*) {
    g_shared.selectedItem.store(c->rdx, kRelaxed);
    return 0;
}

// ------------------------------------------------------------------ sites

enum HookId { H_God, H_WeaponCd, H_Damage, H_AttrRead, H_ItemDec, H_AttrChange, H_MaxSpeed, H_TimeDil, H_Launch,
              H_Gravity, H_Fov, H_Fly, H_Medicine, H_PropData, H_Count };

struct HookSite {
    const char* name;
    const char* pattern;   // null: hook a function's implementation instead
    int offset;            // pattern start -> hooked instruction
    int length;            // expected length of the hooked instruction (0 = don't check)
    bool replaces;         // the handler emulates the instruction
    PBZMidHookFn fn;
    const char* function;  // UFunction name for implementation hooks
    std::atomic<PBZHook*> hook{nullptr};
    bool enabled = false;  // engine thread only
};

HookSite g_hooks[H_Count] = {
    {"god mode", "74 ?? 48 8B BA ?? ?? 00 00 ?? 85 ?? 74 ?? B2 01 ?? 8B ?? E8", 2, 7, true, OnGodMode, nullptr},
    {"weapon cooldown", "F3 ?? 0F 5C ?? F3 0F 58 74 3E 34 F3 ?? 0F 5F", 5, 6, false, OnWeaponCooldown, nullptr},
    {"damage", "F3 0F 10 5C C8 38 ?? ?? ?? ?? ?? ?? ?? 74 ?? ?? ?? ?? 48 8B CF E8", 0, 6, false, OnDamage, nullptr},
    {"attribute read", "48 63 ?? ?? 48 03 CF 74 ?? F3 0F 10 41 0C ?? 8B ?? 24", 14, 5, false, OnAttributeRead, nullptr},
    {"item decrease", "74 ?? ?? 8B ?? ?? ?? 00 00 B9 00 00 00 00 2B C6", 9, 5, false, OnItemDecrease, nullptr},
    {"attribute change", "48 63 58 44 49 03 DE 74 ?? ?? 8B ?? E8 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? F3 0F 10 8C 24 ?? ?? 00 00",
     0, 4, false, OnAttributeChange, nullptr},
    {"move speed", "FF 90 ?? ?? 00 00 ?? ?? ?? ?? ?? ?? ?? 48 8B 03 48 8D ?? 24 ?? ?? ?? ?? ?? ?? ?? 0F 28", 13, 3, false,
     OnMaxSpeed, nullptr},
    {"time dilation", "F3 0F 10 4B ?? EB ?? F3 0F 10 ?? ?? ?? ?? ?? 48 8B ?? 28 ?? 8B ?? F3 0F 59 ?? ?? ?? ?? 48 8B ?? FF 90",
     0, 5, false, OnComponentTimeDilation, nullptr},
    {"jump", "F2 0F 10 8B ?? ?? 00 00 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? F2 0F 11 ?? ?? ?? 00 00 FF 90 ?? ?? 00 00",
     0, 8, true, OnLaunchZ, nullptr},
    {"gravity", "F3 0F 10 B1 ?? ?? 00 00 E8 ?? ?? ?? ?? F3 0F 59 ?? 0F 28 ?? 24", 0, 8, true, OnGravityScale, nullptr},
    {"field of view", "F3 0F 10 81 ?? ?? 00 00 ?? ?? ?? 0F 2F ?? 77 ?? ?? 8B ?? FF 90 ?? ?? 00 00 F3 0F 10", 0, 8, true,
     OnFieldOfView, nullptr},
    {"fly mode", "80 BB ?? ?? 00 00 02 75 ?? F6 ?? ?? ?? 00 00 ?? 74 ?? ?? 8B ?? ?? 8B ?? FF ?? ?? ?? 00 00", 0, 7, false,
     OnMovementMode, nullptr},
    {"use medicine", nullptr, 0, 0, false, OnUseMedicine, "UseMedicine"},
    {"inventory selection", nullptr, 0, 0, false, OnGetPropData, "GetPropData"},
};

enum PatchId { P_Stealth, P_Shop, P_Upgrade, P_Count };

struct PatchSite {
    const char* name;
    const char* pattern;
    int offset;
    uint8_t expect[4];
    uint8_t bytes[4];
    int size;
    const char* function;  // patch a function's first bytes instead
    std::atomic<PBZPatch*> patch{nullptr};
    bool enabled = false;
};

PatchSite g_patches[P_Count] = {
    // jne -> nop; jmp (same target): always take the "can't detect" branch.
    {"stealth", "E8 ?? ?? ?? ?? F6 ?? 8D 01 00 00 04 0F 85 ?? ?? 00 00", 0xC, {0x0F, 0x85}, {0x90, 0xE9}, 2, nullptr},
    // mov [rbp+2Ch], eax (the reduced stock) -> 3-byte nop.
    {"shop stock", "89 45 2C ?? ?? ?? E8 ?? ?? ?? ?? 83 7D 2C 00", 0, {0x89, 0x45, 0x2C}, {0x0F, 0x1F, 0x00}, 3, nullptr},
    // HasEnoughItems() -> mov al, 1; ret.
    {"upgrade requirement", nullptr, 0, {}, {0xB0, 0x01, 0xC3}, 3, "HasEnoughItems"},
};

struct Dependency {
    FeatureId feature;
    int hook;   // HookId or -1
    int patch;  // PatchId or -1
};
const Dependency kDeps[] = {
    {F_GodMode, H_God, -1},          {F_FastWeaponSwap, H_WeaponCd, -1}, {F_OneHitBreak, H_Damage, -1},
    {F_BreakMult, H_Damage, -1},     {F_OneHitKill, H_Damage, -1},       {F_DamageMult, H_Damage, -1},
    {F_DefenseMult, H_Damage, -1},   {F_ShachiConsumption, H_AttrChange, -1}, {F_EssenceGain, H_AttrChange, -1},
    {F_DustMult, H_AttrRead, -1},    {F_NoItemUse, H_ItemDec, -1},       {F_MoveSpeed, H_MaxSpeed, -1},
    {F_AISpeed, H_TimeDil, -1},      {F_JumpHeight, H_Launch, -1},       {F_Gravity, H_Gravity, -1},
    {F_FOV, H_Fov, -1},              {F_FlyMode, H_Fly, -1},             {F_NoMedicineUse, H_Medicine, -1},
    {F_Stealth, -1, P_Stealth},      {F_NoShopDecrease, -1, P_Shop},     {F_IgnoreUpgradeReq, -1, P_Upgrade},
};

void SetFeatureState(int hook, int patch, bool ok, const char* reason) {
    for (const Dependency& d : kDeps) {
        if ((hook >= 0 && d.hook == hook) || (patch >= 0 && d.patch == patch)) {
            F(d.feature).reason = ok ? "" : reason;
            F(d.feature).available = ok;
        }
    }
}

int32_t ReadI32(Ptr a) {
    int32_t v = 0;
    api->Read(a, &v, 4);
    return v;
}

// Reads the displacement(s) a handler needs from the instruction it replaces.
void ReadDisplacements(int id, Ptr site, Ptr match) {
    switch (id) {
        case H_God: g_godDisp = ReadI32(site + 3); break;       // 48 8B BA disp32
        case H_Launch: g_jumpDisp = ReadI32(site + 4); break;   // F2 0F 10 8B disp32
        case H_Gravity: g_gravityDisp = ReadI32(site + 4); break;
        case H_Fov: g_fovDisp = ReadI32(site + 4); break;
        case H_Fly: g_flyDisp = ReadI32(site + 2); break;       // 80 BB disp32 imm8
        case H_TimeDil: {
            int8_t d = 0;
            api->Read(site + 4, &d, 1);                          // F3 0F 10 4B disp8
            g_timeDisp = d;
            break;
        }
        case H_AttrChange: g_propStack = ReadI32(match + 28); break;  // movss xmm1, [rsp+disp32]
        default: break;
    }
}

Ptr FunctionImpl(const char* name) {
    Ptr cls = api->FindObject("/Script/ProjectPBZ.PBZBackPackSubsystem");
    Ptr fn = cls ? api->FindFunction(cls, name) : 0;
    return fn ? api->FunctionImpl(fn) : 0;
}

void InstallHook(int id, Ptr site, Ptr match) {
    HookSite& h = g_hooks[id];
    int len = api->InstructionLength(site);
    if (h.length && len != h.length) {
        Log("Hook %s: unexpected instruction at %p (length %d, expected %d)", h.name, reinterpret_cast<void*>(site), len,
            h.length);
        SetFeatureState(id, -1, false, "game code differs (game updated?)");
        return;
    }
    ReadDisplacements(id, site, match);
    PBZHook* hook = api->CreateMidHook(self, site, h.fn, nullptr);
    if (hook && h.replaces && api->HookedLength(hook) != h.length) {
        Log("Hook %s: covers %d bytes, expected %d", h.name, api->HookedLength(hook), h.length);
        hook = nullptr;
    }
    if (!hook) {
        SetFeatureState(id, -1, false, "couldn't install the hook");
        return;
    }
    h.hook = hook;
    Log("Hook %s ready at PBZ.exe+0x%llx", h.name, static_cast<unsigned long long>(site - api->GameModule()));
    SetFeatureState(id, -1, true, "");
}

void InstallPatch(int id, Ptr site) {
    PatchSite& p = g_patches[id];
    uint8_t now[4]{};
    if (p.expect[0] && (!api->Read(site, now, static_cast<size_t>(p.size)) || memcmp(now, p.expect, static_cast<size_t>(p.size)) != 0)) {
        Log("Patch %s: unexpected bytes at %p", p.name, reinterpret_cast<void*>(site));
        SetFeatureState(-1, id, false, "game code differs (game updated?)");
        return;
    }
    PBZPatch* patch = api->CreatePatch(self, site, p.bytes, static_cast<size_t>(p.size));
    if (!patch) {
        SetFeatureState(-1, id, false, "couldn't create the patch");
        return;
    }
    p.patch = patch;
    Log("Patch %s ready at PBZ.exe+0x%llx", p.name, static_cast<unsigned long long>(site - api->GameModule()));
    SetFeatureState(-1, id, true, "");
}

std::atomic<bool> g_stop{false};
HANDLE g_thread = nullptr;
std::atomic<int> g_ready{0};

DWORD WINAPI SetupThread(LPVOID) {
    // Byte patterns don't need Unreal's reflection: scan right away.
    for (int i = 0; i < H_Count && !g_stop; ++i) {
        if (!g_hooks[i].pattern) continue;
        Ptr match = api->FindPattern(g_hooks[i].pattern);
        if (!match) {
            Log("Hook %s: code not found", g_hooks[i].name);
            SetFeatureState(i, -1, false, "code not found in this game version");
            continue;
        }
        InstallHook(i, match + static_cast<Ptr>(g_hooks[i].offset), match);
        if (g_hooks[i].hook.load()) ++g_ready;
    }
    for (int i = 0; i < P_Count && !g_stop; ++i) {
        if (!g_patches[i].pattern) continue;
        Ptr match = api->FindPattern(g_patches[i].pattern);
        if (!match) {
            Log("Patch %s: code not found", g_patches[i].name);
            SetFeatureState(-1, i, false, "code not found in this game version");
            continue;
        }
        InstallPatch(i, match + static_cast<Ptr>(g_patches[i].offset));
        if (g_patches[i].patch.load()) ++g_ready;
    }
    // Hooks on named game functions need reflection and the engine's UFunction layout, which
    // become available a little after the game starts: keep trying for a few minutes.
    bool pending = true;
    for (int attempt = 0; attempt < 600 && pending && !g_stop; ++attempt) {
        pending = false;
        for (int i = 0; i < H_Count; ++i) {
            HookSite& h = g_hooks[i];
            if (!h.function || h.hook.load()) continue;
            Ptr impl = api->UEReady() ? FunctionImpl(h.function) : 0;
            if (!impl) {
                pending = true;
                continue;
            }
            InstallHook(i, impl, impl);
            if (h.hook.load()) ++g_ready;
        }
        for (int i = 0; i < P_Count; ++i) {
            PatchSite& p = g_patches[i];
            if (!p.function || p.patch.load()) continue;
            Ptr impl = api->UEReady() ? FunctionImpl(p.function) : 0;
            if (!impl) {
                pending = true;
                continue;
            }
            InstallPatch(i, impl);
            if (p.patch.load()) ++g_ready;
        }
        if (pending) Sleep(500);
    }
    if (pending) {
        for (int i = 0; i < H_Count; ++i)
            if (g_hooks[i].function && !g_hooks[i].hook.load()) SetFeatureState(i, -1, false, "game function not found");
        for (int i = 0; i < P_Count; ++i)
            if (g_patches[i].function && !g_patches[i].patch.load()) SetFeatureState(-1, i, false, "game function not found");
    }
    Log("Hook setup finished: %d of %d ready", g_ready.load(), HooksTotal());
    return 0;
}

}  // namespace

void StartHookSetup() {
    g_stop = false;
    g_thread = CreateThread(nullptr, 0, SetupThread, nullptr, 0, nullptr);
}

void StopHookSetup() {
    g_stop = true;
    if (g_thread) {
        WaitForSingleObject(g_thread, 15000);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
}

int HooksReady() { return g_ready.load(); }
int HooksTotal() { return static_cast<int>(H_Count) + static_cast<int>(P_Count); }

void UpdateHooks() {
    auto on = [](FeatureId id) { return F(id).on.load() && F(id).available.load(); };
    auto val = [](FeatureId id) { return static_cast<float>(F(id).value.load()); };
    P.god = on(F_GodMode);
    P.weaponCd = on(F_FastWeaponSwap);
    P.oneHitBreak = on(F_OneHitBreak);
    P.breakOn = on(F_BreakMult);
    P.breakMult = val(F_BreakMult);
    P.oneHitKill = on(F_OneHitKill);
    P.damageOn = on(F_DamageMult);
    P.damageMult = val(F_DamageMult);
    P.defenseOn = on(F_DefenseMult);
    P.defenseMult = val(F_DefenseMult);
    P.shachiOn = on(F_ShachiConsumption);
    P.shachiRate = val(F_ShachiConsumption);
    P.essenceOn = on(F_EssenceGain);
    P.essenceRate = val(F_EssenceGain);
    P.dustOn = on(F_DustMult);
    P.dustMult = val(F_DustMult);
    P.noMedicine = on(F_NoMedicineUse);
    P.noItemUse = on(F_NoItemUse);
    P.moveOn = on(F_MoveSpeed);
    P.moveMult = val(F_MoveSpeed);
    P.aiOn = on(F_AISpeed);
    P.aiSpeed = val(F_AISpeed);
    P.jumpOn = on(F_JumpHeight);
    P.jumpMult = val(F_JumpHeight);
    P.gravityOn = on(F_Gravity);
    P.gravityMult = val(F_Gravity);
    P.fovOn = on(F_FOV);
    P.fov = val(F_FOV);
    static bool flyWasOn = false;
    bool fly = on(F_FlyMode);
    if (flyWasOn && !fly) P.flyRestore = true;  // back to walking on the next movement update
    flyWasOn = fly;
    P.flyOn = fly;

    // A map change can free Blueprint classes and reuse their addresses.
    static uintptr_t lastPawn = 0;
    if (g_shared.pawn.load() != lastPawn) {
        lastPawn = g_shared.pawn.load();
        for (auto& slot : g_classCache) slot.store(0);
    }

    bool want[H_Count]{};
    want[H_PropData] = true;  // cheap: only the inventory screen calls it
    want[H_Fly] = P.flyRestore.load();
    for (const Dependency& d : kDeps)
        if (d.hook >= 0 && on(d.feature)) want[d.hook] = true;
    for (int i = 0; i < H_Count; ++i) {
        PBZHook* h = g_hooks[i].hook.load();
        if (!h || want[i] == g_hooks[i].enabled) continue;
        if (api->EnableMidHook(h, want[i])) g_hooks[i].enabled = want[i];
    }
    bool wantPatch[P_Count]{};
    for (const Dependency& d : kDeps)
        if (d.patch >= 0 && on(d.feature)) wantPatch[d.patch] = true;
    for (int i = 0; i < P_Count; ++i) {
        PBZPatch* p = g_patches[i].patch.load();
        if (!p || wantPatch[i] == g_patches[i].enabled) continue;
        if (api->EnablePatch(p, wantPatch[i])) g_patches[i].enabled = wantPatch[i];
    }
}

}  // namespace trainer
