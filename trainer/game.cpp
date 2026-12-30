// Game state: finds the player and the objects the cheats act on (through the engine's Unreal
// reflection), and runs the cheats that only read or write game data. Code-hook cheats are in
// hooks.cpp; they read g_shared, which this file keeps current.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "trainer.h"

namespace trainer {

Shared g_shared;
std::atomic<bool> g_inventoryWanted{false};

namespace {

using Ptr = uintptr_t;

template <class T>
bool Rd(Ptr a, T& v) {
    return a && api->Read(a, &v, sizeof(T));
}
template <class T>
T R(Ptr a) {
    T v{};
    Rd(a, v);
    return v;
}
template <class T>
bool Wr(Ptr a, const T& v) {
    return a && api->Write(a, &v, sizeof(T));
}

std::string Name(Ptr obj) { return pbzsdk::ObjectName(api, obj); }
std::string Path(Ptr obj) { return pbzsdk::ObjectPath(api, obj); }
Ptr ClassOf(Ptr obj) {
    PBZObjectInfo i;
    return api->GetObjectInfo(obj, &i) ? i.cls : 0;
}
Ptr OuterOf(Ptr obj) {
    PBZObjectInfo i;
    return api->GetObjectInfo(obj, &i) ? i.outer : 0;
}

struct Prop {
    int32_t offset = -1;
    int32_t size = 0;
    uint32_t nameIndex = 0;
    uint8_t boolByteOffset = 0, boolByteMask = 1;
    std::string type;
    explicit operator bool() const { return offset >= 0; }
};

Prop GetProp(Ptr cls, const char* name) {
    Prop p;
    PBZPropInfo i;
    if (!cls || !api->FindProperty(cls, name, &i)) return p;
    p.offset = i.offset;
    p.size = i.elementSize;
    p.nameIndex = i.nameIndex;
    p.boolByteOffset = i.boolByteOffset;
    p.boolByteMask = i.boolByteMask ? i.boolByteMask : 1;
    p.type = i.type;
    return p;
}

struct Fn {
    Ptr fn = 0;
    int size = 0;
    std::vector<std::pair<std::string, int>> params;
    int Param(const char* name) const {
        for (const auto& [n, off] : params)
            if (n == name) return off;
        return -1;
    }
};

Fn GetFn(Ptr cls, const char* name) {
    Fn f;
    f.fn = cls ? api->FindFunction(cls, name) : 0;
    if (!f.fn) return f;
    api->ForEachProperty(
        f.fn,
        [](const char* n, const PBZPropInfo* i, void* user) {
            Fn* fn = static_cast<Fn*>(user);
            fn->params.emplace_back(n, i->offset);
            fn->size = std::max(fn->size, i->offset + i->elementSize * std::max(1, i->arrayDim));
        },
        &f);
    return f;
}

struct Attr {
    Prop cur, max;
};

// ------------------------------------------------------------------ static discovery (once)

struct Static {
    bool resolved = false;
    Ptr pcClass = 0, wsClass = 0, attrClass = 0, characterClass = 0, backpackClass = 0, gameSystemClass = 0,
        invInfoClass = 0;
    Prop pawn, playerState, customTimeDilation, timeDilation, rootComponent, relativeLocation, characterMovement,
        movementMode, inventories, currentAmount, itemId, canSelectNightmare, mindDust;
    Attr health, shachi, essence, essenceCount, spark;
    Fn teleportTo, setActorLocation, getActorRotation;
} S;

void LogProp(const char* label, const Prop& p) {
    if (p) Log("  %-34s +0x%x (%s)", label, p.offset, p.type.c_str());
    else Log("  %-34s NOT FOUND", label);
}

Attr GetAttr(const char* base) {
    Attr a;
    a.cur = GetProp(S.attrClass, base);
    a.max = GetProp(S.attrClass, (std::string(base) + "_Max").c_str());
    return a;
}

void SetAvailable(FeatureId id, bool ok, const char* reason) {
    F(id).reason = ok ? "" : reason;
    F(id).available = ok;
}

void ResolveStatic() {
    S.pcClass = api->FindObject("/Script/Engine.PlayerController");
    S.wsClass = api->FindObject("/Script/Engine.WorldSettings");
    S.characterClass = api->FindObject("/Script/Engine.Character");
    Ptr controller = api->FindObject("/Script/Engine.Controller");
    Ptr actor = api->FindObject("/Script/Engine.Actor");
    Ptr scene = api->FindObject("/Script/Engine.SceneComponent");
    Ptr cmc = api->FindObject("/Script/Engine.CharacterMovementComponent");
    S.pawn = GetProp(controller, "Pawn");
    S.playerState = GetProp(controller, "PlayerState");
    S.customTimeDilation = GetProp(actor, "CustomTimeDilation");
    S.timeDilation = GetProp(S.wsClass, "TimeDilation");
    S.rootComponent = GetProp(actor, "RootComponent");
    S.relativeLocation = GetProp(scene, "RelativeLocation");
    S.characterMovement = GetProp(S.characterClass, "CharacterMovement");
    S.movementMode = GetProp(cmc, "MovementMode");
    S.attrClass = api->FindObject("/Script/CharacterBasics.BasicAttributeSet");
    if (!S.attrClass) S.attrClass = api->FindClass("BasicAttributeSet");
    S.health = GetAttr("Health");
    S.shachi = GetAttr("Shachi");
    S.essence = GetAttr("UltimateCharge");
    S.essenceCount = GetAttr("UltimateChargeCount");
    S.spark = GetAttr("SpiritShadow");
    S.mindDust = GetProp(S.attrClass, "MindDustAdditiveMultiplier");
    S.backpackClass = api->FindObject("/Script/ProjectPBZ.PBZBackPackSubsystem");
    S.inventories = GetProp(S.backpackClass, "Inventories");
    S.invInfoClass = api->FindObject("/Script/ProjectPBZ.PBZInventoryInfo");
    S.currentAmount = GetProp(S.invInfoClass, "CurrentAmount");
    S.itemId = GetProp(S.invInfoClass, "ItemId");
    S.gameSystemClass = api->FindObject("/Script/ProjectPBZ.PBZGameSystem");
    S.canSelectNightmare = GetProp(S.gameSystemClass, "bCanSelectNightMare");
    S.teleportTo = GetFn(actor, "K2_TeleportTo");
    S.setActorLocation = GetFn(actor, "K2_SetActorLocation");
    S.getActorRotation = GetFn(actor, "K2_GetActorRotation");

    Log("Game classes: PlayerController %s, BasicAttributeSet %s, PBZBackPackSubsystem %s, PBZGameSystem %s",
        S.pcClass ? "ok" : "MISSING", S.attrClass ? "ok" : "MISSING", S.backpackClass ? "ok" : "MISSING",
        S.gameSystemClass ? "ok" : "MISSING");
    LogProp("Controller.Pawn", S.pawn);
    LogProp("Actor.CustomTimeDilation", S.customTimeDilation);
    LogProp("WorldSettings.TimeDilation", S.timeDilation);
    LogProp("Actor.RootComponent", S.rootComponent);
    LogProp("SceneComponent.RelativeLocation", S.relativeLocation);
    LogProp("CharacterMovement.MovementMode", S.movementMode);
    LogProp("Attr.Health / _Max", S.health.max ? S.health.cur : Prop{});
    LogProp("Attr.Shachi / _Max", S.shachi.max ? S.shachi.cur : Prop{});
    LogProp("Attr.UltimateCharge / _Max", S.essence.max ? S.essence.cur : Prop{});
    LogProp("Attr.SpiritShadow / _Max", S.spark.max ? S.spark.cur : Prop{});
    LogProp("Attr.MindDustAdditiveMultiplier", S.mindDust);
    LogProp("BackPack.Inventories", S.inventories);
    LogProp("InventoryInfo.CurrentAmount", S.currentAmount);
    LogProp("GameSystem.bCanSelectNightMare", S.canSelectNightmare);
    Log("  K2_TeleportTo %s (params 0x%x), K2_SetActorLocation %s, calling game functions: %s",
        S.teleportTo.fn ? "found" : "MISSING", S.teleportTo.size, S.setActorLocation.fn ? "found" : "MISSING",
        api->CanCallFunctions() ? "yes" : "not yet");

    g_shared.characterClass = S.characterClass;
    g_shared.nameHealth = S.health.cur.nameIndex;
    g_shared.nameShachi = S.shachi.cur.nameIndex;
    g_shared.offShachi = S.shachi.cur.offset;
    g_shared.offEssence = S.essence.cur.offset;
    g_shared.offMindDust = S.mindDust.offset;

    const char* noAttr = "attribute data not found";
    SetAvailable(F_InfiniteHealth, S.health.cur && S.health.max, noAttr);
    SetAvailable(F_InfiniteShachi, S.shachi.cur && S.shachi.max, noAttr);
    SetAvailable(F_InfiniteEssence, S.essence.cur && S.essence.max, noAttr);
    SetAvailable(F_InfiniteSpark, S.spark.cur && S.spark.max, noAttr);
    SetAvailable(F_GameSpeed, static_cast<bool>(S.timeDilation), "WorldSettings.TimeDilation not found");
    SetAvailable(F_PlayerSpeed, static_cast<bool>(S.customTimeDilation), "Actor.CustomTimeDilation not found");
    SetAvailable(F_EditDust, true, "");
    SetAvailable(F_EditDays, true, "");
    SetAvailable(F_EditItem, S.inventories && S.currentAmount, "inventory data not found");
    SetAvailable(F_UnlockNightmare, S.gameSystemClass && S.canSelectNightmare, "PBZGameSystem not found");
    bool canMove = S.rootComponent && S.relativeLocation;
    for (FeatureId id : {F_SaveLocation, F_Teleport, F_UndoTeleport, F_FlyUp, F_FlyDown})
        SetAvailable(id, canMove, "player position not found");
    S.resolved = true;
}

// ------------------------------------------------------------------ live targets

// Remembers the class too: a freed object's memory can be reused by a new object.
struct Target {
    Ptr obj = 0, cls = 0;
    bool Valid() const { return obj && api->IsAlive(obj, cls); }
};

struct Targets {
    Target pc, pawn, attr, world, backpack;
    Ptr playerState = 0, level = 0, worldObj = 0, cmc = 0;
    Prop dust, days;
    Ptr dustOwner = 0, daysOwner = 0;
    std::vector<Ptr> gameSystems;
} T;

enum : uint8_t { kPC = 1, kWS = 2, kAttr = 4, kBackpack = 8, kGameSystem = 16 };

void ScanTargets() {
    struct Found {
        Ptr obj, cls, outer;
    };
    struct Scan {
        std::unordered_map<Ptr, uint8_t> kinds;  // class -> kind bits (classes repeat a lot)
        std::vector<Found> pcs, worlds, attrs, backpacks, systems;
    } scan;
    api->ForEachObject(
        [](Ptr obj, void* user) -> int {
            auto* sc = static_cast<Scan*>(user);
            PBZObjectInfo info;
            if (!api->GetObjectInfo(obj, &info) || info.isDefault) return 1;
            auto it = sc->kinds.find(info.cls);
            uint8_t k;
            if (it != sc->kinds.end()) {
                k = it->second;
            } else {
                k = 0;
                if (api->IsChildOf(info.cls, S.pcClass)) k |= kPC;
                else if (api->IsChildOf(info.cls, S.wsClass)) k |= kWS;
                else if (S.attrClass && api->IsChildOf(info.cls, S.attrClass)) k |= kAttr;
                else if (S.backpackClass && api->IsChildOf(info.cls, S.backpackClass)) k |= kBackpack;
                else if (S.gameSystemClass && api->IsChildOf(info.cls, S.gameSystemClass)) k |= kGameSystem;
                sc->kinds.emplace(info.cls, k);
            }
            if (!k) return 1;
            Found f{obj, info.cls, info.outer};
            if (k & kPC) sc->pcs.push_back(f);
            if (k & kWS) sc->worlds.push_back(f);
            if (k & kAttr) sc->attrs.push_back(f);
            if (k & kBackpack) sc->backpacks.push_back(f);
            if (k & kGameSystem) sc->systems.push_back(f);
            return 1;
        },
        &scan);

    Targets t;
    for (const Found& pc : scan.pcs) {
        Ptr pawn = 0;
        if (S.pawn && Rd(pc.obj + S.pawn.offset, pawn) && pawn && api->IsAlive(pawn, 0)) {
            t.pc = {pc.obj, pc.cls};
            t.pawn = {pawn, ClassOf(pawn)};
            if (S.playerState) Rd(pc.obj + S.playerState.offset, t.playerState);
            break;
        }
    }
    if (t.pawn.obj) {
        Ptr pawn = t.pawn.obj, ps = t.playerState;
        t.level = OuterOf(pawn);
        t.worldObj = OuterOf(t.level);
        auto pickAttr = [&](auto&& match) {
            for (const Found& a : scan.attrs)
                if (!t.attr.obj && match(a)) t.attr = {a.obj, a.cls};
        };
        pickAttr([&](const Found& a) { return a.outer == pawn; });
        pickAttr([&](const Found& a) { return ps && a.outer == ps; });
        pickAttr([&](const Found& a) { return OuterOf(a.outer) == pawn; });
        // Remnant Dust and the days remaining are fields of the player character blueprint.
        for (Ptr owner : {pawn, ps, t.pc.obj}) {
            if (!owner) continue;
            Ptr cls = ClassOf(owner);
            if (!t.dust) {
                t.dust = GetProp(cls, "ConsciousnessDust");
                if (t.dust) t.dustOwner = owner;
            }
            if (!t.days) {
                t.days = GetProp(cls, "RemainingDays");
                if (t.days) t.daysOwner = owner;
            }
        }
        if (S.characterMovement) Rd(pawn + S.characterMovement.offset, t.cmc);
    }
    // The main world's settings live in the player's level; with World Partition there are
    // hundreds of other WorldSettings (one per streamed level).
    for (const Found& w : scan.worlds)
        if (t.level && w.outer == t.level && api->IsAlive(w.obj, 0)) t.world = {w.obj, w.cls};
    for (const Found& w : scan.worlds)
        if (!t.world.obj && api->IsAlive(w.obj, 0) && Name(w.outer) == "PersistentLevel") t.world = {w.obj, w.cls};
    for (const Found& b : scan.backpacks)
        if (!t.backpack.obj && api->IsAlive(b.obj, 0) && (!t.worldObj || b.outer == t.worldObj)) t.backpack = {b.obj, b.cls};
    for (const Found& b : scan.backpacks)
        if (!t.backpack.obj && api->IsAlive(b.obj, 0)) t.backpack = {b.obj, b.cls};
    for (const Found& g : scan.systems)
        if (api->IsAlive(g.obj, 0)) t.gameSystems.push_back(g.obj);

    bool changed = t.pawn.obj != T.pawn.obj || t.attr.obj != T.attr.obj || t.world.obj != T.world.obj ||
                   t.backpack.obj != T.backpack.obj;
    T = t;
    if (changed) {
        Log("Targets: %zu controllers, %zu attribute sets, %zu world settings, %zu backpacks, %zu game systems",
            scan.pcs.size(), scan.attrs.size(), scan.worlds.size(), scan.backpacks.size(), scan.systems.size());
        Log("  pawn     %s", T.pawn.obj ? Path(T.pawn.obj).c_str() : "(none)");
        Log("  attrs    %s", T.attr.obj ? Name(T.attr.obj).c_str() : "(none)");
        Log("  world    %s", T.worldObj ? Name(T.worldObj).c_str() : "(none)");
        Log("  backpack %s", T.backpack.obj ? Path(T.backpack.obj).c_str() : "(none)");
        if (T.dust) Log("  dust     +0x%x (%s), days +0x%x", T.dust.offset, T.dust.type.c_str(), T.days.offset);
    }
}

bool TargetsNeedRescan() {
    if (!T.pc.Valid() || !T.pawn.Valid() || !T.attr.Valid() || !T.world.Valid() || !T.backpack.Valid()) return true;
    Ptr pawn = 0;
    return !Rd(T.pc.obj + S.pawn.offset, pawn) || pawn != T.pawn.obj;
}

// ------------------------------------------------------------------ attribute helpers

// Attributes are FGameplayAttributeData { vtable; float BaseValue; float CurrentValue; }.
bool ReadAttr(Ptr set, const Prop& p, float& v) {
    return p && Rd(set + p.offset + (p.type == "StructProperty" ? 0xC : 0), v);
}

void WriteAttr(Ptr set, const Prop& p, float v) {
    if (!p) return;
    Ptr base = set + p.offset;
    if (p.type == "StructProperty") {
        Wr(base + 0x8, v);
        Wr(base + 0xC, v);
    } else {
        Wr(base, v);
    }
}

void RefillFromMax(const Attr& a, bool enabled) {
    if (!enabled || !a.cur || !a.max) return;
    Ptr set = T.attr.obj;
    float maxValue = 0, current = 0;
    if (ReadAttr(set, a.max, maxValue) && maxValue > 0 && ReadAttr(set, a.cur, current) && current < maxValue)
        WriteAttr(set, a.cur, maxValue);
}

bool ReadNumber(Ptr addr, const Prop& p, int64_t& out) {
    if (p.type == "IntProperty") {
        int32_t v;
        if (!Rd(addr, v)) return false;
        out = v;
        return true;
    }
    if (p.type == "Int64Property") return Rd(addr, out);
    if (p.type == "FloatProperty") {
        float v;
        if (!Rd(addr, v)) return false;
        out = static_cast<int64_t>(v);
        return true;
    }
    return false;
}

bool WriteNumber(Ptr addr, const Prop& p, int64_t value) {
    if (p.type == "IntProperty") return Wr(addr, static_cast<int32_t>(value));
    if (p.type == "Int64Property") return Wr(addr, value);
    if (p.type == "FloatProperty") return Wr(addr, static_cast<float>(value));
    return false;
}

void ApplyTimeDilation(Ptr obj, const Prop& prop, bool enabled, float value, bool& wasEnabled) {
    if (!obj || !prop) return;
    Ptr addr = obj + prop.offset;
    if (enabled) {
        float current = 0;
        if (Rd(addr, current) && current != value) Wr(addr, value);
    } else if (wasEnabled) {
        Wr(addr, 1.0f);
    }
    wasEnabled = enabled;
}

// ------------------------------------------------------------------ inventory

std::mutex g_invMutex;
std::vector<InventoryItem> g_inventory;
struct PendingSet {
    Ptr info;
    int amount;
};
std::vector<PendingSet> g_pendingSets;

// Inventories is a TMap<FName, UPBZInventoryInfo*>: a sparse array of 0x18-byte elements
// {key, value, hash links} plus a bit array marking the slots in use.
std::vector<InventoryItem> ReadInventory() {
    std::vector<InventoryItem> out;
    if (!T.backpack.Valid() || !S.inventories || !S.currentAmount || !S.invInfoClass) return out;
    Ptr map = T.backpack.obj + S.inventories.offset;
    struct {
        Ptr data;
        int32_t num, max;
        uint32_t inlineBits[4];
        Ptr secondaryBits;
        int32_t numBits, maxBits;
    } m{};
    if (!api->Read(map, &m, sizeof(m)) || !m.data || m.num < 0 || m.num > 100000) return out;
    std::vector<uint32_t> bits((static_cast<size_t>(m.num) + 31) / 32);
    if (m.secondaryBits) {
        if (!api->Read(m.secondaryBits, bits.data(), bits.size() * 4)) return out;
    } else {
        for (size_t i = 0; i < bits.size() && i < 4; ++i) bits[i] = m.inlineBits[i];
    }
    for (int32_t i = 0; i < m.num; ++i) {
        if (!(bits[static_cast<size_t>(i) / 32] & (1u << (i % 32)))) continue;
        struct {
            uint64_t key;
            Ptr value;
        } e{};
        if (!api->Read(m.data + static_cast<Ptr>(i) * 0x18, &e, sizeof(e)) || !e.value) continue;
        if (!api->IsAlive(e.value, 0) || !api->IsChildOf(ClassOf(e.value), S.invInfoClass)) continue;
        InventoryItem item;
        item.id = e.key;
        item.name = pbzsdk::NameToString(api, e.key);
        item.info = e.value;
        item.amount = R<int32_t>(e.value + S.currentAmount.offset);
        out.push_back(std::move(item));
    }
    std::sort(out.begin(), out.end(), [](const InventoryItem& a, const InventoryItem& b) { return a.name < b.name; });
    return out;
}

const InventoryItem* FindItem(const std::vector<InventoryItem>& items, uint64_t id) {
    for (const InventoryItem& it : items)
        if (it.id == id) return &it;
    return nullptr;
}

bool WriteItemAmount(Ptr info, int amount) {
    if (!info || !S.currentAmount || !api->IsAlive(info, 0) || !api->IsChildOf(ClassOf(info), S.invInfoClass)) return false;
    return Wr(info + S.currentAmount.offset, static_cast<int32_t>(amount));
}

// ------------------------------------------------------------------ teleport (game thread)

struct TeleportJob {
    double x, y, z;
};
std::mutex g_tpMutex;
TeleportJob g_tpJob{};
std::atomic<int> g_tpResult{0};  // 0 idle, 1 running, 2 done, 3 failed
std::string g_tpMessage;
Location g_undo;

bool ReadPlayerLocation(double out[3]) {
    if (!T.pawn.Valid() || !S.rootComponent || !S.relativeLocation) return false;
    Ptr root = R<Ptr>(T.pawn.obj + S.rootComponent.offset);
    return root && api->Read(root + S.relativeLocation.offset, out, 24);
}

void TeleportTask(void*) {
    TeleportJob job;
    {
        std::lock_guard<std::mutex> lock(g_tpMutex);
        job = g_tpJob;
    }
    Ptr pawn = g_shared.pawn.load();
    if (!pawn || !api->IsAlive(pawn, 0)) {
        g_tpResult = 3;
        return;
    }
    double loc[3] = {job.x, job.y, job.z};
    bool ok = false;
    if (api->CanCallFunctions() && S.teleportTo.fn && S.teleportTo.size <= 0x100) {
        double rot[3] = {0, 0, 0};
        alignas(16) uint8_t rp[0x40]{};
        int rr = S.getActorRotation.Param("ReturnValue");
        if (S.getActorRotation.fn && rr >= 0 && api->CallFunction(pawn, S.getActorRotation.fn, rp)) memcpy(rot, rp + rr, 24);
        alignas(16) uint8_t p[0x100]{};
        int dl = S.teleportTo.Param("DestLocation"), dr = S.teleportTo.Param("DestRotation"),
            ret = S.teleportTo.Param("ReturnValue");
        if (dl >= 0 && dr >= 0 && ret >= 0) {
            memcpy(p + dl, loc, 24);
            memcpy(p + dr, rot, 24);
            ok = api->CallFunction(pawn, S.teleportTo.fn, p) && p[ret];
        }
        if (!ok && S.setActorLocation.fn && S.setActorLocation.size <= 0x200) {
            // K2_TeleportTo refuses spots it thinks are blocked: move there anyway.
            alignas(16) uint8_t q[0x200]{};
            int nl = S.setActorLocation.Param("NewLocation"), tp = S.setActorLocation.Param("bTeleport");
            if (nl >= 0 && tp >= 0) {
                memcpy(q + nl, loc, 24);
                q[tp] = 1;
                ok = api->CallFunction(pawn, S.setActorLocation.fn, q);
            }
        }
    }
    if (!ok && S.rootComponent && S.relativeLocation) {
        // No game function calls: move the root component directly (the movement code picks
        // the new position up on its next update).
        Ptr root = R<Ptr>(pawn + S.rootComponent.offset);
        ok = root && api->Write(root + S.relativeLocation.offset, loc, 24);
    }
    g_tpResult = ok ? 2 : 3;
}

void StartTeleport(double x, double y, double z, const char* what) {
    if (g_tpResult.load() == 1) return;  // one at a time
    double here[3];
    if (!ReadPlayerLocation(here)) {
        api->Notify("Teleport: load a save first");
        return;
    }
    g_undo = {true, T.worldObj ? Name(T.worldObj) : "", here[0], here[1], here[2]};
    {
        std::lock_guard<std::mutex> lock(g_tpMutex);
        g_tpJob = {x, y, z};
        g_tpMessage = what;
    }
    g_tpResult = 1;
    if (!api->RunOnGameThread(self, TeleportTask, nullptr)) {
        g_tpResult = 0;
        api->Notify("Teleport: the game window isn't ready");
    }
}

// ------------------------------------------------------------------ actions

void Notifyf(const char* fmt, ...) {
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    api->Notify(buf);
}

void RunActions(Status& st, const std::vector<InventoryItem>& inventory) {
    bool inGame = T.pawn.Valid();
    if (F(F_EditDust).trigger.exchange(false)) {
        auto v = static_cast<int64_t>(F(F_EditDust).value.load());
        bool ok = T.dust && T.dustOwner && api->IsAlive(T.dustOwner, 0) && WriteNumber(T.dustOwner + T.dust.offset, T.dust, v);
        if (ok) Notifyf("Remnant Dust set to %lld", static_cast<long long>(v));
        else api->Notify("Remnant Dust: load a save first");
        Log("Set Remnant Dust to %lld: %s", static_cast<long long>(v), ok ? "ok" : "failed");
    }
    if (F(F_EditDays).trigger.exchange(false)) {
        auto v = static_cast<int64_t>(F(F_EditDays).value.load());
        bool ok = T.days && T.daysOwner && api->IsAlive(T.daysOwner, 0) && WriteNumber(T.daysOwner + T.days.offset, T.days, v);
        if (ok) Notifyf("Days remaining set to %lld", static_cast<long long>(v));
        else api->Notify("Days remaining: load a save first");
        Log("Set days remaining to %lld: %s", static_cast<long long>(v), ok ? "ok" : "failed");
    }
    if (F(F_EditItem).trigger.exchange(false)) {
        uint64_t id = g_shared.selectedItem.load();
        const InventoryItem* item = id ? FindItem(inventory, id) : nullptr;
        int v = static_cast<int>(F(F_EditItem).value.load());
        if (!id) api->Notify("Edit item: select an item in the inventory first");
        else if (!item) Notifyf("Edit item: %s is not in your inventory", pbzsdk::NameToString(api, id).c_str());
        else if (WriteItemAmount(item->info, v)) Notifyf("%s set to %d", item->name.c_str(), v);
        else api->Notify("Edit item failed");
    }
    {
        std::vector<PendingSet> sets;
        {
            std::lock_guard<std::mutex> lock(g_invMutex);
            sets.swap(g_pendingSets);
        }
        for (const PendingSet& s : sets)
            if (!WriteItemAmount(s.info, s.amount)) api->Notify("Setting the item amount failed");
    }
    if (F(F_UnlockNightmare).trigger.exchange(false)) {
        int n = 0;
        for (Ptr gs : T.gameSystems) {
            if (!S.canSelectNightmare || !api->IsAlive(gs, 0)) continue;
            Ptr addr = gs + S.canSelectNightmare.offset + S.canSelectNightmare.boolByteOffset;
            uint8_t b = R<uint8_t>(addr);
            if (Wr(addr, static_cast<uint8_t>(b | S.canSelectNightmare.boolByteMask))) ++n;
        }
        if (n) api->Notify("66 Days difficulty unlocked");
        else api->Notify("66 Days: game system not found yet");
        Log("Unlock 66 Days: set on %d game system(s)", n);
    }

    // Teleport and saved locations
    if (F(F_SaveLocation).trigger.exchange(false)) {
        double here[3];
        int slot = g_slot.load();
        if (ReadPlayerLocation(here)) {
            SetSlot(slot, {true, T.worldObj ? Name(T.worldObj) : "", here[0], here[1], here[2]});
            SaveSettingsNow();
            Notifyf("Location saved to slot %d", slot + 1);
        } else {
            api->Notify("Save location: load a save first");
        }
    }
    if (F(F_Teleport).trigger.exchange(false)) {
        int slot = g_slot.load();
        Location l = GetSlot(slot);
        std::string map = T.worldObj ? Name(T.worldObj) : "";
        if (!l.valid) Notifyf("Slot %d is empty: save a location first", slot + 1);
        else if (!inGame) api->Notify("Teleport: load a save first");
        else if (!l.map.empty() && l.map != map) Notifyf("Slot %d was saved on another map (%s)", slot + 1, l.map.c_str());
        else StartTeleport(l.x, l.y, l.z, "Teleported");
    }
    if (F(F_UndoTeleport).trigger.exchange(false)) {
        std::string map = T.worldObj ? Name(T.worldObj) : "";
        if (!g_undo.valid || g_undo.map != map) api->Notify("Nothing to undo");
        else StartTeleport(g_undo.x, g_undo.y, g_undo.z, "Teleport undone");
    }
    for (FeatureId id : {F_FlyUp, F_FlyDown}) {
        if (!F(id).trigger.exchange(false)) continue;
        double here[3];
        if (!ReadPlayerLocation(here)) {
            api->Notify("Fly height: load a save first");
            continue;
        }
        double dz = F(id).value.load() * (id == F_FlyUp ? 1 : -1);
        StartTeleport(here[0], here[1], here[2] + dz, id == F_FlyUp ? "Up" : "Down");
    }
    int tp = g_tpResult.load();
    if (tp >= 2 && g_tpResult.compare_exchange_strong(tp, 0)) {
        std::string msg;
        {
            std::lock_guard<std::mutex> lock(g_tpMutex);
            msg = g_tpMessage;
        }
        if (tp == 2) api->Notify(msg.c_str());
        else api->Notify("Teleport failed");
    }
    (void)st;
}

// AI speed writes each character's CustomTimeDilation (hooks.cpp). When it's turned off,
// characters still at that value go back to normal speed.
void ResetAiSpeeds(float value) {
    if (!S.characterClass || !S.customTimeDilation) return;
    struct Ctx {
        float value;
        Ptr pawn;
        int count;
    } ctx{value, T.pawn.obj, 0};
    api->ForEachObject(
        [](Ptr obj, void* user) -> int {
            auto* c = static_cast<Ctx*>(user);
            PBZObjectInfo info;
            if (obj == c->pawn || !api->GetObjectInfo(obj, &info) || info.isDefault) return 1;
            if (!api->IsChildOf(info.cls, S.characterClass)) return 1;
            Ptr addr = obj + S.customTimeDilation.offset;
            float v = 0;
            if (Rd(addr, v) && v == c->value && Wr(addr, 1.0f)) ++c->count;
            return 1;
        },
        &ctx);
    Log("AI speed off: %d characters back to normal speed", ctx.count);
}

std::mutex g_statusMutex;
Status g_status;

}  // namespace

Status GetStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_status;
}

