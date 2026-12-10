#pragma once
// One log sink for the whole layer.
//
// Split out of layer.cpp because the composition needs it too, and fixed while moving: the previous
// implementation allocated a fresh std::mutex on every single line and leaked it, which at present
// rates is a leak per frame.
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#include "../../common/platform.h"

namespace dlssnr {

// Where the layer writes. DLSSNR_LOG wins; otherwise ~/.local/state/dlssnr/layer.log (Windows:
// %LOCALAPPDATA%\dlssnr\layer.log), so the log can be
// read even when the program's own output goes nowhere -- a game inside the Steam Runtime container
// (umu, Proton, pressure-vessel) shares the home folder but not a terminal. Many programs can load the
// layer at once, so it is appended to, each line says which process wrote it, and a file past 8 MB is
// moved to layer.log.old when a process opens it.
inline FILE* OpenLayerLog() {
    const char* p = getenv("DLSSNR_LOG");
    if (p && *p) {
        FILE* f = plat::OpenFile(p, "a");
        return f ? f : stderr;
    }
    const std::string dir = plat::StateDir();
    if (dir.empty()) return stderr;
    plat::MakeDirs(dir, 0755);
#ifdef _WIN32
    const std::string path = dir + "\\layer.log";
#else
    const std::string path = dir + "/layer.log";
#endif
    if (plat::FileSize(path) > 8 * 1024 * 1024) plat::RenameFile(path, path + ".old");
    FILE* f = plat::OpenFile(path, "a");
    return f ? f : stderr;
}

// FG.log beside layer.log: a copy of every frame generation line ("[mfg] ..."), so FG can be read on its
// own. The helper (core/logging.h) appends its "[mfg]" lines to the same file. Moved to FG.log.old past
// 8 MB, like layer.log. With DLSSNR_LOG set, FG.log goes in that file's folder.
inline FILE* OpenFgLog() {
    std::string dir;
    const char* p = getenv("DLSSNR_LOG");
    if (p && *p) {
        const std::string lp(p);
        const size_t slash = lp.find_last_of("/\\");
        dir = slash == std::string::npos ? std::string(".") : lp.substr(0, slash);
    } else {
        dir = plat::StateDir();
        if (dir.empty()) return nullptr;
        plat::MakeDirs(dir, 0755);
    }
#ifdef _WIN32
    const std::string path = dir + "\\FG.log";
#else
    const std::string path = dir + "/FG.log";
#endif
    if (plat::FileSize(path) > 8 * 1024 * 1024) plat::RenameFile(path, path + ".old");
    return plat::OpenFile(path, "a");
}

inline FILE* FgLogSink() {
    static FILE* f = OpenFgLog();
    return f;
}

// "12345 chiaki" -- which process a line came from.
inline const char* ProcessTag() {
    static const std::string tag = [] {
        const std::string name = plat::ProcessShortName();
        return std::to_string(plat::ProcessId()) + " " + (name.empty() ? std::string("?") : name);
    }();
    return tag.c_str();
}

// One line to the log (and to stderr as before, unless the log is stderr). The caller holds the lock.
inline void WriteLogLine(FILE* f, const char* text) {
    char when[16] = "";
    const time_t now = time(nullptr);
    struct tm tmv{};
    if (plat::LocalTime(now, &tmv)) strftime(when, sizeof(when), "%H:%M:%S", &tmv);
    fprintf(f, "%s [dlssnr-layer %s] %s\n", when, ProcessTag(), text);
    fflush(f);
    if (strncmp(text, "[mfg]", 5) == 0) {
        if (FILE* fg = FgLogSink()) {
            fprintf(fg, "%s [layer %s] %s\n", when, ProcessTag(), text);
            fflush(fg);
        }
    }
    if (f != stderr) {
        fprintf(stderr, "[dlssnr-layer] %s\n", text);
        fflush(stderr);
    }
}

inline std::mutex& LogMutex() {
    static std::mutex m;
    return m;
}

inline FILE* LogSink() {
    static FILE* f = OpenLayerLog();
    return f ? f : stderr;
}

// True while a copy of the layer that the auto-inject manifest loaded is awake (see layer.cpp). Such a
// copy sits in every Vulkan program on an NVIDIA card, so while it sleeps it writes nothing.
inline std::atomic<bool>& InjectedAwake() {
    static std::atomic<bool> awake{false};
    return awake;
}

inline bool LayerRequested() {
    static const bool enabled = [] {
        const char* mixed = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        const char* legacy = getenv("DLSSNR_ENABLE");
        return (mixed && mixed[0] == '1') || (upper && upper[0] == '1') ||
               (legacy && legacy[0] == '1');
    }();
    return enabled || InjectedAwake().load(std::memory_order_relaxed);
}

inline void Log(const char* fmt, ...) {
    if (!LayerRequested()) return;
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lk(LogMutex());
    WriteLogLine(LogSink(), buf);
}

// One line whatever the state: only for the auto-injected copy's single "loaded, asleep" line, so a
// program the layer is in can always be told from one it never reached.
inline void LogAlways(const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lk(LogMutex());
    WriteLogLine(LogSink(), buf);
}

inline bool Verbose() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_VERBOSE");
        return p && p[0] == '1';
    }();
    return v;
}

inline bool TimeEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_TIME");
        return p && p[0] == '1';
    }();
    return v;
}

inline int TimeInterval() {
    static const int v = [] {
        const char* p = getenv("DLSSNR_TIME_EVERY");
        return p && *p ? atoi(p) : 30;
    }();
    return v > 0 ? v : 30;
}

inline double NowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace dlssnr
