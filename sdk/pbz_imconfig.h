#pragma once
// Dear ImGui build configuration shared by the engine and every plugin. Plugins draw into the
// engine's ImGui context, so both sides must be compiled from the same ImGui version with the
// same settings (build.sh passes -DIMGUI_USER_CONFIG for both).

// An ImGui usage error must never abort the game (the default IM_ASSERT calls assert()).
// Each module defines this function; the engine logs, plugins forward to the engine's log.
void PBZ_ImGuiAssertFailed(const char* expr, const char* file, int line);
#define IM_ASSERT(_EXPR) \
    do { \
        if (!(_EXPR)) PBZ_ImGuiAssertFailed(#_EXPR, __FILE__, __LINE__); \
    } while (0)