std::vector<InventoryItem> GetInventory() {
    std::lock_guard<std::mutex> lock(g_invMutex);
    return g_inventory;
}

void SetItemAmount(uintptr_t info, int amount) {
    std::lock_guard<std::mutex> lock(g_invMutex);
    g_pendingSets.push_back({info, amount});
}

void GameTick() {
    Status st;
    st.ueReady = api->UEReady() != 0;
    if (!st.ueReady) {
        std::lock_guard<std::mutex> lock(g_statusMutex);
        g_status = st;
        return;
    }
    if (!S.resolved) ResolveStatic();

    static ULONGLONG lastScan = 0;
    ULONGLONG now = GetTickCount64();
    if ((lastScan == 0 || TargetsNeedRescan()) && now - lastScan > 3000) {
        ScanTargets();
        lastScan = GetTickCount64();
    }

    bool attrOk = T.attr.Valid();
    bool pawnOk = T.pawn.Valid();
    bool worldOk = T.world.Valid();
    g_shared.pawn = pawnOk ? T.pawn.obj : 0;
    g_shared.attrSet = attrOk ? T.attr.obj : 0;
    if (attrOk) {
        RefillFromMax(S.health, F(F_InfiniteHealth).on);
        RefillFromMax(S.shachi, F(F_InfiniteShachi).on);
        RefillFromMax(S.essence, F(F_InfiniteEssence).on);
        RefillFromMax(S.essenceCount, F(F_InfiniteEssence).on);
        RefillFromMax(S.spark, F(F_InfiniteSpark).on);
        ReadAttr(T.attr.obj, S.health.cur, st.health);
        ReadAttr(T.attr.obj, S.health.max, st.healthMax);
        ReadAttr(T.attr.obj, S.shachi.cur, st.shachi);
        ReadAttr(T.attr.obj, S.shachi.max, st.shachiMax);
    }
    static bool gameSpeedWasOn = false, playerSpeedWasOn = false;
    if (worldOk)
        ApplyTimeDilation(T.world.obj, S.timeDilation, F(F_GameSpeed).on,
                          static_cast<float>(F(F_GameSpeed).value.load()), gameSpeedWasOn);
    if (pawnOk)
        ApplyTimeDilation(T.pawn.obj, S.customTimeDilation, F(F_PlayerSpeed).on,
                          static_cast<float>(F(F_PlayerSpeed).value.load()), playerSpeedWasOn);
    static bool aiWasOn = false;
    static float aiLast = 1.0f;
    bool aiOn = F(F_AISpeed).on && F(F_AISpeed).available;
    if (aiOn) aiLast = static_cast<float>(F(F_AISpeed).value.load());
    if (aiWasOn && !aiOn) ResetAiSpeeds(aiLast);
    aiWasOn = aiOn;

    // Inventory: refreshed once a second while the menu shows it or an item is selected.
    static std::vector<InventoryItem> inventory;
    static ULONGLONG lastInventory = 0;
    bool wantInventory = g_inventoryWanted.load() || g_shared.selectedItem.load() || F(F_EditItem).trigger.load();
    if (wantInventory && (now - lastInventory > 1000 || F(F_EditItem).trigger.load())) {
        inventory = ReadInventory();
        lastInventory = now;
        std::lock_guard<std::mutex> lock(g_invMutex);
        g_inventory = inventory;
    }
    RunActions(st, inventory);

    st.inGame = pawnOk;
    st.attrs = attrOk;
    st.world = worldOk;
    st.backpack = T.backpack.Valid();
    st.dust = T.dust && T.dustOwner && ReadNumber(T.dustOwner + T.dust.offset, T.dust, st.dustValue);
    st.days = T.days && T.daysOwner && ReadNumber(T.daysOwner + T.days.offset, T.days, st.daysValue);
    st.map = T.worldObj ? Name(T.worldObj) : "";
    double here[3];
    if (ReadPlayerLocation(here)) {
        st.x = here[0];
        st.y = here[1];
        st.z = here[2];
    }
    if (uint64_t sel = g_shared.selectedItem.load()) {
        st.selectedItem = pbzsdk::NameToString(api, sel);
        if (const InventoryItem* it = FindItem(inventory, sel)) st.selectedAmount = it->amount;
    }
    st.message = pawnOk ? (attrOk ? "Ready" : "Player found; attributes not found yet")
                        : "In menus - load a save to enable player cheats";
    std::lock_guard<std::mutex> lock(g_statusMutex);
    g_status = st;
}

void GameShutdown() {
    // Put back what the data cheats changed; hooks are removed by the engine.
    if (T.world.Valid() && S.timeDilation && F(F_GameSpeed).on) Wr(T.world.obj + S.timeDilation.offset, 1.0f);
    if (T.pawn.Valid() && S.customTimeDilation && F(F_PlayerSpeed).on) Wr(T.pawn.obj + S.customTimeDilation.offset, 1.0f);
    if (F(F_AISpeed).on) ResetAiSpeeds(static_cast<float>(F(F_AISpeed).value.load()));
    if (F(F_FlyMode).on && T.pawn.Valid() && T.cmc && S.movementMode) Wr(T.cmc + S.movementMode.offset, static_cast<uint8_t>(1));
}

}  // namespace trainer
