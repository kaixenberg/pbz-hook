#include "ui.h"

#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>

#include "dx12_hook.h"
#include "engine.h"
#include "imgui.h"
#include "log.h"
#include "paths.h"
#include "plugins.h"
#include "ue.h"

// ImGui usage errors are logged instead of aborting the game (see pbz_imconfig.h).
void PBZ_ImGuiAssertFailed(const char* expr, const char* file, int line) {
    static std::atomic<int> count{0};
    if (count.fetch_add(1) < 20) pbz::Log("ImGui assertion failed: %s (%s:%d)", expr, file, line);
}

namespace pbz::ui {
namespace {

std::atomic<bool> g_open{false};
std::atomic<bool> g_wantsText{false};
std::atomic<void*> g_context{nullptr};
std::atomic<float> g_scale{1.0f};
std::atomic<float> g_userScale{1.0f};
std::atomic<UINT> g_toggleKey{VK_INSERT};
std::atomic<int> g_hdrMode{0};            // 0 automatic, 1 SDR, 2 HDR10, 3 scRGB
std::atomic<float> g_hdrBrightness{0};    // overlay white in HDR, nits; 0 = automatic
std::atomic<bool> g_forceLayout{false};   // put the menu back at its saved corner offset
float g_fontSize = 0;
ImFont* g_fontBold = nullptr;

struct Toast {
    std::string text;
    ULONGLONG until;
};
std::mutex g_toastMutex;
std::deque<Toast> g_toasts;

// Where the menu sits: distance from the top-right corner of the screen, in 1080p pixels.
std::atomic<float> g_anchorRight{24}, g_anchorTop{24};
std::atomic<bool> g_settingsLoaded{false};

constexpr float kMenuWidth = 470;  // in 1080p pixels, like a GTA trainer's fixed-width list

const ImVec4 kAccent(0.62f, 0.09f, 0.13f, 1.0f);
const ImVec4 kGold(0.96f, 0.80f, 0.42f, 1.0f);
const ImVec4 kDim(0.56f, 0.56f, 0.60f, 1.0f);
const ImVec4 kGood(0.45f, 0.85f, 0.45f, 1.0f);

// Any thread: every setting is an atomic.
void ReadSettings() {
    g_userScale = std::fmin(2.0f, std::fmax(0.6f, ConfigFloat("UIScale", 1.0f)));
    g_anchorRight = std::fmax(0.0f, ConfigFloat("MenuRight", 24.0f));
    g_anchorTop = std::fmax(0.0f, ConfigFloat("MenuTop", 24.0f));
    UINT key = static_cast<UINT>(ConfigInt("MenuKey", VK_INSERT));
    g_toggleKey = key > 0 && key < 256 ? key : VK_INSERT;
    int mode = ConfigInt("HDRMode", 0);
    g_hdrMode = mode >= 0 && mode <= 3 ? mode : 0;
    float nits = ConfigFloat("HDRBrightness", 0.0f);
    g_hdrBrightness = nits > 0 ? std::fmin(1000.0f, std::fmax(80.0f, nits)) : 0.0f;
}

void LoadSettings() {
    if (g_settingsLoaded.exchange(true)) return;
    ReadSettings();
}

void SetUserScale(float scale) {
    scale = std::fmin(2.0f, std::fmax(0.6f, scale));
    g_userScale = scale;
    SetConfigFloat("UIScale", scale);
}

void SaveAnchors() {
    SetConfigFloat("MenuRight", g_anchorRight.load());
    SetConfigFloat("MenuTop", g_anchorTop.load());
}

float ScaleFor(UINT height) {
    float base = height >= 720 ? static_cast<float>(height) / 1080.0f : 0.67f;
    return std::fmax(0.6f, base * g_userScale.load());
}

void ApplyStyle(float s) {
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 4;
    st.ChildRounding = 3;
    st.FrameRounding = 3;
    st.GrabRounding = 3;
    st.TabRounding = 3;
    st.PopupRounding = 3;
    st.ScrollbarRounding = 3;
    st.WindowBorderSize = 1;
    st.FrameBorderSize = 0;
    st.WindowPadding = ImVec2(10, 10);
    st.FramePadding = ImVec2(6, 3);
    st.ItemSpacing = ImVec2(8, 5);
    st.ItemInnerSpacing = ImVec2(6, 4);
    st.ScrollbarSize = 12;
    st.GrabMinSize = 10;
    st.SeparatorTextBorderSize = 2;
    st.SeparatorTextPadding = ImVec2(4, 2);
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.93f, 0.93f, 1.00f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.45f, 0.45f, 0.48f, 1.00f);
    c[ImGuiCol_WindowBg] = ImVec4(0.05f, 0.05f, 0.06f, 0.94f);
    c[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.07f, 0.08f, 0.97f);
    c[ImGuiCol_Border] = ImVec4(0.45f, 0.12f, 0.15f, 0.60f);
    c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.16f, 1.00f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.24f, 0.11f, 0.13f, 1.00f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.32f, 0.11f, 0.14f, 1.00f);
    c[ImGuiCol_CheckMark] = ImVec4(0.98f, 0.36f, 0.40f, 1.00f);
    c[ImGuiCol_SliderGrab] = ImVec4(0.80f, 0.20f, 0.25f, 1.00f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.96f, 0.32f, 0.36f, 1.00f);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.20f, 0.23f, 1.00f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.55f, 0.12f, 0.16f, 1.00f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.70f, 0.14f, 0.19f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.20f, 0.08f, 0.10f, 1.00f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.45f, 0.10f, 0.14f, 1.00f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.60f, 0.12f, 0.17f, 1.00f);
    c[ImGuiCol_Separator] = ImVec4(0.40f, 0.13f, 0.16f, 0.80f);
    c[ImGuiCol_Tab] = ImVec4(0.13f, 0.13f, 0.15f, 1.00f);
    c[ImGuiCol_TabHovered] = ImVec4(0.55f, 0.12f, 0.16f, 1.00f);
    c[ImGuiCol_TabSelected] = ImVec4(0.45f, 0.09f, 0.13f, 1.00f);
    c[ImGuiCol_TabSelectedOverline] = kGold;
    c[ImGuiCol_NavCursor] = kGold;
    st.ScaleAllSizes(s);
}

