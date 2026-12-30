#include "paths.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace pbz {
namespace {
std::wstring g_gameDir, g_hookDir, g_pluginDir;

std::wstring IniPath() { return g_hookDir + L"PBZHook.ini"; }

// Last write time of PBZHook.ini that we know about (written by us or already reloaded).
std::mutex g_iniMutex;
FILETIME g_iniStamp{};

FILETIME IniWriteTime() {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(IniPath().c_str(), GetFileExInfoStandard, &a)) return FILETIME{};
    return a.ftLastWriteTime;
}

void NoteOwnWrite() {
    FILETIME t = IniWriteTime();
    std::lock_guard<std::mutex> lock(g_iniMutex);
    g_iniStamp = t;
}
}  // namespace

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void InitPaths(HMODULE self) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p(path);
    size_t slash = p.find_last_of(L'\\');
    g_gameDir = slash == std::wstring::npos ? L".\\" : p.substr(0, slash + 1);
    g_hookDir = g_gameDir + L"PBZHook\\";
    g_pluginDir = g_hookDir + L"plugins\\";
    CreateDirectoryW(g_hookDir.c_str(), nullptr);
    CreateDirectoryW(g_pluginDir.c_str(), nullptr);
    NoteOwnWrite();  // the settings read at startup are current
}

const std::wstring& GameDir() { return g_gameDir; }
const std::wstring& HookDir() { return g_hookDir; }
const std::wstring& PluginDir() { return g_pluginDir; }

int ConfigInt(const char* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(L"PBZHook", Widen(key).c_str(), def, IniPath().c_str()));
}

float ConfigFloat(const char* key, float def) {
    wchar_t buf[64]{};
    GetPrivateProfileStringW(L"PBZHook", Widen(key).c_str(), L"", buf, 64, IniPath().c_str());
    if (!buf[0]) return def;
    wchar_t* end = nullptr;
    float v = wcstof(buf, &end);
    return end == buf ? def : v;
}

void SetConfigInt(const char* key, int value) {
    WritePrivateProfileStringW(L"PBZHook", Widen(key).c_str(), std::to_wstring(value).c_str(), IniPath().c_str());
    NoteOwnWrite();
}

void SetConfigFloat(const char* key, float value) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.3f", value);
    WritePrivateProfileStringW(L"PBZHook", Widen(key).c_str(), buf, IniPath().c_str());
    NoteOwnWrite();
}

bool ConfigChangedOnDisk() {
    FILETIME t = IniWriteTime();
    std::lock_guard<std::mutex> lock(g_iniMutex);
    if (CompareFileTime(&t, &g_iniStamp) == 0) return false;
    g_iniStamp = t;
    return true;
}

}  // namespace pbz
