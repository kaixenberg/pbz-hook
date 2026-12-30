#pragma once
#include <windows.h>

#include <string>

namespace pbz::ui {

// Any thread
void Notify(const std::string& text);  // toast at the top right for a few seconds
float Scale();                         // UI scale (display height / 1080 * user scale)
bool IsMenuOpen();
bool WantsTextInput();
void* Context();                       // ImGuiContext*, null until the renderer started
UINT ToggleKey();                      // menu key (VK code), default Insert
void Toggle();                         // opens only while a save is loaded (engine::MenuAllowed)
void CloseMenu();
void ReloadSettings();                 // PBZHook.ini was edited by hand
// Display settings: HDRMode 0 automatic, 1 SDR, 2 HDR10, 3 scRGB; HDRBrightness in nits, 0 = auto.
int HdrModeSetting();
float HdrBrightnessSetting();

// Render thread (ImGui lock held)
void OnContextCreated(void* context, UINT backBufferHeight);  // before the backends start
bool FontsNeedRebuild(UINT backBufferHeight);  // the caller then invalidates device objects
void RebuildFonts(UINT backBufferHeight);
bool WantsToDraw();
void Draw();  // between ImGui::NewFrame and ImGui::Render

}  // namespace pbz::ui