std::wstring FontPath(const wchar_t* file) {
    wchar_t dir[MAX_PATH]{};
    GetWindowsDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\Fonts\\" + file;
}

ImFont* AddFont(const wchar_t* file, float size) {
    std::wstring path = FontPath(file);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    return ImGui::GetIO().Fonts->AddFontFromFileTTF(Narrow(path).c_str(), size, &cfg);
}

float FontSizeFor(UINT height) { return std::round(17.0f * ScaleFor(height)); }

void DrawToasts(float s) {
    std::deque<Toast> toasts;
    ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_toastMutex);
        while (!g_toasts.empty() && g_toasts.front().until <= now) g_toasts.pop_front();
        toasts = g_toasts;
    }
    if (toasts.empty()) return;
    ImGuiIO& io = ImGui::GetIO();
    // Top right; with the menu open they sit just left of it.
    float right = io.DisplaySize.x - g_anchorRight * s;
    if (g_open) right -= kMenuWidth * s + 12 * s;
    float y = g_anchorTop * s;
    int i = 0;
    for (const Toast& t : toasts) {
        float remaining = static_cast<float>(t.until - now) / 1000.0f;
        float alpha = std::fmin(1.0f, remaining / 0.4f);
        ImGui::SetNextWindowPos(ImVec2(right, y), ImGuiCond_Always, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.88f * alpha);
        char id[32];
        snprintf(id, sizeof(id), "##toast%d", i++);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
        ImGui::Begin(id, nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
        ImVec2 p = ImGui::GetWindowPos();
        ImVec2 sz = ImGui::GetWindowSize();
        ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + 4 * s, p.y + sz.y), ImGui::GetColorU32(kAccent));
        ImGui::TextUnformatted(t.text.c_str());
        y += ImGui::GetWindowHeight() + 6 * s;
        ImGui::End();
        ImGui::PopStyleVar();
    }
}

