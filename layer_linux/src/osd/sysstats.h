#pragma once
// The machine's load for the in-game OSD: GPU busy, power, temperature, clock and memory from NVIDIA's
// management library (loaded at run time, so the layer works without it), CPU busy from /proc/stat,
// CPU package power from the RAPL energy counter (powercap "package-0"; AMD Zen exposes it too) and
// CPU temperature from k10temp / coretemp / zenpower. Memory from /proc/meminfo; the game's own CPU
// time and resident memory from /proc/self (the layer runs inside the game's process). The GPU's and
// CPU's names are read once.
//
// Read on a thread of its own every half second: NVML calls can take milliseconds, which the game's
// present must never wait for. The present only reads the atomics. Started when the OSD is first shown,
// stopped when the device goes away. A program inside the Steam Runtime container sees the same /proc
// and /sys, and the container imports the driver's NVML.
//
// On native Windows: NVML from nvml.dll, the machine's CPU time from GetSystemTimes, memory from
// GlobalMemoryStatusEx, the game's from GetProcessMemoryInfo and GetProcessTimes, and the CPU's name from
// the registry. Windows has no plain API for the CPU's package power or temperature (both need a kernel
// driver), so those two stay unset there and the OSD leaves them out.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace dlssnr {
namespace sysstats {

struct Readings {
    std::atomic<float> gpuPct{-1}, gpuW{-1}, gpuLimitW{-1}, gpuTempC{-1}, gpuMHz{-1}, vramUsedGB{-1},
        vramTotalGB{-1}, cpuPct{-1}, cpuW{-1}, cpuTempC{-1}, ramUsedGB{-1}, ramTotalGB{-1}, gameCpuPct{-1},
        gameRamGB{-1};
    // Written once by the reader before namesReady is set, read only after it.
    char gpuName[64] = {0};
    char cpuName[64] = {0};
    std::atomic<bool> namesReady{false};
    // How long opening the sources took, for the log (written before namesReady): loading NVIDIA's
    // management library, and its init.
    float nvmlLoadMs = -1, nvmlInitMs = -1;
};

inline Readings& Now() {
    static Readings r;
    return r;
}

namespace detail {

struct NvmlUtil { unsigned int gpu, memory; };
struct NvmlMem { unsigned long long total, free, used; };

inline std::string ReadLine(const std::string& path) {
    char buf[256] = {0};
    if (FILE* f = std::fopen(path.c_str(), "r")) {
        if (!std::fgets(buf, sizeof(buf), f)) buf[0] = 0;
        std::fclose(f);
    }
    buf[std::strcspn(buf, "\n")] = 0;
    return buf;
}

struct State {
    std::thread thread;
    std::atomic<bool> run{false};
    std::mutex lock;
    // NVML
    void* dev = nullptr;
    int (*util)(void*, NvmlUtil*) = nullptr;
    int (*power)(void*, unsigned int*) = nullptr;
    int (*limit)(void*, unsigned int*) = nullptr;
    int (*temp)(void*, int, unsigned int*) = nullptr;
    int (*clock)(void*, int, unsigned int*) = nullptr;
    int (*mem)(void*, NvmlMem*) = nullptr;
    // the game process
    unsigned long long lastGameTicks = 0;
    long ticksPerSecond = 100, cpus = 1, pageBytes = 4096;
    // CPU
    std::string energyPath, tempPath;
    unsigned long long energyRange = 0, lastEnergy = 0, lastIdle = 0, lastTotal = 0;
    std::chrono::steady_clock::time_point last{};
    bool primed = false;
#ifdef _WIN32
    unsigned long long lastGameTime100ns = 0;
#endif
};

inline State& S() {
    static State s;
    return s;
}

// NVML's entry points, looked up in whichever library the platform has.
inline float MsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t).count();
}

