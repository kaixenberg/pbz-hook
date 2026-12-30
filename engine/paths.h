#pragma once
#include <windows.h>

#include <string>

namespace pbz {

void InitPaths(HMODULE self);
const std::wstring& GameDir();    // folder holding version.dll (and PBZ.exe), trailing '\'
const std::wstring& HookDir();    // <game>\PBZHook\ : engine settings, log, caches
const std::wstring& PluginDir();  // <game>\PBZHook\plugins\ : plugin DLLs and their settings

// Engine settings: [PBZHook] section of PBZHook\PBZHook.ini.
int ConfigInt(const char* key, int def);
float ConfigFloat(const char* key, float def);
void SetConfigInt(const char* key, int value);
void SetConfigFloat(const char* key, float value);
// True once after PBZHook.ini was changed by something other than SetConfig* (an editor).
bool ConfigChangedOnDisk();

std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& s);

}  // namespace pbz
