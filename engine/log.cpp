#include "log.h"

#include <cstdio>
#include <mutex>
#include <string>

namespace pbz {
namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;

void WriteLine(const char* prefix, const char* fmt, va_list args) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_file) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_file, "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            GetCurrentThreadId());
    if (prefix) fprintf(g_file, "[%s] ", prefix);
    vfprintf(g_file, fmt, args);
    fputc('\n', g_file);
    fflush(g_file);
}
}  // namespace

void LogInit(const wchar_t* directory) {
    std::wstring dir(directory);
    std::wstring path = dir + L"PBZHook.log", prev = dir + L"PBZHook.prev.log";
    // Keep the previous session's log: after a crash or freeze the game is usually restarted
    // right away, which would otherwise overwrite the evidence.
    MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_file = _wfopen(path.c_str(), L"w");
}

void Log(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLine(nullptr, fmt, args);
    va_end(args);
}

void LogV(const char* prefix, const char* fmt, va_list args) { WriteLine(prefix, fmt, args); }

}  // namespace pbz