template <typename Lookup>
inline void OpenNvml(State& s, Lookup sym) {
    auto init = reinterpret_cast<int (*)()>(sym("nvmlInit_v2"));
    auto handle = reinterpret_cast<int (*)(unsigned int, void**)>(sym("nvmlDeviceGetHandleByIndex_v2"));
    const auto t = std::chrono::steady_clock::now();
    const bool ok = init && init() == 0;
    Now().nvmlInitMs = MsSince(t);
    if (ok && handle && handle(0, &s.dev) == 0) {
        s.util = reinterpret_cast<decltype(s.util)>(sym("nvmlDeviceGetUtilizationRates"));
        s.power = reinterpret_cast<decltype(s.power)>(sym("nvmlDeviceGetPowerUsage"));
        s.limit = reinterpret_cast<decltype(s.limit)>(sym("nvmlDeviceGetEnforcedPowerLimit"));
        s.temp = reinterpret_cast<decltype(s.temp)>(sym("nvmlDeviceGetTemperature"));
        s.clock = reinterpret_cast<decltype(s.clock)>(sym("nvmlDeviceGetClockInfo"));
        s.mem = reinterpret_cast<decltype(s.mem)>(sym("nvmlDeviceGetMemoryInfo"));
        auto name = reinterpret_cast<int (*)(void*, char*, unsigned int)>(sym("nvmlDeviceGetName"));
        if (name) name(s.dev, Now().gpuName, sizeof(Now().gpuName) - 1);
    } else {
        s.dev = nullptr;
    }
}

inline void SampleNvml(State& s, Readings& r) {
    if (!s.dev) return;
    NvmlUtil u{};
    unsigned int v = 0;
    if (s.util && s.util(s.dev, &u) == 0) r.gpuPct = float(u.gpu);
    if (s.power && s.power(s.dev, &v) == 0) r.gpuW = v / 1000.0f;
    if (s.limit && s.limit(s.dev, &v) == 0) r.gpuLimitW = v / 1000.0f;
    if (s.temp && s.temp(s.dev, 0, &v) == 0) r.gpuTempC = float(v);
    if (s.clock && s.clock(s.dev, 0, &v) == 0) r.gpuMHz = float(v);
    NvmlMem m{};
    if (s.mem && s.mem(s.dev, &m) == 0) {
        r.vramUsedGB = float(double(m.used) / 1073741824.0);
        r.vramTotalGB = float(double(m.total) / 1073741824.0);
    }
}

#ifdef _WIN32

inline unsigned long long FileTime100ns(const FILETIME& t) {
    return (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

inline void OpenSources(State& s) {
    // The driver installs nvml.dll in System32; older drivers kept it under NVSMI only.
    const auto t = std::chrono::steady_clock::now();
    // DLSSNR_NVML=0: no NVML inside the game (the OSD's GPU lines then show "-").
#ifdef DLSSNR_TEST_NO_NVML
    const bool nvmlOff = true;
#else
    const char* nv = getenv("DLSSNR_NVML");
    const bool nvmlOff = nv && nv[0] == '0';
#endif
    HMODULE lib = nvmlOff ? nullptr : LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib && !nvmlOff)
        lib = LoadLibraryExW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll", nullptr,
                             LOAD_WITH_ALTERED_SEARCH_PATH);
    Now().nvmlLoadMs = MsSince(t);
    if (lib) OpenNvml(s, [lib](const char* n) { return reinterpret_cast<void*>(GetProcAddress(lib, n)); });
    // "AMD Ryzen 9 9950X3D 16-Core Processor", as Windows records the first processor.
    DWORD size = sizeof(Now().cpuName) - 1;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     "ProcessorNameString", RRF_RT_REG_SZ, nullptr, Now().cpuName, &size) != ERROR_SUCCESS)
        Now().cpuName[0] = 0;
    // Windows pads the name with trailing spaces on some CPUs.
    for (size_t n = std::strlen(Now().cpuName); n && Now().cpuName[n - 1] == ' '; --n) Now().cpuName[n - 1] = 0;
    s.cpus = std::max(1L, static_cast<long>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
    Now().namesReady.store(true, std::memory_order_release);
}

