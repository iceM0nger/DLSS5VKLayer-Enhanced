#pragma once
#include <windows.h>
#include <cstdio>
#include <cstdarg>

namespace dlssnr {

inline bool Verbose() {
    static const bool v = [] {
        char buf[8];
        return GetEnvironmentVariableA("DLSSNR_VERBOSE", buf, sizeof(buf)) > 0 && buf[0] == '1';
    }();
    return v;
}

// True under Wine (Proton), false on native Windows. Wine's ntdll exports wine_get_version.
inline bool IsWine() {
    static const bool wine = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return wine;
}

inline void Log(const char* fmt, ...) {
    // DLSSNR_LOG names the file; the Linux launcher always sets it. On native Windows nothing does, so
    // the log goes to %LOCALAPPDATA%\dlssnr\helper.log beside the layer's.
    static FILE* f = [] {
        char path[MAX_PATH];
        if (GetEnvironmentVariableA("DLSSNR_LOG", path, MAX_PATH) == 0) {
            char local[MAX_PATH];
            if (IsWine() || GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH) == 0) return (FILE*)nullptr;
            _snprintf(path, MAX_PATH, "%s\\dlssnr", local);
            CreateDirectoryA(path, nullptr);
            _snprintf(path, MAX_PATH, "%s\\dlssnr\\helper.log", local);
        }
        return fopen(path, "a");
    }();
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    _vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    char line[2200];
    _snprintf(line, sizeof(line), "[dlssnr] %s\r\n", buf);
    OutputDebugStringA(line);
    if (f) { fputs(line, f); fflush(f); }
}

}  // namespace dlssnr