// The trainer's tab in the PBZ Hook menu.
#include <windows.h>

#include <cfloat>
#include <cstring>
#include <initializer_list>

#include "imgui.h"
#include "trainer.h"

namespace trainer {
namespace {

const ImVec4 kGood(0.45f, 0.85f, 0.45f, 1.0f);
const ImVec4 kWait(0.95f, 0.75f, 0.30f, 1.0f);
const ImVec4 kDim(0.56f, 0.56f, 0.60f, 1.0f);
const ImVec4 kOn(0.98f, 0.36f, 0.40f, 1.0f);

// Plugins draw into the engine's ImGui context with their own copy of ImGui: point it at the
// engine's context and allocator (both are built from the same ImGui version).
bool SyncImGui() {
    static int ok = -1;
    if (ok < 0) {
        ok = strcmp(api->ImGuiVersion(), IMGUI_VERSION) == 0;
        if (!ok) Log("ImGui version mismatch (engine %s, trainer %s): menu disabled", api->ImGuiVersion(), IMGUI_VERSION);
    }
    void* ctx = api->ImGuiContext();
    if (!ok || !ctx) return false;
    if (ImGui::GetCurrentContext() != ctx) {
        void *alloc = nullptr, *free = nullptr, *user = nullptr;
        api->ImGuiAllocators(&alloc, &free, &user);
        ImGui::SetAllocatorFunctions(reinterpret_cast<ImGuiMemAllocFunc>(alloc), reinterpret_cast<ImGuiMemFreeFunc>(free), user);
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx));
    }
    return true;
}

void Tooltip(const Feature& f) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) return;
    const char* reason = f.reason.load();
    bool avail = f.available.load();
    if ((!f.help || !*f.help) && avail) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24);
    if (f.help && *f.help) ImGui::TextUnformatted(f.help);
    if (!avail) ImGui::TextColored(kWait, "Not available: %s", reason && *reason ? reason : "waiting for the game");
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void Row(Feature& f) {
    float s = api->UIScale();
    ImGui::TableNextRow();
    ImGui::PushID(f.id);
    bool avail = f.available.load();
    ImGui::TableSetColumnIndex(0);
    ImGui::BeginDisabled(!avail);
    if (f.kind == Kind::Toggle || f.kind == Kind::ToggleValue) {
        bool wasOn = f.on.load(), on = wasOn;
        if (wasOn) ImGui::PushStyleColor(ImGuiCol_Text, kOn);  // enabled cheats stand out
        if (ImGui::Checkbox(f.label, &on)) {
            f.on = on;
            MarkDirty();
        }
        if (wasOn) ImGui::PopStyleColor();
        Tooltip(f);
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(f.label);
        Tooltip(f);
    }

    ImGui::TableSetColumnIndex(1);
    double v = f.value.load();
    if (f.kind == Kind::ToggleValue) {
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::SliderScalar("##v", ImGuiDataType_Double, &v, &f.minValue, &f.maxValue, f.format,
                                ImGuiSliderFlags_AlwaysClamp)) {
            f.value = v;
            MarkDirty();
        }
    } else if (f.kind == Kind::Action) {
        if (ImGui::Button("Apply", ImVec2(-FLT_MIN, 0))) Activate(f, false);
    } else if (f.kind == Kind::ActionValue) {
        float buttonW = 46 * s;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonW - ImGui::GetStyle().ItemSpacing.x);
        if (ImGui::InputScalar("##v", ImGuiDataType_Double, &v, nullptr, nullptr, "%.0f")) {
            if (v < f.minValue) v = f.minValue;
            if (v > f.maxValue) v = f.maxValue;
            f.value = v;
            MarkDirty();
        }
        ImGui::SameLine();
        if (ImGui::Button("Set", ImVec2(-FLT_MIN, 0))) Activate(f, false);
    }
    ImGui::EndDisabled();

    ImGui::TableSetColumnIndex(2);
    std::string key = HotkeyText(GetHotkey(f.id));
    float w = ImGui::CalcTextSize(key.c_str()).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - w);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kDim, "%s", key.c_str());
    ImGui::PopID();
}

void Section(const char* id, std::initializer_list<FeatureId> ids) {
    float s = api->UIScale();
    if (!ImGui::BeginTable(id, 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) return;
    ImGui::TableSetupColumn("feature", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthFixed, 140 * s);
    ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 66 * s);
    for (FeatureId f : ids) Row(F(f));
    ImGui::EndTable();
}

