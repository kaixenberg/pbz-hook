#pragma once
// PBZ Trainer: a PBZ Hook plugin with the cheats of the FLiNG "Plus 36" trainer, written
// against the engine's API (pbz_sdk.h). Settings live in PBZTrainer.ini next to the DLL.
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "pbz_sdk.h"

namespace trainer {

extern const PBZApi* api;
extern PBZPlugin* self;
void Log(const char* fmt, ...);

// ------------------------------------------------------------------ features

enum FeatureId {
    // Player
    F_GodMode, F_InfiniteHealth, F_InfiniteShachi, F_InfiniteEssence, F_InfiniteSpark, F_Stealth, F_FastWeaponSwap,
    // Combat
    F_OneHitBreak, F_BreakMult, F_OneHitKill, F_DamageMult, F_DefenseMult, F_ShachiConsumption, F_EssenceGain,
    // Resources and items
    F_EditDust, F_DustMult, F_EditDays, F_EditItem, F_NoMedicineUse, F_NoItemUse, F_NoShopDecrease,
    F_IgnoreUpgradeReq, F_UnlockNightmare,
    // Movement and world
    F_GameSpeed, F_MoveSpeed, F_PlayerSpeed, F_AISpeed, F_JumpHeight, F_Gravity, F_FOV, F_FlyMode, F_FlyUp, F_FlyDown,
    // Teleport
    F_SaveLocation, F_Teleport, F_UndoTeleport,
    F_Count
};

enum class Kind {
    Toggle,       // on / off
    ToggleValue,  // on / off with a number (multiplier, speed, FOV)
    Action,       // one-shot "Apply"
    ActionValue,  // one-shot with a number (set amount, fly height, slot)
};

struct Hotkey {
    int vk = 0;  // 0 = none
    bool ctrl = false, alt = false, shift = false;
};

struct Feature {
    FeatureId id;
    const char* key;            // INI key
    const char* label;
    const char* defaultHotkey;  // FLiNG's layout
    Kind kind;
    double defValue, minValue, maxValue;
    const char* format;         // value format for the menu
    const char* help;
    std::atomic<bool> on{false};
    std::atomic<double> value{0};
    std::atomic<bool> trigger{false};  // pending one-shot request
    std::atomic<bool> available{false};
    std::atomic<const char*> reason{"waiting for the game"};  // why it's unavailable
};

Feature& F(FeatureId id);
Feature* AllFeatures();  // F_Count entries

std::string HotkeyText(const Hotkey& h);
bool ParseHotkey(const std::string& text, Hotkey& out);
Hotkey GetHotkey(FeatureId id);
void SetHotkey(FeatureId id, const Hotkey& h);
extern std::atomic<bool> g_capturingHotkey;  // the menu is waiting for a key to bind

void LoadSettings();
void CheckSettingsFile();    // applies edits made to PBZTrainer.ini while the game runs
void MarkDirty();
void SaveSettingsIfDirty();  // debounced
void SaveSettingsNow();
extern std::atomic<bool> g_hotkeysEnabled;
extern std::atomic<bool> g_restoreToggles;
void PollHotkeys();
void Activate(Feature& f, bool fromHotkey);

// ------------------------------------------------------------------ teleport slots

constexpr int kSlots = 5;
struct Location {
    bool valid = false;
    std::string map;
    double x = 0, y = 0, z = 0;
};
Location GetSlot(int index);  // thread-safe (the menu and the engine thread both use them)
void SetSlot(int index, const Location& loc);
extern std::atomic<int> g_slot;  // selected slot (0-based)

// ------------------------------------------------------------------ game state (game.cpp)

struct Status {
    bool ueReady = false, inGame = false, attrs = false, world = false, dust = false, days = false, backpack = false;
    float health = 0, healthMax = 0, shachi = 0, shachiMax = 0;
    int64_t dustValue = 0, daysValue = 0;
    std::string map;
    double x = 0, y = 0, z = 0;
    std::string selectedItem;  // last item the inventory UI asked about
    int selectedAmount = -1;
    std::string message = "Waiting for the game to finish loading...";
};
Status GetStatus();

struct InventoryItem {
    uint64_t id;  // FName
    std::string name;
    uintptr_t info;  // PBZInventoryInfo
    int amount;
};
std::vector<InventoryItem> GetInventory();
void SetItemAmount(uintptr_t info, int amount);  // queued for the tick
extern std::atomic<bool> g_inventoryWanted;     // menu shows the inventory: keep it fresh

void GameTick();         // engine thread, ~100 Hz
void GameShutdown();     // undo state changes before unloading

// Values the hook handlers read on game threads (kept current by GameTick).
struct Shared {
    std::atomic<uintptr_t> pawn{0}, attrSet{0}, characterClass{0};
    std::atomic<uint32_t> nameHealth{0}, nameShachi{0};
    std::atomic<int32_t> offShachi{-1}, offEssence{-1}, offMindDust{-1};
    std::atomic<uint64_t> selectedItem{0};
};
extern Shared g_shared;

// ------------------------------------------------------------------ hooks (hooks.cpp)

void StartHookSetup();   // background: pattern scans, hook creation
void StopHookSetup();
void UpdateHooks();      // engine thread: enable exactly the hooks the active features need
int HooksReady();
int HooksTotal();

// ------------------------------------------------------------------ menu (menu.cpp)

void DrawMenu(void*);

}  // namespace trainer