inline void Sample(State& s) {
    Readings& r = Now();
    SampleNvml(s, r);
    // The whole machine: kernel time includes idle time, as /proc/stat's total does.
    FILETIME idleT{}, kernelT{}, userT{};
    unsigned long long idle = 0, total = 0;
    if (GetSystemTimes(&idleT, &kernelT, &userT)) {
        idle = FileTime100ns(idleT);
        total = FileTime100ns(kernelT) + FileTime100ns(userT);
    }
    const auto now = std::chrono::steady_clock::now();
    if (s.primed && total > s.lastTotal && idle >= s.lastIdle)
        r.cpuPct = float(100.0 * (1.0 - double(idle - s.lastIdle) / double(total - s.lastTotal)));
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys) {
        r.ramTotalGB = float(double(ms.ullTotalPhys) / 1073741824.0);
        r.ramUsedGB = float(double(ms.ullTotalPhys - std::min(ms.ullAvailPhys, ms.ullTotalPhys)) / 1073741824.0);
    }
    // The game: its working set, and its CPU time as a share of the whole machine (all cores = 100 %).
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        r.gameRamGB = float(double(pmc.WorkingSetSize) / 1073741824.0);
    FILETIME createT{}, exitT{}, pKernelT{}, pUserT{};
    unsigned long long gameTime = 0;
    if (GetProcessTimes(GetCurrentProcess(), &createT, &exitT, &pKernelT, &pUserT))
        gameTime = FileTime100ns(pKernelT) + FileTime100ns(pUserT);
    if (s.primed && gameTime >= s.lastGameTime100ns) {
        const double dt = std::chrono::duration<double>(now - s.last).count();
        if (dt > 0.0)
            r.gameCpuPct = float(100.0 * double(gameTime - s.lastGameTime100ns) / 1e7 / dt / double(s.cpus));
    }
    s.lastGameTime100ns = gameTime;
    s.lastIdle = idle;
    s.lastTotal = total;
    s.last = now;
    s.primed = true;
}

#else

inline void OpenSources(State& s) {
    const auto t = std::chrono::steady_clock::now();
    void* lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    Now().nvmlLoadMs = MsSince(t);
    if (lib) OpenNvml(s, [lib](const char* n) { return dlsym(lib, n); });
    // "AMD Ryzen 9 9950X3D 16-Core Processor": the first CPU's model name.
    if (FILE* f = std::fopen("/proc/cpuinfo", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            if (std::strncmp(line, "model name", 10) != 0) continue;
            const char* v = std::strchr(line, ':');
            if (!v) break;
            ++v;
            while (*v == ' ' || *v == '\t') ++v;
            std::snprintf(Now().cpuName, sizeof(Now().cpuName), "%s", v);
            Now().cpuName[std::strcspn(Now().cpuName, "\n")] = 0;
            break;
        }
        std::fclose(f);
    }
    s.ticksPerSecond = std::max(1L, sysconf(_SC_CLK_TCK));
    s.cpus = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    s.pageBytes = std::max(1L, sysconf(_SC_PAGESIZE));
    Now().namesReady.store(true, std::memory_order_release);
    for (int i = 0; i < 4; ++i) {
        const std::string zone = "/sys/class/powercap/intel-rapl:" + std::to_string(i);
        if (ReadLine(zone + "/name") == "package-0" && !ReadLine(zone + "/energy_uj").empty()) {
            s.energyPath = zone + "/energy_uj";
            s.energyRange = std::strtoull(ReadLine(zone + "/max_energy_range_uj").c_str(), nullptr, 10);
            break;
        }
    }
    for (int i = 0; i < 32; ++i) {
        const std::string hw = "/sys/class/hwmon/hwmon" + std::to_string(i);
        const std::string name = ReadLine(hw + "/name");
        if ((name == "k10temp" || name == "coretemp" || name == "zenpower") && !ReadLine(hw + "/temp1_input").empty()) {
            s.tempPath = hw + "/temp1_input";
            break;
        }
    }
}