void DrawHeader(float s, bool& close) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    float h = 40 * s;
    ImU32 left = ImGui::GetColorU32(kAccent);
    ImU32 rightCol = ImGui::GetColorU32(ImVec4(0.22f, 0.03f, 0.06f, 1.0f));
    dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), left, rightCol, rightCol, left);
    dl->AddRectFilled(ImVec2(p.x, p.y + h - 2 * s), ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(kGold));
    ImFont* bold = g_fontBold ? g_fontBold : ImGui::GetFont();
    float titleSize = bold->FontSize * 1.1f;
    dl->AddText(bold, titleSize, ImVec2(p.x + 10 * s, p.y + (h - titleSize) * 0.5f - 1 * s), ImGui::GetColorU32(kGold),
                "PBZ HOOK");
    const char* sub = "Phantom Blade Zero";
    ImVec2 subSize = ImGui::CalcTextSize(sub);
    float closeSize = 22 * s;
    dl->AddText(ImVec2(p.x + w - subSize.x - closeSize - 14 * s, p.y + (h - subSize.y) * 0.5f - 1 * s),
                ImGui::GetColorU32(ImVec4(1, 1, 1, 0.75f)), sub);
    // Close button (the menu key works too).
    ImVec2 cmin(p.x + w - closeSize - 6 * s, p.y + (h - closeSize) * 0.5f - 1 * s);
    ImGui::SetCursorScreenPos(cmin);
    if (ImGui::InvisibleButton("##close", ImVec2(closeSize, closeSize))) close = true;
    bool hovered = ImGui::IsItemHovered();
    if (hovered) dl->AddRectFilled(cmin, ImVec2(cmin.x + closeSize, cmin.y + closeSize), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.15f)), 3 * s);
    float pad = 6 * s;
    ImU32 xc = ImGui::GetColorU32(ImVec4(1, 1, 1, hovered ? 1.0f : 0.8f));
    dl->AddLine(ImVec2(cmin.x + pad, cmin.y + pad), ImVec2(cmin.x + closeSize - pad, cmin.y + closeSize - pad), xc, 2 * s);
    dl->AddLine(ImVec2(cmin.x + closeSize - pad, cmin.y + pad), ImVec2(cmin.x + pad, cmin.y + closeSize - pad), xc, 2 * s);
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(w, h));  // not interactive: dragging the banner moves the menu
}

const char* KeyName(UINT vk) {
    static char buf[64];
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG lparam = static_cast<LONG>(scan << 16);
    if (vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT)
        lparam |= 1 << 24;  // extended keys, else they read as numpad keys
    if (!GetKeyNameTextA(lparam, buf, sizeof(buf))) snprintf(buf, sizeof(buf), "key 0x%02X", vk);
    return buf;
}