void Inventory(const Status& st) {
    float s = api->UIScale();
    if (!ImGui::TreeNode("Inventory editor")) {
        g_inventoryWanted = false;
        return;
    }
    g_inventoryWanted = true;
    static char filter[64] = "";
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##filter", "Filter by item ID", filter, sizeof(filter));
    std::vector<InventoryItem> items = GetInventory();
    if (!st.backpack) ImGui::TextColored(kDim, "Load a save to see your inventory.");
    else if (items.empty()) ImGui::TextColored(kDim, "Reading the inventory...");
    uint64_t selected = g_shared.selectedItem.load();
    if (ImGui::BeginTable("##inventory", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings,
                          ImVec2(0, 220 * s))) {
        ImGui::TableSetupColumn("item", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("amount", ImGuiTableColumnFlags_WidthFixed, 110 * s);
        for (const InventoryItem& it : items) {
            if (filter[0]) {
                std::string a = it.name, b = filter;
                for (char& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                for (char& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                if (a.find(b) == std::string::npos) continue;
            }
            ImGui::TableNextRow();
            ImGui::PushID(reinterpret_cast<void*>(it.info));
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            if (it.id == selected) ImGui::TextColored(kOn, "%s", it.name.c_str());
            else ImGui::TextUnformatted(it.name.c_str());
            ImGui::TableSetColumnIndex(1);
            int amount = it.amount;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::InputInt("##amount", &amount, 1, 10)) SetItemAmount(it.info, amount < 0 ? 0 : amount);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::TreePop();
}

void Teleport(const Status& st) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Slot");
    for (int i = 0; i < kSlots; ++i) {
        ImGui::SameLine();
        char label[8];
        snprintf(label, sizeof(label), "%d", i + 1);
        if (ImGui::RadioButton(label, g_slot.load() == i)) {
            g_slot = i;
            MarkDirty();
        }
    }
    Section("##teleport", {F_SaveLocation, F_Teleport, F_UndoTeleport});
    for (int i = 0; i < kSlots; ++i) {
        Location l = GetSlot(i);
        if (l.valid)
            ImGui::TextColored(i == g_slot.load() ? kOn : kDim, "%d  %s  (%.0f, %.0f, %.0f)", i + 1, l.map.c_str(), l.x, l.y, l.z);
        else
            ImGui::TextColored(kDim, "%d  empty", i + 1);
    }
    if (st.inGame) ImGui::TextColored(kDim, "You: %s  (%.0f, %.0f, %.0f)", st.map.c_str(), st.x, st.y, st.z);
}

int g_capture = -1;  // feature whose hotkey is being rebound

void CaptureHotkey() {
    if (g_capture < 0) return;
    for (int vk = 0x04; vk <= 0xFE; ++vk) {
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) ||
            vk == VK_LWIN || vk == VK_RWIN || vk == VK_NUMLOCK || vk == VK_CAPITAL)
            continue;
        if (!(GetAsyncKeyState(vk) & 0x8000)) continue;
        if (vk == VK_ESCAPE) {
            // cancel
        } else if (vk == VK_BACK) {
            SetHotkey(static_cast<FeatureId>(g_capture), Hotkey{});
        } else {
            Hotkey h;
            h.vk = vk;
            h.ctrl = GetAsyncKeyState(VK_CONTROL) & 0x8000;
            h.alt = GetAsyncKeyState(VK_MENU) & 0x8000;
            h.shift = GetAsyncKeyState(VK_SHIFT) & 0x8000;
            SetHotkey(static_cast<FeatureId>(g_capture), h);
        }
        g_capture = -1;
        g_capturingHotkey = false;
        return;
    }
}

void Hotkeys() {
    float s = api->UIScale();
    bool enabled = g_hotkeysEnabled.load();
    if (ImGui::Checkbox("Hotkeys on", &enabled)) {
        g_hotkeysEnabled = enabled;
        MarkDirty();
    }
    ImGui::SameLine();
    ImGui::TextColored(kDim, "Ctrl+Shift+Home toggles. Numpad keys need NumLock.");
    ImGui::TextColored(kDim, "Click a key to change it; Esc cancels, Backspace clears.");
    CaptureHotkey();
    if (ImGui::BeginTable("##hotkeys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 240 * s))) {
        ImGui::TableSetupColumn("feature", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 120 * s);
        Feature* all = AllFeatures();
        for (int i = 0; i < F_Count; ++i) {
            ImGui::TableNextRow();
            ImGui::PushID(i);
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(all[i].label);
            ImGui::TableSetColumnIndex(1);
            std::string text = g_capture == i ? "press a key..." : HotkeyText(GetHotkey(static_cast<FeatureId>(i)));
            if (ImGui::Button(text.c_str(), ImVec2(-FLT_MIN, 0))) {
                g_capture = i;
                g_capturingHotkey = true;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Restore FLiNG-style defaults")) {
        Feature* all = AllFeatures();
        for (int i = 0; i < F_Count; ++i) {
            Hotkey h;
            ParseHotkey(all[i].defaultHotkey, h);
            SetHotkey(static_cast<FeatureId>(i), h);
        }
    }
}

void Settings() {
    bool restore = g_restoreToggles.load();
    if (ImGui::Checkbox("Remember enabled cheats between sessions", &restore)) {
        g_restoreToggles = restore;
        MarkDirty();
    }
    if (ImGui::Button("Turn every cheat off")) {
        Feature* all = AllFeatures();
        for (int i = 0; i < F_Count; ++i) all[i].on = false;
        MarkDirty();
    }
    std::wstring path = api->PluginPath(self);
    size_t slash = path.find_last_of(L'\\');
    std::wstring dir = slash == std::wstring::npos ? path : path.substr(0, slash);
    char buf[512];
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, buf, sizeof(buf), nullptr, nullptr);
    ImGui::TextColored(kDim, "Settings: PBZTrainer.ini in");
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(kDim, "%s", buf);
    ImGui::PopTextWrapPos();
}

}  // namespace

void DrawMenu(void*) {
    if (!SyncImGui()) return;
    Status st = GetStatus();
    ImGui::TextColored(st.inGame ? kGood : kWait, "%s", st.message.c_str());
    if (HooksReady() < HooksTotal()) {
        ImGui::SameLine();
        ImGui::TextColored(kDim, "(hooks %d/%d)", HooksReady(), HooksTotal());
    }
    if (st.attrs && st.healthMax > 0)
        ImGui::TextColored(kDim, "Health %.0f / %.0f   Sha-Chi %.0f / %.0f", st.health, st.healthMax, st.shachi, st.shachiMax);
    if (st.dust || st.days)
        ImGui::TextColored(kDim, "Remnant Dust %lld   Days remaining %lld", static_cast<long long>(st.dustValue),
                           static_cast<long long>(st.daysValue));

    if (ImGui::CollapsingHeader("Player", ImGuiTreeNodeFlags_DefaultOpen))
        Section("##player", {F_GodMode, F_InfiniteHealth, F_InfiniteShachi, F_InfiniteEssence, F_InfiniteSpark, F_Stealth,
                             F_FastWeaponSwap});
    if (ImGui::CollapsingHeader("Combat"))
        Section("##combat", {F_OneHitBreak, F_BreakMult, F_OneHitKill, F_DamageMult, F_DefenseMult, F_ShachiConsumption,
                             F_EssenceGain});
    if (ImGui::CollapsingHeader("Resources and items")) {
        Section("##items", {F_EditDust, F_DustMult, F_EditDays, F_EditItem, F_NoMedicineUse, F_NoItemUse,
                            F_NoShopDecrease, F_IgnoreUpgradeReq, F_UnlockNightmare});
        if (!st.selectedItem.empty())
            ImGui::TextColored(kDim, "Selected item: %s%s", st.selectedItem.c_str(),
                               st.selectedAmount >= 0 ? (" (" + std::to_string(st.selectedAmount) + ")").c_str() : "");
        else
            ImGui::TextColored(kDim, "Selected item: open one in the inventory screen");
        Inventory(st);
    } else {
        g_inventoryWanted = false;
    }
    if (ImGui::CollapsingHeader("Movement and world"))
        Section("##movement", {F_GameSpeed, F_MoveSpeed, F_PlayerSpeed, F_AISpeed, F_JumpHeight, F_Gravity, F_FOV,
                               F_FlyMode, F_FlyUp, F_FlyDown});
    if (ImGui::CollapsingHeader("Teleport")) Teleport(st);
    if (ImGui::CollapsingHeader("Hotkeys")) Hotkeys();
    else if (g_capture >= 0) {
        g_capture = -1;
        g_capturingHotkey = false;
    }
    if (ImGui::CollapsingHeader("Settings")) Settings();
}

}  // namespace trainer
