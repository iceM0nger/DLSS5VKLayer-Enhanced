#pragma once
// The few things the layer needs from the operating system, for Linux and native Windows.
//
// Linux keeps exactly what the layer did before this file existed (the shared file under /tmp, mmap,
// /proc for the process name, AT_RANDOM for the image id). Windows gets the same answers from Win32:
// a file in %LOCALAPPDATA%\dlssnr mapped with CreateFileMapping, the module and executable names from
// GetModuleFileName. The helper under Wine is a Windows program too, but it opens the shared file its
// own way (helper/main.cpp) and does not use this.
//
// Paths are UTF-8 std::strings on both sides; on Windows they are converted to UTF-16 at the API.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dlfcn.h>
#include <dirent.h>
#endif

namespace dlssnr {
namespace plat {

#ifdef _WIN32
inline std::wstring Wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}

inline std::string Narrow(const wchar_t* w) {
    if (!w || !*w) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 1 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}
#endif

// Both separators on Windows, '/' elsewhere.
inline bool IsSep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

inline size_t LastSep(const std::string& p) {
    for (size_t i = p.size(); i-- > 0;)
        if (IsSep(p[i])) return i;
    return std::string::npos;
}

// mkdir -p. Ignores failures; the caller finds out when it opens the file.
inline void MakeDirs(const std::string& path, unsigned mode = 0700) {
#ifdef _WIN32
    (void) mode;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && !IsSep(path[i])) continue;
        const std::string part = path.substr(0, i);
        // "C:" alone is a drive, not a folder to make.
        if (part.size() == 2 && part[1] == ':') continue;
        CreateDirectoryW(Wide(part).c_str(), nullptr);
    }
#else
    size_t pos = 1;
    while ((pos = path.find('/', pos)) != std::string::npos) {
        mkdir(path.substr(0, pos).c_str(), mode);
        ++pos;
    }
    mkdir(path.c_str(), mode);
#endif
}

inline bool FileExists(const std::string& path) {
#ifdef _WIN32
    return GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
#endif
}

inline long long FileSize(const std::string& path) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(Wide(path).c_str(), GetFileExInfoStandard, &a)) return -1;
    return (long long) ((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow);
#else
    struct stat st{};
    return stat(path.c_str(), &st) == 0 ? (long long) st.st_size : -1;
#endif
}