void DrawEngineTab(float s) {
    ImGui::SeparatorText("Plugins");
    std::vector<plugins::Status> list = plugins::List();
    if (list.empty()) ImGui::TextColored(kDim, "No plugins in PBZHook\\plugins");
    if (ImGui::BeginTable("##plugins", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        for (const plugins::Status& p : list) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(p.name.empty() ? p.file.c_str() : p.name.c_str());
            if (!p.version.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(kDim, "%s", p.version.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::TextColored(p.state == "running" ? kGood : kGold, "%s", p.state.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", p.file.c_str());
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Reload plugins")) plugins::RequestReloadAll();
    ImGui::SameLine();
    ImGui::TextColored(kDim, "(also automatic when a file changes)");

    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::SeparatorText("Menu");
    // The size is applied when the slider is let go: resizing the menu while dragging moved the
    // slider under the mouse, so the value ran away from it.
    static int s_sizePercent = 100;
    static bool s_sizeDragging = false;
    if (!s_sizeDragging) s_sizePercent = static_cast<int>(std::lround(g_userScale.load() * 100));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Size");
    ImGui::SameLine();
    float resetWidth = ImGui::CalcTextSize("100%").x + style.FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - resetWidth - style.ItemSpacing.x);
    ImGui::SliderInt("##size", &s_sizePercent, 60, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp);
    s_sizeDragging = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit()) SetUserScale(s_sizePercent / 100.0f);
    if (!s_sizeDragging && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Applied when you let go. Ctrl+click to type a value.");
    ImGui::SameLine();
    if (ImGui::Button("100%")) SetUserScale(1.0f);
    if (ImGui::Button("Reset menu position")) {
        g_anchorRight = 24;
        g_anchorTop = 24;
        SaveAnchors();
        ImGui::SetWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - (kMenuWidth + 24) * s, 24 * s));
    }
    ImGui::TextColored(kDim, "Menu key: %s (MenuKey in PBZHook.ini, a virtual-key code)", KeyName(g_toggleKey.load()));

    ImGui::SeparatorText("Display");
    DisplayStatus d = GetDisplayStatus();
    if (d.width) {
        ImGui::Text("Game picture: %ux%u, %s", d.width, d.height, OutputModeName(d.mode));
        ImGui::TextColored(kDim, "(from %s)", d.reason);
    } else {
        ImGui::TextColored(kDim, "Game picture: not seen yet");
    }
    static const char* const kModes[] = {"Automatic", "SDR", "HDR10", "scRGB (16-bit HDR)"};
    int mode = g_hdrMode.load();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Colour");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##colour", &mode, kModes, 4)) {
        g_hdrMode = mode;
        SetConfigInt("HDRMode", mode);
    }
    if (d.mode != OutputMode::Sdr) {
        // Brightness doesn't move anything, so it applies while dragging.
        static int s_nits = 200;
        static bool s_nitsDragging = false;
        if (!s_nitsDragging) s_nits = static_cast<int>(std::lround(d.paperWhite));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("HDR brightness");
        ImGui::SameLine();
        float autoWidth = ImGui::CalcTextSize("Auto").x + style.FramePadding.x * 2;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - autoWidth - style.ItemSpacing.x);
        if (ImGui::SliderInt("##nits", &s_nits, 80, 500, "%d nits", ImGuiSliderFlags_AlwaysClamp))
            g_hdrBrightness = static_cast<float>(s_nits);
        s_nitsDragging = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit()) SetConfigFloat("HDRBrightness", static_cast<float>(s_nits));
        ImGui::SameLine();
        if (ImGui::Button("Auto")) {
            g_hdrBrightness = 0.0f;
            SetConfigFloat("HDRBrightness", 0.0f);
        }
        if (g_hdrBrightness.load() <= 0) {
            if (d.windowsSdrWhite > 0)
                ImGui::TextColored(kDim, "Auto = Windows' SDR content brightness (%.0f nits)", d.windowsSdrWhite);
            else
                ImGui::TextColored(kDim, "Auto = %.0f nits", d.paperWhite);
        }
    }

    ImGui::SeparatorText("Engine");
    ImGui::TextColored(ue::IsReady() ? kGood : kGold, "Unreal reflection: %s", ue::IsReady() ? "ready" : "starting");
    if (ue::IsReady())
        ImGui::TextColored(ue::CanCallFunctions() ? kGood : kGold, "Game function calls: %s",
                           ue::CanCallFunctions() ? "available" : "unavailable");
    if (ImGui::Button("Dump SDK")) engine::RequestDump();
    ImGui::SameLine();
    std::string dump = engine::DumpStatus();
    ImGui::TextColored(kDim, "%s", dump.empty() ? "classes and offsets -> PBZHook\\dump" : dump.c_str());
    ImGui::TextColored(kDim, "Log: PBZHook\\PBZHook.log");
}

