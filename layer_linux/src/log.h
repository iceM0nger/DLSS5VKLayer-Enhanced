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
#include <sys/stat.h>
#include <unistd.h>

namespace dlssnr {

// Where the layer writes. DLSSNR_LOG wins; otherwise ~/.local/state/dlssnr/layer.log, so the log can be
// read even when the program's own output goes nowhere -- a game inside the Steam Runtime container
// (umu, Proton, pressure-vessel) shares the home folder but not a terminal. Many programs can load the
// layer at once, so it is appended to, each line says which process wrote it, and a file past 8 MB is
// moved to layer.log.old when a process opens it.
inline FILE* OpenLayerLog() {
    const char* p = getenv("DLSSNR_LOG");
    if (p && *p) {
        FILE* f = fopen(p, "a");
        return f ? f : stderr;
    }
    const char* home = getenv("HOME");
    if (!home || !*home) return stderr;
    const char* state = getenv("XDG_STATE_HOME");
    std::string dir = (state && *state) ? std::string(state) : std::string(home) + "/.local/state";
    mkdir((std::string(home) + "/.local").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    dir += "/dlssnr";
    mkdir(dir.c_str(), 0755);
    const std::string path = dir + "/layer.log";
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 8 * 1024 * 1024)
        rename(path.c_str(), (path + ".old").c_str());
    FILE* f = fopen(path.c_str(), "a");
    return f ? f : stderr;
}

// "12345 chiaki" -- which process a line came from.
inline const char* ProcessTag() {
    static const std::string tag = [] {
        char comm[64] = {0};
        if (FILE* c = fopen("/proc/self/comm", "r")) {
            if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = 0;
            fclose(c);
        }
        return std::to_string(getpid()) + " " + (comm[0] ? comm : "?");
    }();
    return tag.c_str();
}

// One line to the log (and to stderr as before, unless the log is stderr). The caller holds the lock.
inline void WriteLogLine(FILE* f, const char* text) {
    char when[16] = "";
    const time_t now = time(nullptr);
    struct tm tmv{};
    if (localtime_r(&now, &tmv)) strftime(when, sizeof(when), "%H:%M:%S", &tmv);
    fprintf(f, "%s [dlssnr-layer %s] %s\n", when, ProcessTag(), text);
    fflush(f);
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
