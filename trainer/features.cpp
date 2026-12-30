// Feature table, hotkeys and settings (PBZTrainer.ini next to PBZTrainer.dll).
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "trainer.h"

namespace trainer {

std::atomic<bool> g_hotkeysEnabled{true};
std::atomic<bool> g_restoreToggles{true};
std::atomic<int> g_slot{0};

namespace {
std::mutex g_slotsMutex;
Location g_slots[kSlots];
}  // namespace

Location GetSlot(int index) {
    std::lock_guard<std::mutex> lock(g_slotsMutex);
    return index >= 0 && index < kSlots ? g_slots[index] : Location{};
}

void SetSlot(int index, const Location& loc) {
    std::lock_guard<std::mutex> lock(g_slotsMutex);
    if (index >= 0 && index < kSlots) g_slots[index] = loc;
}

namespace {

#define T Kind::Toggle
#define TV Kind::ToggleValue
#define A Kind::Action
#define AV Kind::ActionValue

// Hotkeys follow the FLiNG trainer's layout (NumLock on).
Feature g_features[F_Count] = {
    {F_GodMode, "GodMode", "God Mode / Ignore Hits", "Num1", T, 0, 0, 0, "", "Enemy attacks don't connect with you."},
    {F_InfiniteHealth, "InfiniteHealth", "Infinite Health", "Num2", T, 0, 0, 0, "", "Refills Health about 100 times a second."},
    {F_InfiniteShachi, "InfiniteShachi", "Infinite Sha-Chi", "Num3", T, 0, 0, 0, "", ""},
    {F_InfiniteEssence, "InfiniteEssence", "Infinite Sha-Chi Essence", "Num4", T, 0, 0, 0, "", "Keeps the ultimate charge full."},
    {F_InfiniteSpark, "InfiniteSpark", "Infinite Remnant Spark", "Num5", T, 0, 0, 0, "", ""},
    {F_Stealth, "StealthMode", "Stealth Mode", "Num6", T, 0, 0, 0, "", "Enemies don't detect you."},
    {F_FastWeaponSwap, "FastWeaponSwap", "Fast Weapon Swap", "Num7", T, 0, 0, 0, "", "Weapon swap cooldown becomes 0.1 s."},
    {F_OneHitBreak, "OneHitBreak", "One Hit Break", "Num8", T, 0, 0, 0, "", "Any hit breaks an enemy's Sha-Chi (guard)."},
    {F_BreakMult, "BreakMultiplier", "Break Multiplier", "Num9", TV, 2.0, 0.1, 20, "%.1fx", "Multiplies the Sha-Chi damage you deal to enemies."},
    {F_OneHitKill, "OneHitKills", "One Hit Kills", "Num0", T, 0, 0, 0, "", "Super damage: any hit kills an enemy."},
    {F_DamageMult, "DamageMultiplier", "Damage Multiplier", "Num.", TV, 2.0, 0.1, 20, "%.1fx", "Multiplies the Health damage you deal to enemies."},
    {F_DefenseMult, "DefenseMultiplier", "Defense Multiplier", "Num+", TV, 2.0, 0.1, 20, "%.1fx", "Damage you take is divided by this."},
    {F_ShachiConsumption, "ShachiConsumptionRate", "Sha-Chi Consumption", "Num/", TV, 0.5, 0.0, 5, "%.2fx", "Scales how much Sha-Chi your actions use."},
    {F_EssenceGain, "EssenceGainRate", "Essence Gain Rate", "Num*", TV, 2.0, 0.1, 20, "%.1fx", "Scales how fast Sha-Chi Essence (ultimate) charges."},
    {F_EditDust, "EditRemnantDust", "Edit Remnant Dust", "Ctrl+Num1", AV, 9999999, 0, 99999999, "%.0f", "Sets your Remnant Dust."},
    {F_DustMult, "RemnantDustMultiplier", "Remnant Dust Multiplier", "Ctrl+Num2", TV, 2.0, 0.1, 50, "%.1fx", "Multiplies the Remnant Dust you gain."},
    {F_EditDays, "EditDaysRemaining", "Edit Days Remaining", "Ctrl+Num3", AV, 66, 0, 999, "%.0f", "Sets the days remaining."},
    {F_EditItem, "EditSelectedItem", "Edit Selected Item", "Ctrl+Num4", AV, 50, 0, 9999, "%.0f", "Sets the amount of the item you last looked at in the inventory. The inventory list below can edit any item."},
    {F_NoMedicineUse, "MedicinesWontDecrease", "Medicines Won't Decrease", "Ctrl+Num5", T, 0, 0, 0, "", "Using a medicine doesn't use up a charge."},
    {F_NoItemUse, "ItemsWontDecrease", "Items Won't Decrease", "Ctrl+Num6", T, 0, 0, 0, "", "Using or spending an item doesn't reduce it while you have more than you use."},
    {F_NoShopDecrease, "ShopItemsWontDecrease", "Shop Stock Won't Decrease", "Ctrl+Num7", T, 0, 0, 0, "", "Buying from a shop doesn't reduce its stock."},
    {F_IgnoreUpgradeReq, "IgnoreUpgradeRequirement", "Ignore Upgrade Requirements", "Alt+Num1", T, 0, 0, 0, "", "Equipment upgrades skip the material check. This affects every 'has enough items' check in the game."},
    {F_UnlockNightmare, "Unlock66Days", "Unlock 66 Days Difficulty", "Alt+Num2", A, 0, 0, 0, "", "Lets you pick the 66 Days difficulty. Press its hotkey on the title screen (the menu only opens in game), then start a new game."},
    {F_GameSpeed, "GameSpeed", "Game Speed", "Alt+Num3", TV, 2.5, 0.1, 5, "%.2fx", "Speeds up or slows down the whole game."},
    {F_MoveSpeed, "MoveSpeed", "Move Speed", "Alt+Num4", TV, 2.0, 0.1, 5, "%.2fx", "Walking and running speed only."},
    {F_PlayerSpeed, "PlayerSpeed", "Player Speed", "Alt+Num5", TV, 2.0, 0.1, 5, "%.2fx", "Speeds up your character, animations and attacks included."},
    {F_AISpeed, "AISpeed", "AI Speed", "Alt+Num6", TV, 0.5, 0.05, 5, "%.2fx", "Speed of every other character."},
    {F_JumpHeight, "JumpHeight", "Jump Height", "Alt+Num7", TV, 2.0, 0.1, 10, "%.1fx", ""},
    {F_Gravity, "Gravity", "Gravity", "Alt+Num8", TV, 0.5, 0.0, 5, "%.2fx", "Your character's gravity."},
    {F_FOV, "FieldOfView", "Field of View", "Alt+Num9", TV, 100, 40, 150, "%.0f", ""},
    {F_FlyMode, "FlyMode", "Fly Mode", "Alt+Num0", T, 0, 0, 0, "", "No gravity for you. Use Fly Up / Fly Down to change height."},
    {F_FlyUp, "FlyUp", "Fly Up", "Alt+Num+", AV, 100, 10, 5000, "%.0f cm", "Moves you up by this much."},
    {F_FlyDown, "FlyDown", "Fly Down", "Alt+Num-", AV, 100, 10, 5000, "%.0f cm", "Moves you down by this much."},
    {F_SaveLocation, "SaveLocation", "Save Location", "Alt+Num/", A, 0, 0, 0, "", "Saves your position in the selected slot."},
    {F_Teleport, "Teleport", "Teleport", "Alt+Num*", A, 0, 0, 0, "", "Teleports to the selected slot."},
    {F_UndoTeleport, "UndoTeleport", "Undo Teleport", "Alt+Num.", A, 0, 0, 0, "", "Back to where you were before the last teleport."},
};

#undef T
#undef TV
#undef A
#undef AV

struct KeyName {
    int vk;
    const char* name;
};
const KeyName kKeyNames[] = {
    {VK_NUMPAD0, "Num0"}, {VK_NUMPAD1, "Num1"}, {VK_NUMPAD2, "Num2"}, {VK_NUMPAD3, "Num3"},
    {VK_NUMPAD4, "Num4"}, {VK_NUMPAD5, "Num5"}, {VK_NUMPAD6, "Num6"}, {VK_NUMPAD7, "Num7"},
    {VK_NUMPAD8, "Num8"}, {VK_NUMPAD9, "Num9"}, {VK_MULTIPLY, "Num*"}, {VK_ADD, "Num+"},
    {VK_SUBTRACT, "Num-"}, {VK_DECIMAL, "Num."}, {VK_DIVIDE, "Num/"},
    {VK_F1, "F1"}, {VK_F2, "F2"}, {VK_F3, "F3"}, {VK_F4, "F4"}, {VK_F5, "F5"}, {VK_F6, "F6"},
    {VK_F7, "F7"}, {VK_F8, "F8"}, {VK_F9, "F9"}, {VK_F10, "F10"}, {VK_F11, "F11"}, {VK_F12, "F12"},
    {VK_INSERT, "Insert"}, {VK_DELETE, "Del"}, {VK_HOME, "Home"}, {VK_END, "End"}, {VK_PRIOR, "PageUp"},
    {VK_NEXT, "PageDown"}, {VK_UP, "Up"}, {VK_DOWN, "Down"}, {VK_LEFT, "Left"}, {VK_RIGHT, "Right"},
    {VK_SPACE, "Space"}, {VK_TAB, "Tab"}, {VK_RETURN, "Enter"}, {VK_BACK, "Backspace"}, {VK_PAUSE, "Pause"},
    {VK_OEM_3, "`"}, {VK_OEM_MINUS, "-"}, {VK_OEM_PLUS, "="}, {VK_OEM_4, "["}, {VK_OEM_6, "]"},
    {VK_OEM_1, ";"}, {VK_OEM_7, "'"}, {VK_OEM_COMMA, ","}, {VK_OEM_PERIOD, "."}, {VK_OEM_2, "/"},
    {VK_XBUTTON1, "Mouse4"}, {VK_XBUTTON2, "Mouse5"}, {VK_MBUTTON, "Mouse3"},
};

// Hotkeys are packed into one atomic word so the menu (render thread) can rebind them while
// the engine thread polls them.
std::atomic<uint32_t> g_hotkeys[F_Count];

uint32_t Pack(const Hotkey& h) {
    return static_cast<uint32_t>(h.vk & 0xFF) | (h.ctrl ? 0x100u : 0) | (h.alt ? 0x200u : 0) | (h.shift ? 0x400u : 0);
}
Hotkey Unpack(uint32_t v) {
    Hotkey h;
    h.vk = static_cast<int>(v & 0xFF);
    h.ctrl = v & 0x100;
    h.alt = v & 0x200;
    h.shift = v & 0x400;
    return h;
}

std::mutex g_saveMutex;
std::atomic<ULONGLONG> g_dirtyAt{0};
uint64_t g_ownWriteStamp = 0;  // the INI's write time after our own last save

std::wstring IniPath() {
    std::wstring p = api->PluginPath(self);
    size_t dot = p.find_last_of(L'.');
    return (dot == std::wstring::npos ? p : p.substr(0, dot)) + L".ini";
}

std::string IniGet(const wchar_t* section, const char* key, const char* def) {
    wchar_t wkey[64], wdef[128], out[512];
    MultiByteToWideChar(CP_UTF8, 0, key, -1, wkey, 64);
    MultiByteToWideChar(CP_UTF8, 0, def, -1, wdef, 128);
    GetPrivateProfileStringW(section, wkey, wdef, out, 512, IniPath().c_str());
    char buf[1024];
    WideCharToMultiByte(CP_UTF8, 0, out, -1, buf, sizeof(buf), nullptr, nullptr);
    return buf;
}

bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

uint64_t IniStamp() {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(IniPath().c_str(), GetFileExInfoStandard, &a)) return 0;
    return (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
}

// Reads PBZTrainer.ini. At startup the enabled cheats are only restored when RestoreToggles is
// on; after an edit made while the game runs, the file is applied as written.
void ReadSettings(bool startup) {
    g_hotkeysEnabled = IniGet(L"Trainer", "HotkeysEnabled", "1") != "0";
    g_restoreToggles = IniGet(L"Trainer", "RestoreToggles", "1") != "0";
    int slot = atoi(IniGet(L"Trainer", "Slot", "1").c_str());
    g_slot = slot >= 1 && slot <= kSlots ? slot - 1 : 0;
    for (Feature& f : g_features) {
        Hotkey h;
        if (!ParseHotkey(IniGet(L"Hotkeys", f.key, f.defaultHotkey), h)) ParseHotkey(f.defaultHotkey, h);
        g_hotkeys[f.id] = Pack(h);
        f.value = f.defValue;
        if (f.kind == Kind::ToggleValue || f.kind == Kind::ActionValue) {
            std::string v = IniGet(L"Values", f.key, "");
            if (!v.empty()) {
                double d = atof(v.c_str());
                if (d >= f.minValue && d <= f.maxValue) f.value = d;
            }
        }
        bool toggle = f.kind == Kind::Toggle || f.kind == Kind::ToggleValue;
        f.on = toggle && (!startup || g_restoreToggles) && IniGet(L"Enabled", f.key, "0") == "1";
    }
    for (int i = 0; i < kSlots; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "Slot%d", i + 1);
        std::string v = IniGet(L"Locations", key, "");
        Location loc;
        char map[256]{};
        if (sscanf(v.c_str(), "%255[^|]|%lf|%lf|%lf", map, &loc.x, &loc.y, &loc.z) == 4) {
            loc.valid = true;
            loc.map = map;
        }
        SetSlot(i, loc);
    }
}

}  // namespace