void DrawMenu(float s) {
    ImGuiIO& io = ImGui::GetIO();
    float width = kMenuWidth * s;
    float maxHeight = std::fmax(200 * s, io.DisplaySize.y - 2 * g_anchorTop * s);
    // After a resolution or scale change, put the menu back at its saved corner offset
    // instead of treating the shifted position as a user move.
    static ImVec2 lastDisplay(0, 0);
    static float lastScale = 0;
    bool layoutChanged = io.DisplaySize.x != lastDisplay.x || io.DisplaySize.y != lastDisplay.y || s != lastScale;
    layoutChanged |= g_forceLayout.exchange(false);
    lastDisplay = io.DisplaySize;
    lastScale = s;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - g_anchorRight * s, g_anchorTop * s),
                            layoutChanged ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(1, 0));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, maxHeight));
    bool close = false;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##PBZHookMenu", nullptr, flags)) {
        DrawHeader(s, close);
        if (ImGui::BeginTabBar("##tabs")) {
            plugins::DrawMenuTabs();
            if (ImGui::BeginTabItem("PBZ Hook")) {
                DrawEngineTab(s);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::Separator();
        ImGui::TextColored(kDim, "%s: show / hide", KeyName(g_toggleKey.load()));
        // Remember where the user dragged the menu (as a distance from the top-right corner).
        ImVec2 pos = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        float right = (io.DisplaySize.x - (pos.x + size.x)) / s, top = pos.y / s;
        if (!layoutChanged && !ImGui::IsWindowAppearing() && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
            (std::fabs(right - g_anchorRight) > 1.0f || std::fabs(top - g_anchorTop) > 1.0f)) {
            g_anchorRight = std::fmax(0.0f, right);
            g_anchorTop = std::fmax(0.0f, top);
            SaveAnchors();
        }
    }
    ImGui::End();
    if (close) g_open = false;
}

}  // namespace

void Notify(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_toastMutex);
    ULONGLONG until = GetTickCount64() + 2600;
    if (!g_toasts.empty() && g_toasts.back().text == text) {  // repeated message: show it longer
        g_toasts.back().until = until;
        return;
    }
    if (g_toasts.size() >= 6) g_toasts.pop_front();
    g_toasts.push_back({text, until});
}

float Scale() { return g_scale.load(); }
int HdrModeSetting() { return g_hdrMode.load(); }
float HdrBrightnessSetting() { return g_hdrBrightness.load(); }

void ReloadSettings() {
    ReadSettings();
    g_settingsLoaded = true;
    g_forceLayout = true;
    Notify("PBZHook.ini reloaded");
}

bool IsMenuOpen() { return g_open.load(); }
bool WantsTextInput() { return g_open.load() && g_wantsText.load(); }
void* Context() { return g_context.load(); }
UINT ToggleKey() {
    LoadSettings();
    return g_toggleKey.load();
}
void Toggle() {
    if (g_open.exchange(false)) return;
    if (!engine::MenuAllowed()) {
        Notify(engine::MenuBlockedReason());
        return;
    }
    g_open = true;
}

void CloseMenu() { g_open = false; }

void OnContextCreated(void* context, UINT backBufferHeight) {
    LoadSettings();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the menu position is kept in PBZHook.ini instead
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NavEnableKeyboard;
    RebuildFonts(backBufferHeight);
    g_context = context;
    std::string key = KeyName(g_toggleKey.load());
    Notify("PBZ Hook loaded - " + key + " opens the menu once a save is loaded");
}

bool FontsNeedRebuild(UINT backBufferHeight) { return FontSizeFor(backBufferHeight) != g_fontSize; }

void RebuildFonts(UINT backBufferHeight) {
    float s = ScaleFor(backBufferHeight);
    float size = FontSizeFor(backBufferHeight);
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    ImFont* regular = AddFont(L"segoeui.ttf", size);
    if (!regular) {
        ImFontConfig cfg;
        cfg.SizePixels = std::round(13.0f * s);
        regular = io.Fonts->AddFontDefault(&cfg);
    }
    g_fontBold = AddFont(L"segoeuib.ttf", size);
    io.FontDefault = regular;
    io.FontGlobalScale = 1.0f;
    ApplyStyle(s);
    g_fontSize = size;
    g_scale = s;
}

bool WantsToDraw() {
    if (g_open.load() || plugins::HasOverlays()) return true;
    std::lock_guard<std::mutex> lock(g_toastMutex);
    return !g_toasts.empty();
}

void Draw() {
    float s = g_scale.load();
    ImGuiIO& io = ImGui::GetIO();
    if (g_open.load() && !engine::MenuAllowed()) g_open = false;  // left the game (quit, loading)
    if (g_open.load()) DrawMenu(s);
    g_wantsText = io.WantTextInput;
    DrawToasts(s);
    plugins::DrawOverlays();
}

}  // namespace pbz::ui
