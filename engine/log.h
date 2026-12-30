#pragma once
#include <windows.h>

#include <cstdarg>

namespace pbz {

// PBZHook\PBZHook.log next to version.dll; the previous session is kept as PBZHook.prev.log.
void LogInit(const wchar_t* directory);
void Log(const char* fmt, ...);
void LogV(const char* prefix, const char* fmt, va_list args);  // "[prefix] message"

}  // namespace pbz
