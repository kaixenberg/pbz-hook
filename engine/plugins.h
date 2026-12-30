#pragma once
#include <string>
#include <vector>

namespace pbz::plugins {

void LoadAll();          // engine thread
void UnloadAll();        // engine thread
void Tick();             // engine thread, ~100 Hz: plugin tick callbacks
void CheckForChanges();  // engine thread, ~1 Hz: load new/changed plugin files, unload removed ones
void RequestReloadAll(); // any thread: reload every plugin on the engine thread

// Render thread, inside the menu's tab bar / the overlay frame (ImGui lock held).
void DrawMenuTabs();
void DrawOverlays();
bool HasOverlays();

struct Status {
    std::string file, name, version, state;
};
std::vector<Status> List();

}  // namespace pbz::plugins
