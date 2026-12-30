#pragma once
#include "overlay_composite.h"

namespace pbz {

// Blocks until the game has created its window and loaded DirectX 12 (or times out).
bool WaitForGameRenderer();

// Hooks IDXGISwapChain::Present/ResizeBuffers and ID3D12CommandQueue::ExecuteCommandLists,
// then draws the ImGui overlay on top of every presented frame.
bool InstallDx12Hooks();
void LogHookStats();

// What the overlay knows about the game's output, for the menu.
struct DisplayStatus {
    unsigned width = 0, height = 0;  // back buffer
    int format = 0;                  // DXGI_FORMAT of the back buffer
    OutputMode mode = OutputMode::Sdr;
    const char* reason = "";         // why that mode was chosen (static text)
    float paperWhite = 0;            // overlay white in nits, when HDR
    float windowsSdrWhite = 0;       // Windows' SDR content brightness on that screen, 0 if unknown
    bool screenHdr = false;          // the screen is in HDR mode
};
DisplayStatus GetDisplayStatus();

// The game's own HDR setting (GameUserSettings.bUseHDRDisplayOutput): -1 unknown, 0 off, 1 on.
// Only used when the game chose its colour space before the hooks were installed.
void SetGameHdrSetting(int value);

// Saves the next presented frame (with the overlay) to PBZHook\captures\ as raw pixels plus a
// .txt description; tools\capture_to_png.py turns it into a PNG.
void RequestCapture();

}  // namespace pbz