Feature& F(FeatureId id) { return g_features[id]; }
Feature* AllFeatures() { return g_features; }

std::string HotkeyText(const Hotkey& h) {
    if (!h.vk) return "-";
    std::string s;
    if (h.ctrl) s += "Ctrl+";
    if (h.alt) s += "Alt+";
    if (h.shift) s += "Shift+";
    for (const KeyName& k : kKeyNames)
        if (k.vk == h.vk) return s + k.name;
    if ((h.vk >= 'A' && h.vk <= 'Z') || (h.vk >= '0' && h.vk <= '9')) return s + static_cast<char>(h.vk);
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%02X", h.vk);
    return s + buf;
}

bool ParseHotkey(const std::string& text, Hotkey& out) {
    Hotkey h;
    std::string rest = text;
    while (!rest.empty() && rest.back() == ' ') rest.pop_back();
    if (rest.empty() || rest == "-" || rest == "None") {
        out = h;
        return true;
    }
    for (;;) {
        if (rest.rfind("Ctrl+", 0) == 0) h.ctrl = true, rest.erase(0, 5);
        else if (rest.rfind("Alt+", 0) == 0) h.alt = true, rest.erase(0, 4);
        else if (rest.rfind("Shift+", 0) == 0) h.shift = true, rest.erase(0, 6);
        else break;
    }
    for (const KeyName& k : kKeyNames) {
        if (_stricmp(rest.c_str(), k.name) == 0) {
            h.vk = k.vk;
            out = h;
            return true;
        }
    }
    if (rest.size() == 1 && ((rest[0] >= 'A' && rest[0] <= 'Z') || (rest[0] >= 'a' && rest[0] <= 'z') ||
                             (rest[0] >= '0' && rest[0] <= '9'))) {
        h.vk = toupper(static_cast<unsigned char>(rest[0]));
        out = h;
        return true;
    }
    if (rest.rfind("0x", 0) == 0) {
        h.vk = static_cast<int>(strtol(rest.c_str() + 2, nullptr, 16)) & 0xFF;
        out = h;
        return h.vk != 0;
    }
    return false;
}