inline bool RenameFile(const std::string& from, const std::string& to) {
#ifdef _WIN32
    return MoveFileExW(Wide(from).c_str(), Wide(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(from.c_str(), to.c_str()) == 0;
#endif
}

inline bool RemoveFile(const std::string& path) {
#ifdef _WIN32
    return DeleteFileW(Wide(path).c_str()) != 0;
#else
    return unlink(path.c_str()) == 0;
#endif
}

inline FILE* OpenFile(const std::string& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(Wide(path).c_str(), Wide(mode).c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}

// The names (not paths) of the plain entries in a folder; "." and ".." left out. Empty if it cannot be read.
inline std::vector<std::string> ListFiles(const std::string& dir) {
    std::vector<std::string> names;
#ifdef _WIN32
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(Wide(dir + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return names;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        names.push_back(Narrow(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir.c_str());
    if (!d) return names;
    while (dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        if (name != "." && name != "..") names.push_back(name);
    }
    closedir(d);
#endif
    return names;
}

inline bool LocalTime(time_t t, struct tm* out) {
#ifdef _WIN32
    return localtime_s(out, &t) == 0;
#else
    return localtime_r(&t, out) != nullptr;
#endif
}

inline uint32_t ProcessId() {
#ifdef _WIN32
    return uint32_t(GetCurrentProcessId());
#else
    return uint32_t(getpid());
#endif
}

// Where dlssnr keeps its log and captures: $XDG_STATE_HOME/dlssnr (~/.local/state/dlssnr) on Linux,
// %LOCALAPPDATA%\dlssnr on Windows. Empty when the environment names neither.
inline std::string StateDir() {
#ifdef _WIN32
    const char* local = getenv("LOCALAPPDATA");
    return local && *local ? std::string(local) + "\\dlssnr" : std::string();
#else
    const char* state = getenv("XDG_STATE_HOME");
    if (state && *state) return std::string(state) + "/dlssnr";
    const char* home = getenv("HOME");
    return home && *home ? std::string(home) + "/.local/state/dlssnr" : std::string();
#endif
}

// The running program's own path, as argv[0] gave it on Linux (under Proton that is the game's Windows
// path) and as the loader knows it on Windows.
inline std::string ProgramPath() {
#ifdef _WIN32
    wchar_t buf[32768];
    const DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(sizeof(buf) / sizeof(buf[0])));
    return n ? Narrow(buf) : std::string();
#else
    std::string argv0;
    if (FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
        int c;
        while ((c = std::fgetc(f)) != EOF && c != 0) argv0.push_back(char(c));
        std::fclose(f);
    }
    if (argv0.empty()) {
        if (FILE* f = std::fopen("/proc/self/comm", "rb")) {
            int c;
            while ((c = std::fgetc(f)) != EOF && c != '\n') argv0.push_back(char(c));
            std::fclose(f);
        }
    }
    return argv0;
#endif
}

// The program's name: its file name without the folder or ".exe". Both separators are cut on every
// system, because under Proton argv[0] is a Windows path.
inline std::string ProgramName() {
    const std::string path = ProgramPath();
    const size_t slash = path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() > 4) {
        std::string ext = base.substr(base.size() - 4);
        for (char& ch : ext) ch = char(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
        if (ext == ".exe") base.resize(base.size() - 4);
    }
    return base;
}

// A short tag for log lines: the process's own short name (Linux: /proc/self/comm).
inline std::string ProcessShortName() {
#ifdef _WIN32
    return ProgramName();
#else
    char comm[64] = {0};
    if (FILE* c = fopen("/proc/self/comm", "r")) {
        if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = 0;
        fclose(c);
    }
    return comm[0] ? comm : "?";
#endif
}

// The file this code was loaded from (the layer library itself), found by an address inside it.
inline std::string ModulePath(const void* addressInModule) {
#ifdef _WIN32
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addressInModule), &m))
        return std::string();
    wchar_t buf[32768];
    const DWORD n = GetModuleFileNameW(m, buf, DWORD(sizeof(buf) / sizeof(buf[0])));
    return n ? Narrow(buf) : std::string();
#else
    Dl_info info{};
    if (dladdr(addressInModule, &info) && info.dli_fname && *info.dli_fname) return info.dli_fname;
    return std::string();
#endif
}

// An id that is different for every process image: a child process, and a program exec'd in place,
// get a new one; two copies of the layer in one process share it. Linux: the kernel's AT_RANDOM bytes.
// Windows has no exec-in-place, so the process id and its creation time are enough.
inline std::string ImageId() {
    std::string id;
    char hex[3];
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const uint64_t parts[2] = {uint64_t(GetCurrentProcessId()),
                               (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime};
    const auto* bytes = reinterpret_cast<const unsigned char*>(parts);
    for (size_t i = 0; i < sizeof(parts); ++i) {
        snprintf(hex, sizeof(hex), "%02x", bytes[i]);
        id += hex;
    }
#else
    const auto* random = reinterpret_cast<const unsigned char*>(getauxval(AT_RANDOM));
    for (int i = 0; random && i < 16; i++) {
        snprintf(hex, sizeof(hex), "%02x", random[i]);
        id += hex;
    }
#endif
    return id;
}

// A random-enough 32-bit token for this process, never 0.
inline uint32_t ProcessToken() {
    uint32_t t = 0;
#ifdef _WIN32
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    t = uint32_t(GetCurrentProcessId()) * 2654435761u ^ uint32_t(q.QuadPart) ^ uint32_t(uint64_t(q.QuadPart) >> 32);
#else
    if (const auto* r = reinterpret_cast<const unsigned char*>(getauxval(AT_RANDOM)))
        t = uint32_t(r[4]) | uint32_t(r[5]) << 8 | uint32_t(r[6]) << 16 | uint32_t(r[7]) << 24;
#endif
    if (!t) t = ProcessId() | 0x80000000u;
    return t;
}

// ── the shared memory file ──
struct ShmFile {
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
    bool Open() const { return mapping != nullptr; }
#else
    int fd = -1;
    bool Open() const { return fd >= 0; }
#endif
};

// Opens the file, creating it if missing and growing it to `total` bytes. It is sparse on both
// systems, so the size on disk is what has actually been written.
inline bool ShmOpenFile(const std::string& path, uint64_t total, ShmFile* f) {
#ifdef _WIN32
    HANDLE h = CreateFileW(Wide(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) {
        CloseHandle(h);
        return false;
    }
    if (uint64_t(size.QuadPart) < total) {
        DWORD ret = 0;
        DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);  // best effort
        LARGE_INTEGER end{};
        end.QuadPart = LONGLONG(total);
        if (!SetFilePointerEx(h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
            CloseHandle(h);
            return false;
        }
    }
    // One mapping object over the whole file; views of the same file are coherent across processes.
    HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    if (!m) {
        CloseHandle(h);
        return false;
    }
    f->file = h;
    f->mapping = m;
    return true;
#else
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || uint64_t(st.st_size) < total) {
        if (ftruncate(fd, (off_t) total) != 0) {
            close(fd);
            return false;
        }
    }
    f->fd = fd;
    return true;
#endif
}

inline void ShmCloseFile(ShmFile* f) {
#ifdef _WIN32
    if (f->mapping) CloseHandle(f->mapping);
    if (f->file != INVALID_HANDLE_VALUE) CloseHandle(f->file);
    f->mapping = nullptr;
    f->file = INVALID_HANDLE_VALUE;
#else
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
#endif
}

// Maps `length` bytes at `offset`, read-write and shared; nullptr on failure. The offset must be a
// multiple of 64 KiB (Windows' allocation granularity; every region offset in the protocol is one).
// `hint` is an address to try first (Linux, 64-bit only; see ShmMapAligned in layer.cpp); Windows
// places every view on a 64 KiB boundary by itself, which is what the host-pointer import needs.
inline void* ShmMapView(const ShmFile& f, uint64_t offset, size_t length, uintptr_t hint = 0) {
#ifdef _WIN32
    (void) hint;
    void* p = MapViewOfFile(f.mapping, FILE_MAP_READ | FILE_MAP_WRITE, DWORD(offset >> 32),
                            DWORD(offset & 0xFFFFFFFFu), length);
    return p;
#else
#if defined(MAP_FIXED_NOREPLACE) && UINTPTR_MAX > 0xFFFFFFFFull
    if (hint) {
        for (int i = 0; i < 128; ++i) {
            void* p = mmap((void*) (hint + size_t(i) * (2u << 20)), length, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_FIXED_NOREPLACE, f.fd, (off_t) offset);
            if (p != MAP_FAILED) return p;
        }
    }
#else
    (void) hint;
#endif
    void* p = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, (off_t) offset);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

inline void ShmUnmapView(void* p, size_t length) {
    if (!p) return;
#ifdef _WIN32
    (void) length;
    UnmapViewOfFile(p);
#else
    munmap(p, length);
#endif
}

// The first eight bytes of the file (the magic and the version), read without creating or mapping it.
inline bool ShmReadHead(const std::string& path, uint32_t out[2]) {
#ifdef _WIN32
    HANDLE h = CreateFileW(Wide(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    const BOOL ok = ReadFile(h, out, 2 * sizeof(uint32_t), &got, nullptr);
    CloseHandle(h);
    return ok && got == 2 * sizeof(uint32_t);
#else
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = pread(fd, out, 2 * sizeof(uint32_t), 0) == ssize_t(2 * sizeof(uint32_t));
    close(fd);
    return ok;
#endif
}

// Makes the folder the shared file lives in and checks it is safe to use. On Linux it is under /tmp,
// which anyone can write, so it must be a directory owned by this user with nothing granted to
// anyone else. %LOCALAPPDATA% is the user's own already. False with `why` set when it is refused.
inline bool EnsurePrivateParent(const std::string& filePath, std::string* why) {
    const size_t slash = LastSep(filePath);
    if (slash == std::string::npos || slash == 0) return true;
    const std::string dir = filePath.substr(0, slash);
    MakeDirs(dir, 0700);
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(Wide(dir).c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        *why = dir + " is missing";
        return false;
    }
    return true;
#else
    struct stat st{};
    if (lstat(dir.c_str(), &st) != 0) {
        *why = dir + " is missing";
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        *why = "refusing " + dir + ": it is not a private directory owned by this user";
        return false;
    }
    return true;
#endif
}

}  // namespace plat
}  // namespace dlssnr