inline void Sample(State& s) {
    Readings& r = Now();
    SampleNvml(s, r);
    unsigned long long v[8] = {};
    if (FILE* f = std::fopen("/proc/stat", "r")) {
        if (std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                        &v[6], &v[7]) != 8)
            std::memset(v, 0, sizeof(v));
        std::fclose(f);
    }
    const unsigned long long idle = v[3] + v[4];
    unsigned long long total = 0;
    for (auto x : v) total += x;
    const unsigned long long energy =
        s.energyPath.empty() ? 0 : std::strtoull(ReadLine(s.energyPath).c_str(), nullptr, 10);
    const auto now = std::chrono::steady_clock::now();
    if (s.primed) {
        const double dt = std::chrono::duration<double>(now - s.last).count();
        if (total > s.lastTotal) r.cpuPct = float(100.0 * (1.0 - double(idle - s.lastIdle) / double(total - s.lastTotal)));
        if (!s.energyPath.empty() && dt > 0.0) {
            const unsigned long long d = energy >= s.lastEnergy
                                             ? energy - s.lastEnergy
                                             : (s.energyRange ? s.energyRange - s.lastEnergy + energy : 0);
            if (d) r.cpuW = float(double(d) / 1e6 / dt);
        }
    }
    // Memory: what is in use, as `free` counts it (total less available).
    if (FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        unsigned long long totalKb = 0, availKb = 0, kb = 0;
        while (std::fgets(line, sizeof(line), f)) {
            if (std::sscanf(line, "MemTotal: %llu kB", &kb) == 1) totalKb = kb;
            else if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) availKb = kb;
        }
        std::fclose(f);
        if (totalKb) {
            r.ramTotalGB = float(double(totalKb) / 1048576.0);
            r.ramUsedGB = float(double(totalKb - std::min(availKb, totalKb)) / 1048576.0);
        }
    }
    // The game: resident memory, and its CPU time as a share of the whole machine (all cores = 100 %).
    {
        unsigned long long sizePages = 0, residentPages = 0;
        if (FILE* f = std::fopen("/proc/self/statm", "r")) {
            if (std::fscanf(f, "%llu %llu", &sizePages, &residentPages) == 2)
                r.gameRamGB = float(double(residentPages) * double(s.pageBytes) / 1073741824.0);
            std::fclose(f);
        }
        unsigned long long ticks = 0;
        if (FILE* f = std::fopen("/proc/self/stat", "r")) {
            char buf[1024];
            const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
            buf[n] = 0;
            std::fclose(f);
            // Fields after the command name, which is in parentheses and may contain spaces: utime is
            // the 14th field, stime the 15th, so the 12th and 13th after the closing parenthesis.
            if (const char* p = std::strrchr(buf, ')')) {
                unsigned long long ut = 0, st = 0;
                if (std::sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2)
                    ticks = ut + st;
            }
        }
        if (s.primed && ticks >= s.lastGameTicks) {
            const double dt = std::chrono::duration<double>(now - s.last).count();
            if (dt > 0.0)
                r.gameCpuPct = float(100.0 * double(ticks - s.lastGameTicks) / double(s.ticksPerSecond) / dt /
                                     double(s.cpus));
        }
        s.lastGameTicks = ticks;
    }
    s.lastIdle = idle;
    s.lastTotal = total;
    s.lastEnergy = energy;
    s.last = now;
    s.primed = true;
    if (!s.tempPath.empty()) {
        const std::string t = ReadLine(s.tempPath);
        if (!t.empty()) r.cpuTempC = float(std::strtod(t.c_str(), nullptr) / 1000.0);
    }
}

#endif  // _WIN32

}  // namespace detail

// Starts the reader if it is not running. Cheap to call every frame.
inline void Start() {
    detail::State& s = detail::S();
    if (s.run.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(s.lock);
    if (s.run.load()) return;
    s.run.store(true);
    s.thread = std::thread([&s] {
        detail::OpenSources(s);
        while (s.run.load()) {
            detail::Sample(s);
            for (int i = 0; i < 10 && s.run.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
}

// Stops and joins it (the device is going away; the library may be unloaded after).
inline void Stop() {
    detail::State& s = detail::S();
    std::lock_guard<std::mutex> lk(s.lock);
    if (!s.run.load()) return;
    s.run.store(false);
    if (s.thread.joinable()) s.thread.join();
}

}  // namespace sysstats
}  // namespace dlssnr