Hotkey GetHotkey(FeatureId id) { return Unpack(g_hotkeys[id].load()); }
void SetHotkey(FeatureId id, const Hotkey& h) {
    g_hotkeys[id] = Pack(h);
    MarkDirty();
}

void LoadSettings() {
    ReadSettings(true);
    g_ownWriteStamp = IniStamp();
    Log("Settings loaded from %ls", IniPath().c_str());
}

// Engine thread, about once a second: applies edits made to PBZTrainer.ini while the game runs.
void CheckSettingsFile() {
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (now - last < 1000 || g_dirtyAt.load()) return;
    last = now;
    uint64_t stamp = IniStamp();
    if (!stamp || stamp == g_ownWriteStamp) return;
    std::lock_guard<std::mutex> lock(g_saveMutex);
    ReadSettings(false);
    g_ownWriteStamp = stamp;
    Log("PBZTrainer.ini was edited: settings reloaded");
    api->Notify("Trainer settings reloaded from PBZTrainer.ini");
}

void MarkDirty() { g_dirtyAt = GetTickCount64(); }

void SaveSettingsNow() {
    std::lock_guard<std::mutex> lock(g_saveMutex);
    g_dirtyAt = 0;
    std::string out;
    char line[512];
    out += "; PBZ Trainer settings (written by the trainer; edit while the game is closed)\n";
    out += "; Hotkeys: Num0-Num9 Num. Num+ Num- Num* Num/ F1-F12 A-Z 0-9 Insert Del Home End PageUp PageDown ...\n";
    out += ";          with Ctrl+ / Alt+ / Shift+ in front, or - for none. Numpad keys need NumLock on.\n\n";
    out += "[Trainer]\n";
    snprintf(line, sizeof(line), "HotkeysEnabled=%d\nRestoreToggles=%d\nSlot=%d\n\n", g_hotkeysEnabled ? 1 : 0,
             g_restoreToggles ? 1 : 0, g_slot.load() + 1);
    out += line;
    out += "[Enabled]\n";
    for (Feature& f : g_features) {
        if (f.kind != Kind::Toggle && f.kind != Kind::ToggleValue) continue;
        snprintf(line, sizeof(line), "%s=%d\n", f.key, f.on ? 1 : 0);
        out += line;
    }
    out += "\n[Values]\n";
    for (Feature& f : g_features) {
        if (f.kind != Kind::ToggleValue && f.kind != Kind::ActionValue) continue;
        snprintf(line, sizeof(line), "%s=%g\n", f.key, f.value.load());
        out += line;
    }
    out += "\n[Hotkeys]\n";
    for (Feature& f : g_features) {
        snprintf(line, sizeof(line), "%s=%s\n", f.key, HotkeyText(GetHotkey(f.id)).c_str());
        out += line;
    }
    out += "\n[Locations]\n";
    for (int i = 0; i < kSlots; ++i) {
        Location l = GetSlot(i);
        if (!l.valid) continue;
        snprintf(line, sizeof(line), "Slot%d=%s|%.3f|%.3f|%.3f\n", i + 1, l.map.c_str(), l.x, l.y, l.z);
        out += line;
    }
    // Write to a temporary file and swap it in, so a crash mid-write can't corrupt the settings.
    std::wstring path = IniPath(), tmp = path + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) {
        Log("Could not write %ls", tmp.c_str());
        return;
    }
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) Log("Could not replace %ls", path.c_str());
    g_ownWriteStamp = IniStamp();
}

