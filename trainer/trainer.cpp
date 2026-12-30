// PBZ Trainer plugin entry points.
#include <windows.h>

#include <cstdarg>
#include <cstdio>

#include "imgui.h"
#include "trainer.h"

// ImGui usage errors are logged instead of aborting the game (see pbz_imconfig.h).
void PBZ_ImGuiAssertFailed(const char* expr, const char* file, int line) {
    static int count = 0;
    if (count++ < 20) trainer::Log("ImGui assertion failed: %s (%s:%d)", expr, file, line);
}

namespace trainer {

const PBZApi* api = nullptr;
PBZPlugin* self = nullptr;

void Log(const char* fmt, ...) {
    if (!api) return;
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    api->Log(self, "%s", buf);
}

namespace {

void Tick(void*) {
    CheckSettingsFile();
    PollHotkeys();
    GameTick();
    UpdateHooks();
    SaveSettingsIfDirty();
}

}  // namespace
}  // namespace trainer

extern "C" PBZ_PLUGIN_EXPORT int PBZPlugin_Load(PBZPlugin* self, const PBZApi* api) {
    if (!api || api->version < PBZ_API_VERSION || api->size < sizeof(PBZApi)) return 0;
    trainer::api = api;
    trainer::self = self;
    api->SetPluginInfo(self, "PBZ Trainer", "1.0");
    trainer::LoadSettings();
    api->OnTick(self, trainer::Tick, nullptr);
    api->OnMenu(self, "Trainer", trainer::DrawMenu, nullptr);
    trainer::StartHookSetup();
    trainer::Log("PBZ Trainer loaded (%s)", api->EngineVersion());
    return 1;
}

extern "C" PBZ_PLUGIN_EXPORT void PBZPlugin_Unload(void) {
    trainer::StopHookSetup();
    trainer::GameShutdown();
    trainer::SaveSettingsNow();
    trainer::Log("PBZ Trainer unloaded");
}