void SaveSettingsIfDirty() {
    ULONGLONG at = g_dirtyAt.load();
    if (at && GetTickCount64() - at > 1000) SaveSettingsNow();
}

void Activate(Feature& f, bool fromHotkey) {
    if (!f.available) {
        if (fromHotkey) api->Notify((std::string(f.label) + ": not available (" + f.reason.load() + ")").c_str());
        return;
    }
    if (f.kind == Kind::Toggle || f.kind == Kind::ToggleValue) {
        bool on = !f.on.load();
        f.on = on;
        MarkDirty();
        if (fromHotkey) api->Notify((std::string(f.label) + (on ? ": ON" : ": OFF")).c_str());
    } else {
        f.trigger = true;  // carried out (and reported) by the game tick
    }
}

std::atomic<bool> g_capturingHotkey{false};

void PollHotkeys() {
    static bool prev[F_Count]{};
    static bool prevGlobal = false;
    bool fg = api->IsGameForeground() != 0;
    bool ctrl = Down(VK_CONTROL), alt = Down(VK_MENU), shift = Down(VK_SHIFT);
    // Ctrl+Shift+Home turns all hotkeys off and on (as in FLiNG's trainers).
    bool global = fg && ctrl && shift && Down(VK_HOME);
    if (global && !prevGlobal) {
        g_hotkeysEnabled = !g_hotkeysEnabled.load();
        MarkDirty();
        api->Notify(g_hotkeysEnabled ? "Trainer hotkeys ON" : "Trainer hotkeys OFF");
    }
    prevGlobal = global;
    bool allow = fg && g_hotkeysEnabled && !api->WantsTextInput() && !g_capturingHotkey;
    for (int i = 0; i < F_Count; ++i) {
        Hotkey h = GetHotkey(static_cast<FeatureId>(i));
        bool d = allow && h.vk && Down(h.vk) && ctrl == h.ctrl && alt == h.alt && shift == h.shift;
        if (d && !prev[i]) Activate(g_features[i], true);
        prev[i] = d;
    }
}

}  // namespace trainer
