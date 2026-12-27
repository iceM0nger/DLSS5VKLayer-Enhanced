// DLSS5-NR-VKLayer Enhanced: the GTK4 / libadwaita interface, styled like ENV_MOD.
//
// Same shared header, same config.ini and the same profiles as the Qt window (gui/), so either one can
// be used and they agree on every setting. Layout:
//
//   header bar   Start/Stop helper, the page switcher, and a status dot visible from every page
//   Info         the main page: read-only, everything the layer and the helper report about themselves
//   Rendering, Composition, Inspect, Passes   the settings, in coloured sections of card rows
//   Profiles     save, load and delete setting profiles
//   Settings     runner, NGX binaries, rebuild spacing, appearance (window opacity, light/dark), maintenance
//
// Every setting is one Add* line bound to one header field (the Qt ShmBinder's idea): the row reads the
// header when built and again on every poll, and writes the header when the user changes it. AtCreate
// settings also bump tuningSeq, which tells the helper to rebuild the model's feature.
#include <adwaita.h>
#include <gtk/gtk.h>
#include <glib/gstdio.h>

#include "../common/runner_discovery.h"
#include "../common/shm_protocol.h"
#include "../common/settings_table.h"
#include "../common/version.h"
#include "../layer_linux/src/hotkey.h"

#ifdef _WIN32
// Native Windows (WINDOWS_PORT.md stage 3): the same window, built against MSYS2's GTK. What only
// exists on Linux stays in it, greyed out and marked LINUX ONLY.
#include "../common/platform.h"
#include <windows.h>
#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <tlhelp32.h>
#include <io.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#else
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace {

using Field = std::atomic<uint32_t> ShmHeader::*;
using PassField = std::atomic<uint32_t> PassControl::*;
enum Latch { Live, AtCreate };

// ── settings that go into config.ini and profiles ───────────────────────────────────────────────
// The table is shared with dlssnr-shmctl restore (common/settings_table.h).
using dlssnr_cfg::SettingEntry;
using dlssnr_cfg::kSettings;
using dlssnr_cfg::PassSettingEntry;
using dlssnr_cfg::kPassSettings;
using dlssnr_cfg::SettingRaw;
using dlssnr_cfg::ApplyPassSetting;


// ── small helpers ────────────────────────────────────────────────────────────────────────────────
std::string Env(const char* name, const std::string& fallback = std::string()) {
    const char* v = getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

std::string Home() { return g_get_home_dir(); }

// ── Linux and native Windows ──
#ifdef _WIN32
constexpr bool kNativeWindows = true;
// %LOCALAPPDATA%\dlssnr: the helper's log, the layer's log and shm.bin are there already.
std::string WinDir() { return Env("LOCALAPPDATA", Home() + "/AppData/Local") + "\\dlssnr"; }
std::string ConfigDir() { return WinDir(); }

// Alive, as kill(pid, 0) answers it on Linux.
bool PidAlive(uint32_t pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!h) return false;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

void* LibOpen(const char* name) {
    return reinterpret_cast<void*>(LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
}
void* LibSym(void* lib, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
}
#else
constexpr bool kNativeWindows = false;
std::string ConfigDir() { return Env("XDG_CONFIG_HOME", Home() + "/.config") + "/dlssnr"; }
bool PidAlive(uint32_t pid) { return kill(pid_t(pid), 0) == 0; }
void* LibOpen(const char* name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
void* LibSym(void* lib, const char* name) { return dlsym(lib, name); }
#endif

bool Exists(const std::string& p) { return !p.empty() && g_file_test(p.c_str(), G_FILE_TEST_EXISTS); }

std::string Dirname(const std::string& p) {
    gchar* d = g_path_get_dirname(p.c_str());
    std::string s = d;
    g_free(d);
    return s;
}

void MakeDirs(const std::string& dir) { g_mkdir_with_parents(dir.c_str(), 0755); }

std::string Trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool EndsWithNoCase(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return g_ascii_strcasecmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
}

bool ContainsNoCase(const std::string& s, const char* needle) {
    gchar* low = g_ascii_strdown(s.c_str(), -1);
    const bool hit = strstr(low, needle) != nullptr;
    g_free(low);
    return hit;
}

std::string Fmt(const char* fmt, ...) G_GNUC_PRINTF(1, 2);
std::string Fmt(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    gchar* s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    std::string out = s;
    g_free(s);
    return out;
}

std::string Escape(const std::string& s) {
    gchar* e = g_markup_escape_text(s.c_str(), -1);
    std::string out = e;
    g_free(e);
    return out;
}

uint32_t ParseUint(const std::string& s) { return uint32_t(strtoul(s.c_str(), nullptr, 10)); }
float ParseFloat(const std::string& s) { return g_ascii_strtod(s.c_str(), nullptr); }

std::string FloatText(float f) {
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(buf, sizeof(buf), "%.9g", double(f));
    return buf;
}

std::string SettingText(const SettingEntry& e, uint32_t raw) {
    if (e.invert) return raw ? "0" : "1";
    return e.isFloat ? FloatText(BitsToFloat(raw)) : std::to_string(raw);
}


std::string PassKey(uint32_t pass, const PassSettingEntry& e) {
    return "set_pass_" + std::to_string(pass) + "_" + e.suffix;
}

std::string PassText(const PassSettingEntry& e, uint32_t raw) {
    return e.isFloat ? FloatText(BitsToFloat(raw)) : std::to_string(raw);
}


// key=value, '#' comments, optional quotes around the value.
std::vector<std::pair<std::string, std::string>> ReadIni(const std::string& path, bool* ok = nullptr) {
    std::vector<std::pair<std::string, std::string>> out;
    std::ifstream in(path);
    if (ok) *ok = bool(in);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string value = Trim(line.substr(eq + 1));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        out.emplace_back(key, value);
    }
    return out;
}

const char* VkFormatName(uint32_t f) {
    switch (f) {
        case 37: return "R8G8B8A8 UNORM";
        case 43: return "R8G8B8A8 SRGB";
        case 44: return "B8G8R8A8 UNORM";
        case 50: return "B8G8R8A8 SRGB";
        case 58: return "A2R10G10B10 UNORM (10-bit)";
        case 64: return "A2B10G10R10 UNORM (10-bit)";
        case 97: return "R16G16B16A16 SFLOAT (16-bit float)";
        default: return nullptr;
    }
}

// ── the application state ───────────────────────────────────────────────────────────────────────
struct Bound {
    enum Kind { Bool, Int, Float, Choice, Percent } kind;
    Field field;
    Latch latch;
    bool invert;
    GtkWidget* row;  // AdwSwitchRow, AdwSpinRow or AdwComboRow
};

struct PassRow {
    enum Kind { Float, Int, Choice, Bool } kind;
    uint32_t bit;
    PassField field;
    GtkWidget* on;
    GtkWidget* value;
};

struct InfoLabels {
    GtkWidget *statusDot, *statusBig, *statusDetail;
    GtkWidget *game, *process, *hook, *resolution, *format, *hdr, *layerMs, *transport, *composition,
        *layerSays;
    GtkWidget *nr, *compare, *frameGen, *model, *mode, *passes, *evalMs, *uploadMs, *answers, *vram, *whitePoint;
    GtkWidget *runner, *binaries, *shm, *log, *version;
    GtkWidget *envGame = nullptr, *envProfile = nullptr, *envDlss5 = nullptr, *envSettings = nullptr, *envTime = nullptr;
};

// The FPS counter: the layer's presented-frame counters sampled 4 times a second, averaged over the last
// second, and kept for a minute for the graph and the min / avg / max. What reaches the screen: the
// game's own frames plus, with frame generation on, the generated ones.
struct PerfSample {
    gint64 t;          // us
    uint64_t frames;   // the game's frames the layer composed
    uint64_t gen;      // generated frames the layer showed
};
struct Perf {
    std::deque<PerfSample> window;
    std::deque<double> history;   // fps on screen, 10 a second, newest last; 0 = not presenting
    gint64 lastSampleUs = 0;      // when the newest one was taken: the graph slides between samples
    int tick = 0;
    double fps = 0.0;             // on screen
    double gameFps = 0.0, genFps = 0.0;
    bool live = false;
    GtkWidget *fpsRow = nullptr, *fpsLabel = nullptr, *fgLabel = nullptr, *frameTimeLabel = nullptr,
              *statsLabel = nullptr, *graph = nullptr;
};
// Sampled 10 times a second for the graph (the numbers change 3 times a second, to stay readable); the
// rate is averaged over the last half second, so the curve follows the game closely.
constexpr int kPerfSampleMs = 100;
constexpr size_t kPerfHistory = 600;  // 60 s at 10 samples a second

struct App {
    AdwApplication* app = nullptr;
    GtkWidget* win = nullptr;
    GtkWidget* toasts = nullptr;
    GtkWidget* helperBtn = nullptr;
    GtkWidget* injectBtn = nullptr;
    GtkWidget* headerIcon = nullptr;
    GtkWidget* headerDot = nullptr;

    // config.ini (shared with the Qt window; window_width/height are the Qt window's and kept as read)
    std::string runnerType, runnerPath, binariesPath, logPath, dxvkVendor, dxvkDevice, shmPath, language;
    std::string lastProfilePath;
    int windowW = 620, windowH = 680;
    std::vector<std::pair<std::string, std::string>> pending;
    std::string helperCli;

    // gtk.ini (this window only)
    int gtkW = 1100, gtkH = 900;
    double opacity = 1.0;
    int colorScheme = 0;  // 0 follow the system, 1 light, 2 dark
    bool trayOn = true;        // show a tray icon
    bool closeToTray = true;   // closing the window hides it to the tray
    bool startHelperOnOpen = false;  // start the helper when this window starts
    std::string buildSeen;           // the build the last starts were of, and how many starts it has had:
    int buildRuns = 0;               // the NEW BUILD mark shows for the first kNewBuildRuns of them
    GtkWidget* trayStatusRow = nullptr;
    GtkWidget* closeToTrayRow = nullptr;

    void* shmBase = nullptr;
    ShmHeader* hdr = nullptr;

    std::deque<Bound> bound;
    bool reloading = false;
    std::vector<Bound*> compositionRows;
    Bound* bypassBound = nullptr;

    GtkWidget* keyRow = nullptr;
    GtkWidget* compareKeyRow = nullptr;
    GtkWidget* osdKeyRow = nullptr;
    GtkWidget* injectKeyRow = nullptr;
    GtkWidget* fgKeyRow = nullptr;
    GtkWidget* compareLeftKeyRow = nullptr;
    GtkWidget* compareRightKeyRow = nullptr;
    GtkWidget* passUpKeyRow = nullptr;
    GtkWidget* passDownKeyRow = nullptr;
    GtkWidget* warpKeyRow = nullptr;
    GtkWidget* autoInjectRow = nullptr;
    GtkWidget* autoInjectSettingsRow = nullptr;  // the same switch in Settings, beside the helper's autostart
    GtkWidget* injectStateRow = nullptr;
    GtkWidget* captureSpin = nullptr;

    std::vector<PassRow> passRows;
    uint32_t curPass = 0;

    GtkWidget* runnerRow = nullptr;
    GtkWidget* runnerEntry = nullptr;
    std::vector<std::pair<std::string, std::string>> runners;  // type, path
    GtkWidget* binariesRow = nullptr;

    GtkWidget* profileList = nullptr;
    GtkWidget* profileEntry = nullptr;
    GtkWidget* profileState = nullptr;
    std::string lastSettingsBlob, profileBlob, defaultsBlob;

    GtkCssProvider* opacityCss = nullptr;
    GtkWidget* opacityLabel = nullptr;
    GtkWidget* opacityScale = nullptr;

    InfoLabels info{};
    Perf perf;
    bool helperRunning = false;
    bool firstPoll = true;
    // Restarting the helper for another frame generation mode (FgModeCheck).
    gint64 fgMismatchSinceUs = 0;
    bool fgRestartPending = false;
    uint64_t lastLayerFrames = 0, lastHelperFrames = 0;
    uint32_t lastGenFrames = 0;
    double genPerSec = 0.0;  // generated frames the layer put on screen, per second
    gint64 lastPollUs = 0;
};

App A;

// ── paths ────────────────────────────────────────────────────────────────────────────────────────
std::string ConfigFile() { return ConfigDir() + "/config.ini"; }

std::string ProfilesDir() {
    const std::string dir = ConfigDir() + "/profiles";
    MakeDirs(dir);
    return dir;
}

// Must match DATA_DIR in dlssnr-helper.
#ifdef _WIN32
std::string DataDir() { return WinDir(); }
#else
std::string DataDir() { return Env("XDG_DATA_HOME", Home() + "/.local/share") + "/dlssnr"; }
#endif
std::string DefaultBinariesDir() { return DataDir() + "/binaries"; }
std::string EffectiveBinariesDir() { return A.binariesPath.empty() ? DefaultBinariesDir() : A.binariesPath; }
bool BinariesMissing() { return !Exists(EffectiveBinariesDir() + "/nvngx_dlssnr.dll"); }
#ifdef _WIN32
std::string DefaultLogPath() { return WinDir() + "\\helper.log"; }
#else
std::string DefaultLogPath() { return Env("XDG_STATE_HOME", Home() + "/.local/state") + "/dlssnr/helper.log"; }
#endif
[[maybe_unused]] std::string PidFilePath() { return Dirname(A.shmPath) + "/helper.pid"; }

#ifdef _WIN32
// dlssnr_helper.exe itself: there is no launcher script on Windows. Beside this program first (the
// install puts both in %LOCALAPPDATA%\\dlssnr\\layer), then the install folder.
std::string FindHelperCli() {
    const std::string env = Env("DLSSNR_HELPER_CLI");
    if (Exists(env)) return env;
    for (const std::string& c : {Dirname(dlssnr::plat::ProgramPath()) + "\\dlssnr_helper.exe",
                                 WinDir() + "\\layer\\dlssnr_helper.exe"})
        if (Exists(c)) return c;
    return std::string();
}

// Any dlssnr_helper.exe of this user's: the window may not be the one that started it.
bool HelperRunningNow() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, L"dlssnr_helper.exe") == 0;
    CloseHandle(snap);
    return found;
}
#else
std::string FindHelperCli() {
    const std::string env = Env("DLSSNR_HELPER_CLI");
    if (Exists(env)) return env;
    if (gchar* found = g_find_program_in_path("dlssnr-helper")) {
        std::string s = found;
        g_free(found);
        return s;
    }
    for (const std::string& c : {Home() + "/.local/bin/dlssnr-helper", std::string("/usr/bin/dlssnr-helper"),
                                 std::string("/usr/local/bin/dlssnr-helper")})
        if (Exists(c)) return c;
    return std::string();
}

// The PID the launcher wrote, alive, and still the helper (PIDs are recycled).
bool HelperRunningNow() {
    std::ifstream f(PidFilePath());
    long pid = 0;
    if (!(f >> pid) || pid <= 0) return false;
    if (!PidAlive(uint32_t(pid))) return false;
    std::ifstream cmd("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    if (cmd) {
        const std::string c((std::istreambuf_iterator<char>(cmd)), std::istreambuf_iterator<char>());
        if (c.find("dlssnr_helper.exe") == std::string::npos) return false;
    }
    return true;
}
#endif

// ── dialogs ─────────────────────────────────────────────────────────────────────────────────────
void Alert(const std::string& message, const std::string& detail = std::string()) {
    GtkAlertDialog* d = gtk_alert_dialog_new("%s", message.c_str());
    if (!detail.empty()) gtk_alert_dialog_set_detail(d, detail.c_str());
    gtk_alert_dialog_show(d, GTK_WINDOW(A.win));
    g_object_unref(d);
}

// Buttons left to right; `cancel` is the index Escape picks, `def` the one Enter picks. `done`
// receives the chosen index (or -1 when the dialog was dismissed another way).
void Choose(const std::string& message, const std::string& detail, const std::vector<const char*>& buttons,
            int cancel, int def, std::function<void(int)> done) {
    GtkAlertDialog* d = gtk_alert_dialog_new("%s", message.c_str());
    if (!detail.empty()) gtk_alert_dialog_set_detail(d, detail.c_str());
    std::vector<const char*> labels(buttons);
    labels.push_back(nullptr);
    gtk_alert_dialog_set_buttons(d, labels.data());
    gtk_alert_dialog_set_cancel_button(d, cancel);
    gtk_alert_dialog_set_default_button(d, def);
    auto* fn = new std::function<void(int)>(std::move(done));
    gtk_alert_dialog_choose(
        d, GTK_WINDOW(A.win), nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            std::unique_ptr<std::function<void(int)>> cb(static_cast<std::function<void(int)>*>(data));
            GError* err = nullptr;
            const int which = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, &err);
            if (err) g_error_free(err);
            (*cb)(which);
        },
        fn);
    g_object_unref(d);
}

void Confirm(const std::string& message, const std::string& detail, const char* yes, std::function<void()> onYes) {
    Choose(message, detail, {"Cancel", yes}, 0, 1, [onYes](int which) {
        if (which == 1) onYes();
    });
}

using PathCallback = std::function<void(const std::string&)>;

void FileDialogDone(GObject* src, GAsyncResult* res, gpointer data, bool folder) {
    std::unique_ptr<PathCallback> cb(static_cast<PathCallback*>(data));
    GError* err = nullptr;
    GFile* f = folder ? gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, &err)
                      : gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, &err);
    if (err) g_error_free(err);
    if (!f) return;
    gchar* p = g_file_get_path(f);
    g_object_unref(f);
    if (!p) return;
    const std::string path = p;
    g_free(p);
    (*cb)(path);
}

void PickPath(bool folder, const char* title, const std::string& startDir, PathCallback done) {
    GtkFileDialog* fd = gtk_file_dialog_new();
    gtk_file_dialog_set_title(fd, title);
    if (Exists(startDir)) {
        GFile* start = g_file_new_for_path(startDir.c_str());
        gtk_file_dialog_set_initial_folder(fd, start);
        g_object_unref(start);
    }
    auto* cb = new PathCallback(std::move(done));
    if (folder)
        gtk_file_dialog_select_folder(
            fd, GTK_WINDOW(A.win), nullptr,
            [](GObject* s, GAsyncResult* r, gpointer d) { FileDialogDone(s, r, d, true); }, cb);
    else
        gtk_file_dialog_open(
            fd, GTK_WINDOW(A.win), nullptr,
            [](GObject* s, GAsyncResult* r, gpointer d) { FileDialogDone(s, r, d, false); }, cb);
    g_object_unref(fd);
}

void OpenPath(const std::string& path) {
    gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    if (!uri) return;
    GError* err = nullptr;
    if (!g_app_info_launch_default_for_uri(uri, nullptr, &err)) {
        Alert("Could not open " + path, err ? err->message : "");
        if (err) g_error_free(err);
    }
    g_free(uri);
}

// ── shared memory ───────────────────────────────────────────────────────────────────────────────
bool EnsureShm() {
    if (A.hdr) return true;
    MakeDirs(Dirname(A.shmPath));
#ifdef _WIN32
    dlssnr::plat::ShmFile f;
    if (!dlssnr::plat::ShmOpenFile(A.shmPath, ShmTotalBytes(), &f)) return false;
    void* m = dlssnr::plat::ShmMapView(f, 0, ShmTotalBytes());
    dlssnr::plat::ShmCloseFile(&f);  // the view keeps the mapping alive
    if (!m) return false;
#else
    const int fd = open(A.shmPath.c_str(), O_RDWR | O_CREAT, 0666);
    if (fd < 0) return false;
    const size_t total = ShmTotalBytes();
    struct stat st{};
    if (fstat(fd, &st) != 0 || size_t(st.st_size) < total) {
        if (ftruncate(fd, off_t(total)) != 0) {
            close(fd);
            return false;
        }
    }
    void* m = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return false;
#endif
    A.shmBase = m;
    A.hdr = static_cast<ShmHeader*>(m);
    if (A.hdr->magic.load() != kShmMagic || A.hdr->version.load() != kShmVersion || A.hdr->passes.load() == 0)
        ShmInitDefaults(A.hdr);
    return true;
}

std::string SettingsBlob() {
    std::string b;
    if (!A.hdr) return b;
    for (const SettingEntry& e : kSettings) b += std::string(e.key) + "=" + SettingText(e, (A.hdr->*e.field).load()) + ";";
    for (uint32_t p = 0; p < kMaxPasses; ++p)
        for (const PassSettingEntry& e : kPassSettings)
            b += PassKey(p, e) + "=" + PassText(e, (A.hdr->pass[p].*e.field).load()) + ";";
    return b;
}

void WriteSettings(std::ofstream& out) {
    for (const SettingEntry& e : kSettings) out << e.key << "=" << SettingText(e, (A.hdr->*e.field).load()) << "\n";
    for (uint32_t p = 0; p < kMaxPasses; ++p)
        for (const PassSettingEntry& e : kPassSettings)
            out << PassKey(p, e) << "=" << PassText(e, (A.hdr->pass[p].*e.field).load()) << "\n";
}

// ── config.ini ──────────────────────────────────────────────────────────────────────────────────
void LoadConfig() {
    for (const auto& kv : ReadIni(ConfigFile())) {
        const std::string& k = kv.first;
        const std::string& v = kv.second;
        if (k == "runner_type") A.runnerType = v;
        else if (k == "runner_path") A.runnerPath = v;
        else if (k == "binaries") A.binariesPath = v;
        else if (k == "shm") {
            // An older build pinned the mapping to $XDG_RUNTIME_DIR, which a Steam game cannot see.
            const std::string legacy = Env("XDG_RUNTIME_DIR") + "/dlssnr/shm.bin";
            A.shmPath = (v == legacy) ? std::string() : v;
        }
        else if (k == "log") A.logPath = v;
        else if (k == "dxvk_vendor") A.dxvkVendor = v;
        else if (k == "dxvk_device") A.dxvkDevice = v;
        else if (k == "window_width") A.windowW = std::max(560, atoi(v.c_str()));
        else if (k == "window_height") A.windowH = std::max(480, atoi(v.c_str()));
        else if (k == "profile") A.lastProfilePath = v;
        else if (k == "language") A.language = v;
        else if (k.rfind("set_", 0) == 0) A.pending.emplace_back(k, v);
    }
}

void SaveConfig() {
    const std::string path = ConfigFile();
    MakeDirs(Dirname(path));

    // A header that is not a fully initialised one of this build's version holds nobody's settings;
    // keep the ones already in the file instead.
    std::vector<std::string> kept;
    const bool liveValid = ShmHeaderValid(A.hdr);
    if (!liveValid) {
        std::ifstream old(path);
        std::string line;
        while (std::getline(old, line))
            if (line.rfind("set_", 0) == 0) kept.push_back(line);
    }

    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "runner_type=" << A.runnerType << "\n";
    out << "runner_path=" << A.runnerPath << "\n";
    out << "binaries=" << A.binariesPath << "\n";
    out << "shm=" << A.shmPath << "\n";
    out << "log=" << A.logPath << "\n";
    out << "dxvk_vendor=" << A.dxvkVendor << "\n";
    out << "dxvk_device=" << A.dxvkDevice << "\n";
    out << "window_width=" << A.windowW << "\n";
    out << "window_height=" << A.windowH << "\n";
    out << "profile=" << A.lastProfilePath << "\n";
    out << "language=" << A.language << "\n";
    if (liveValid) WriteSettings(out);
    else
        for (const std::string& l : kept) out << l << "\n";
}

// Put the saved settings into the header before any control reads it.
void RestoreSettings() {
    if (!A.hdr) {
        A.pending.clear();
        return;
    }
    bool touched = false;
    for (const auto& kv : A.pending) {
        bool found = false;
        for (const SettingEntry& e : kSettings) {
            if (kv.first != e.key) continue;
            (A.hdr->*e.field).store(SettingRaw(e, kv.second));
            found = touched = true;
            break;
        }
        if (!found && ApplyPassSetting(A.hdr, kv.first, kv.second)) touched = true;
    }
    A.pending.clear();
    if (touched) {
        A.hdr->controlSeq.fetch_add(1);
        A.hdr->tuningSeq.fetch_add(1);
    }
    A.lastSettingsBlob = SettingsBlob();
}


// ── gtk.ini: this window's own look and size ────────────────────────────────────────────────────
// Kept out of config.ini because the Qt window rewrites that file and drops keys it does not know.
constexpr double kMinOpacity = 0.2;

std::string GtkIniPath() { return ConfigDir() + "/gtk.ini"; }

// The NEW BUILD mark: shown for the first starts of a build only, then it goes.
constexpr const char* kBuildStamp = __DATE__ " " __TIME__ " UTC";

// The installed build: local_install.sh records the commit and when it installed in installed.ini, so an
// update that only changed the layer or the helper (this window not rebuilt) is still a new build. Its
// install time and short commit; the window's own compile time where there is no record.
std::string InstalledStamp() {
    std::string when, commit;
    for (const auto& kv : ReadIni(ConfigDir() + "/installed.ini")) {
        if (kv.first == "installed") when = kv.second;
        else if (kv.first == "commit") commit = kv.second;
    }
    if (when.empty()) return kBuildStamp;
    return commit.size() >= 7 ? when + " · " + commit.substr(0, 7) : when;
}
constexpr int kNewBuildRuns = 3;
bool NewBuildShown() { return A.buildRuns <= kNewBuildRuns; }

// The update check's mark and settings (defined further down, after the helpers they use).
namespace update {
void Refresh();
void BuildSection(GtkWidget* page);
extern bool g_offered;  // a new build is offered: the tray icon glows
extern GtkWidget* g_header;
}  // namespace update

void LoadGtkIni() {
    for (const auto& kv : ReadIni(GtkIniPath())) {
        if (kv.first == "width") A.gtkW = std::max(560, atoi(kv.second.c_str()));
        else if (kv.first == "height") A.gtkH = std::max(480, atoi(kv.second.c_str()));
        else if (kv.first == "opacity") A.opacity = std::min(1.0, std::max(kMinOpacity, double(ParseFloat(kv.second))));
        else if (kv.first == "color_scheme") A.colorScheme = std::min(2, std::max(0, atoi(kv.second.c_str())));
        else if (kv.first == "tray") A.trayOn = kv.second != "0";
        else if (kv.first == "close_to_tray") A.closeToTray = kv.second != "0";
        else if (kv.first == "start_helper") A.startHelperOnOpen = kv.second == "1";
        else if (kv.first == "build") A.buildSeen = kv.second;
        else if (kv.first == "build_runs") A.buildRuns = std::max(0, atoi(kv.second.c_str()));
    }
}

void SaveGtkIni() {
    if (A.win) {
        int w = 0, h = 0;
        gtk_window_get_default_size(GTK_WINDOW(A.win), &w, &h);
        if (w > 0) A.gtkW = w;
        if (h > 0) A.gtkH = h;
    }
    const std::string path = GtkIniPath();
    MakeDirs(Dirname(path));
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "width=" << A.gtkW << "\nheight=" << A.gtkH << "\nopacity=" << FloatText(float(A.opacity))
        << "\ncolor_scheme=" << A.colorScheme << "\ntray=" << (A.trayOn ? 1 : 0)
        << "\nclose_to_tray=" << (A.closeToTray ? 1 : 0) << "\nstart_helper=" << (A.startHelperOnOpen ? 1 : 0)
        << "\nbuild=" << A.buildSeen << "\nbuild_runs=" << A.buildRuns << "\n";
}

#ifdef _WIN32
// Acrylic behind the see-through window. GTK draws through DirectComposition on top of the window's own
// (black) surface, so first the whole client area becomes DWM "glass" (DwmExtendFrameIntoClientArea -1),
// then Windows 11 (22H2+) paints its acrylic backdrop under it (DWMWA_SYSTEMBACKDROP_TYPE). Older builds
// get the user32 accent instead. DLSSNR_GUI_BLUR picks one for tests: acrylic (default), mica, tabbed,
// accent (acrylic accent), blur (plain blur accent), glass (see-through, no blur).
struct AccentPolicy { int state; int flags; DWORD gradient; int animation; };
struct WinCompAttrData { int attrib; void* data; SIZE_T size; };
DWORD WinBuild() {
    static DWORD build = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        auto fn = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")));
        OSVERSIONINFOW v{};
        v.dwOSVersionInfoSize = sizeof(v);
        return (fn && fn(&v) == 0) ? v.dwBuildNumber : DWORD(0);
    }();
    return build;
}
void SetAccent(HWND hwnd, int state) {
    using SetWCA = BOOL(WINAPI*)(HWND, WinCompAttrData*);
    static SetWCA set = reinterpret_cast<SetWCA>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute")));
    if (!set) return;
    AccentPolicy pol{state, 2, 0x01000000, 0};
    WinCompAttrData d{19 /* WCA_ACCENT_POLICY */, &pol, sizeof(pol)};
    set(hwnd, &d);
}
void ApplyWinBackdrop(bool on) {
    if (!A.win || !gtk_widget_get_realized(A.win)) return;
    GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(A.win));
    if (!surf) return;
    HWND hwnd = gdk_win32_surface_get_handle(surf);
    if (!hwnd) return;
    std::string mode = Env("DLSSNR_GUI_BLUR", "acrylic");
    const bool modern = WinBuild() >= 22621;
    if (mode == "acrylic" && !modern) mode = "accent";
    const BOOL dark = adw_style_manager_get_dark(adw_style_manager_get_default());
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const DWORD corners = 2;  // DWMWA_WINDOW_CORNER_PREFERENCE = 33, DWMWCP_ROUND (Windows 11; ignored on 10)
    DwmSetWindowAttribute(hwnd, 33, &corners, sizeof(corners));
    const MARGINS glass{-1, -1, -1, -1}, none{0, 0, 0, 0};
    DwmExtendFrameIntoClientArea(hwnd, on ? &glass : &none);
    DWORD backdrop = 1;  // DWMSBT_NONE
    int accent = 0;
    if (on) {
        if (mode == "mica") backdrop = 2;
        else if (mode == "acrylic") backdrop = 3;
        else if (mode == "tabbed") backdrop = 4;
        else if (mode == "accent") accent = 4;
        else if (mode == "blur") accent = 3;
    }
    if (modern) DwmSetWindowAttribute(hwnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
    SetAccent(hwnd, accent);
    static std::string logged;
    const std::string what = on ? mode : std::string("off");
    if (what != logged) {
        logged = what;
        g_message("[gui] window backdrop: %s (Windows build %lu)", what.c_str(), (unsigned long)WinBuild());
    }
}
// Set again once the window is on screen (a request made while it is still being set up can be lost; moving
// the slider afterwards always worked), and whenever it becomes the active window.
gboolean ReapplyBackdrop(gpointer) {
    ApplyWinBackdrop(A.opacity < 0.995);
    return G_SOURCE_REMOVE;
}
void OnWinRealized(GtkWidget*, gpointer) {
    ApplyWinBackdrop(A.opacity < 0.995);
    g_timeout_add(300, ReapplyBackdrop, nullptr);
    g_timeout_add(1500, ReapplyBackdrop, nullptr);
}
void OnWinActive(GObject*, GParamSpec*, gpointer) {
    if (A.win && gtk_window_is_active(GTK_WINDOW(A.win))) g_idle_add(ReapplyBackdrop, nullptr);
}
#endif

// The acrylic look: the window, header and cards become see-through; the cards stay more solid than the
// window behind them so the text on them stays readable. The blur behind it is the compositor's job
// (on KDE: Blur, or Better Blur with "force blur" for this window).
void ApplyOpacity(double op) {
    if (!A.opacityCss) {
        A.opacityCss = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(A.opacityCss),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }
    std::string css;
    if (op < 0.995) {
        const double card = std::min(1.0, op + (1.0 - op) * 0.5);
        char a[G_ASCII_DTOSTR_BUF_SIZE], c[G_ASCII_DTOSTR_BUF_SIZE];
        g_ascii_formatd(a, sizeof(a), "%.2f", op);
        g_ascii_formatd(c, sizeof(c), "%.2f", card);
        css = std::string("window.background { background-color: alpha(@window_bg_color, ") + a + "); }\n" +
              "headerbar, toolbarview > .top-bar, toolbarview > .bottom-bar { background-color: "
              "alpha(@headerbar_bg_color, " + a + "); }\n" +
              "list.boxed-list, .card { background-color: alpha(@card_bg_color, " + c + "); }\n";
    }
#ifdef _WIN32
    // Windows has no compositor blur to turn on: ask DWM for acrylic behind the window ourselves. GTK's
    // client-side shadow would get the blur too (a blurred frame around the window), so it goes while the
    // window is see-through, and DWM rounds the corners instead.
    if (op < 0.995)
        css += "window.csd, window.csd.maximized { box-shadow: none; margin: 0; border-radius: 0; }\n"
               "window.csd > .titlebar, window.csd headerbar { border-radius: 0; }\n";
#endif
    gtk_css_provider_load_from_string(A.opacityCss, css.c_str());
#ifdef _WIN32
    ApplyWinBackdrop(op < 0.995);
#endif
}

void ApplyColorScheme() {
    static const AdwColorScheme schemes[] = {ADW_COLOR_SCHEME_DEFAULT, ADW_COLOR_SCHEME_FORCE_LIGHT,
                                             ADW_COLOR_SCHEME_FORCE_DARK};
    adw_style_manager_set_color_scheme(adw_style_manager_get_default(), schemes[A.colorScheme]);
#ifdef _WIN32
    ApplyWinBackdrop(A.opacity < 0.995);
#endif
}

void Toast(const std::string& text) {
    if (!A.toasts) return;
    AdwToast* t = adw_toast_new(Escape(text).c_str());
    adw_toast_set_timeout(t, 3);
    adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(A.toasts), t);
}

// ── binding rows to header fields ───────────────────────────────────────────────────────────────
void UpdateCompositionVisibility();
void UpdateProfileState();
void LoadPass(uint32_t pass);
void ReloadToggleKey();

void Write(const Bound& b, uint32_t raw) {
    if (!A.hdr || A.reloading) return;
    (A.hdr->*b.field).store(raw);
    A.hdr->controlSeq.fetch_add(1);
    if (b.latch == AtCreate) A.hdr->tuningSeq.fetch_add(1);
    if (b.field == &ShmHeader::compositionBypass || b.field == &ShmHeader::pipeline) UpdateCompositionVisibility();
}

void ReloadOne(Bound& b) {
    if (!A.hdr) return;
    const uint32_t raw = (A.hdr->*b.field).load();
    switch (b.kind) {
        case Bound::Bool: {
            bool v = b.invert ? raw == 0 : raw != 0;
            if (bool(adw_switch_row_get_active(ADW_SWITCH_ROW(b.row))) != v)
                adw_switch_row_set_active(ADW_SWITCH_ROW(b.row), v);
            break;
        }
        case Bound::Choice: {
            GListModel* model = adw_combo_row_get_model(ADW_COMBO_ROW(b.row));
            const guint n = model ? g_list_model_get_n_items(model) : 0;
            const guint v = raw < n ? raw : 0;
            if (adw_combo_row_get_selected(ADW_COMBO_ROW(b.row)) != v) adw_combo_row_set_selected(ADW_COMBO_ROW(b.row), v);
            break;
        }
        default: {
            // Never overwrite the number under the user's cursor.
            if (gtk_widget_get_state_flags(b.row) & GTK_STATE_FLAG_FOCUS_WITHIN) break;
            double v = 0.0;
            if (b.kind == Bound::Int) v = double(raw);
            else if (b.kind == Bound::Float) v = double(BitsToFloat(raw));
            else v = std::round(double(BitsToFloat(raw)) * 100.0);
            if (std::fabs(adw_spin_row_get_value(ADW_SPIN_ROW(b.row)) - v) > 1e-6)
                adw_spin_row_set_value(ADW_SPIN_ROW(b.row), v);
            break;
        }
    }
}

void ReloadAll() {
    A.reloading = true;
    for (Bound& b : A.bound) ReloadOne(b);
    A.reloading = false;
}

void OnSwitch(GObject* obj, GParamSpec*, gpointer data) {
    const Bound* b = static_cast<const Bound*>(data);
    const bool on = adw_switch_row_get_active(ADW_SWITCH_ROW(obj));
    Write(*b, (b->invert ? !on : on) ? 1u : 0u);
}

void OnSpin(GObject* obj, GParamSpec*, gpointer data) {
    const Bound* b = static_cast<const Bound*>(data);
    const double v = adw_spin_row_get_value(ADW_SPIN_ROW(obj));
    if (b->kind == Bound::Int) Write(*b, uint32_t(v < 0 ? 0 : std::lround(v)));
    else if (b->kind == Bound::Float) Write(*b, FloatToBits(float(v)));
    else Write(*b, FloatToBits(float(v) / 100.0f));
}

void OnCombo(GObject* obj, GParamSpec*, gpointer data) {
    const Bound* b = static_cast<const Bound*>(data);
    const guint sel = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
    if (sel == GTK_INVALID_LIST_POSITION) return;
    Write(*b, uint32_t(sel));
}

// ── layout: pages, coloured sections, rows ──────────────────────────────────────────────────────
// ENV_MOD's look: a coloured dot and a title over a rounded card list whose rows carry a coloured bar on
// the left; every row shows its name and, under it, what it does.
struct Section {
    GtkWidget* list;
    const char* color;
    GtkWidget* meta;
    std::string key;  // "page/section title", for the layout editor
};

// ── the layout editor: rows rearranged by the user ──────────────────────────────────────────────
// Every row added to a section is registered here under "page/section::row title". The layout of a
// section is a list of lines, each one row or two side by side. Rearrange mode (the pencil in the
// header) lets rows be dragged: onto a row's top or bottom half to go above or below it, onto its left
// or right edge to share its line. Saved to ~/.config/dlssnr/layout.ini; rows the file does not
// mention (new in an update) stay where the program puts them.
namespace layout {

struct Sec {
    std::string key;
    GtkWidget* list = nullptr;
    std::vector<std::string> defaults;               // full row ids, in the order the program made them
    std::vector<std::vector<std::string>> lines;     // the current layout
};

std::vector<std::unique_ptr<Sec>> g_secs;
std::unordered_map<std::string, Sec*> g_secByKey;
std::unordered_map<std::string, GtkWidget*> g_rows;   // full id -> row
std::unordered_map<GtkWidget*, std::string> g_idOf;   // row -> full id
bool g_editing = false;
// How a pair's line is split: the left row's share, keyed by the left row. 0.5 when not set.
std::unordered_map<std::string, double> g_ratio;
std::vector<GtkWidget*> g_paneds;   // the pairs' dividers now on screen
guint g_saveTimer = 0;
std::string g_dragId;
double g_hotX = 0, g_hotY = 0;

std::string Path() { return ConfigDir() + "/layout.ini"; }

Sec* SecOf(const std::string& key, GtkWidget* list) {
    auto it = g_secByKey.find(key);
    if (it != g_secByKey.end()) return it->second;
    g_secs.push_back(std::make_unique<Sec>());
    Sec* sec = g_secs.back().get();
    sec->key = key;
    sec->list = list;
    g_secByKey[key] = sec;
    return sec;
}

// Where a row is now: its section, line and position. False when it is not placed.
bool Find(const std::string& id, Sec** sec, size_t* line, size_t* pos) {
    for (auto& up : g_secs)
        for (size_t l = 0; l < up->lines.size(); ++l)
            for (size_t p = 0; p < up->lines[l].size(); ++p)
                if (up->lines[l][p] == id) {
                    *sec = up.get();
                    *line = l;
                    *pos = p;
                    return true;
                }
    return false;
}

void Save();

// A divider's handle: the paned's child that is neither of the two rows.
GtkWidget* HandleOf(GtkWidget* paned) {
    GtkWidget* a = gtk_paned_get_start_child(GTK_PANED(paned));
    GtkWidget* b = gtk_paned_get_end_child(GTK_PANED(paned));
    for (GtkWidget* c = gtk_widget_get_first_child(paned); c; c = gtk_widget_get_next_sibling(c))
        if (c != a && c != b) return c;
    return nullptr;
}

// The divider moves only in Rearrange mode.
void SetDividersMovable(bool on) {
    for (GtkWidget* p : g_paneds)
        if (GtkWidget* h = HandleOf(p)) gtk_widget_set_can_target(h, on);
}

gboolean SaveSoon(gpointer) {
    g_saveTimer = 0;
    Save();
    return G_SOURCE_REMOVE;
}

// The split is kept as a share of the pair's full width: the width changes with the window, the share
// does not. The full width, not GTK's max-position: that one is the width less the right-hand row's
// minimum width, which differs from row to row, so the same share landed a few pixels apart in
// neighbouring pairs and the dividers never lined up.
int PanedWidth(GObject* paned) { return gtk_widget_get_width(GTK_WIDGET(paned)); }

void ApplyRatio(GObject* paned, double r) {
    const int w = PanedWidth(paned);
    if (w <= 0) return;
    g_object_set_data(paned, "dlssnr-applying", GINT_TO_POINTER(1));
    gtk_paned_set_position(GTK_PANED(paned), int(r * w + 0.5));
    g_object_set_data(paned, "dlssnr-applying", nullptr);
}

double SavedRatio(GObject* paned) {
    const char* left = static_cast<const char*>(g_object_get_data(paned, "dlssnr-left"));
    if (left) {
        auto it = g_ratio.find(left);
        if (it != g_ratio.end()) return it->second;
    }
    return 0.5;
}

// Width changed (max-position follows it): put the divider back at its share.
void OnPanedMax(GObject* paned, GParamSpec*, gpointer) { ApplyRatio(paned, SavedRatio(paned)); }

void OnPanedMoved(GObject* paned, GParamSpec*, gpointer) {
    if (!g_editing || g_object_get_data(paned, "dlssnr-applying")) return;
    const int w = PanedWidth(paned);
    const char* left = static_cast<const char*>(g_object_get_data(paned, "dlssnr-left"));
    if (w <= 0 || !left) return;
    const int pos = gtk_paned_get_position(GTK_PANED(paned));
    double r = double(pos) / double(w);
    // Magnetic, in pixels: within 12 px of another divider (at the same x on screen) or of a neat split,
    // it snaps there, so dividers stacked in one card line up exactly. Further away it moves freely.
    {
        double bestX = -1.0, bestD = 12.0;
        const auto consider = [&](double x) {
            const double d = x > pos ? x - pos : pos - x;
            if (d < bestD) { bestD = d; bestX = x; }
        };
        for (GtkWidget* o : g_paneds) {
            if (o == GTK_WIDGET(paned) || !gtk_widget_get_mapped(o)) continue;
            // The other divider's x, in this pair's coordinates: right for any width or indent.
            graphene_point_t in = GRAPHENE_POINT_INIT(float(gtk_paned_get_position(GTK_PANED(o))), 0.0f);
            graphene_point_t out;
            if (gtk_widget_compute_point(o, GTK_WIDGET(paned), &in, &out)) consider(out.x);
        }
        for (double c : {0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0, 0.75}) consider(c * w);
        if (bestX >= 0.0) {
            const int snapped = int(bestX + 0.5);
            if (snapped != pos) {
                g_object_set_data(paned, "dlssnr-applying", GINT_TO_POINTER(1));
                gtk_paned_set_position(GTK_PANED(paned), snapped);
                g_object_set_data(paned, "dlssnr-applying", nullptr);
            }
            r = double(snapped) / double(w);
        }
    }
    r = r < 0.15 ? 0.15 : (r > 0.85 ? 0.85 : r);
    g_ratio[left] = r;
    if (g_saveTimer) g_source_remove(g_saveTimer);
    g_saveTimer = g_timeout_add(400, SaveSoon, nullptr);
}

// A divider leaves the list the moment it goes away, so nothing ever walks a destroyed one. (It was
// cleared once per RebuildAll, which rebuilds twice: the second pass destroyed the first pass's
// dividers and left them listed, and the next drag or pencil click touched freed memory.)
void ForgetPaned(GtkWidget* pane) {
    g_paneds.erase(std::remove(g_paneds.begin(), g_paneds.end(), pane), g_paneds.end());
}

void OnPanedDestroy(GtkWidget* pane, gpointer) { ForgetPaned(pane); }

// Take a pair holder apart: its two rows out (held by the caller), its divider forgotten and silenced,
// then the holder out of the list.
void DismantleHolder(GtkWidget* list, GtkWidget* holder, std::vector<GtkWidget*>& held) {
    GtkWidget* pane = gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(holder));
    if (pane && GTK_IS_PANED(pane)) {
        g_signal_handlers_disconnect_by_func(pane, (gpointer)OnPanedMax, nullptr);
        g_signal_handlers_disconnect_by_func(pane, (gpointer)OnPanedMoved, nullptr);
        ForgetPaned(pane);
        // Each half is a one-row list (libadwaita rows belong in a GtkListBox).
        for (GtkWidget* half : {gtk_paned_get_start_child(GTK_PANED(pane)), gtk_paned_get_end_child(GTK_PANED(pane))}) {
            if (!half || !GTK_IS_LIST_BOX(half)) continue;
            for (GtkWidget* r = gtk_widget_get_first_child(half); r;) {
                GtkWidget* rn = gtk_widget_get_next_sibling(r);
                if (GTK_IS_LIST_BOX_ROW(r)) {
                    g_object_ref(r);
                    held.push_back(r);
                    gtk_list_box_remove(GTK_LIST_BOX(half), r);
                }
                r = rn;
            }
        }
    }
    gtk_list_box_remove(GTK_LIST_BOX(list), holder);
}

// Put the section's rows into its list as its lines say.
void Rebuild(Sec& sec) {
    std::vector<GtkWidget*> held;
    // Every row that will live here, taken out of wherever it is now.
    for (const auto& line : sec.lines)
        for (const std::string& id : line) {
            auto it = g_rows.find(id);
            if (it == g_rows.end()) continue;
            GtkWidget* row = it->second;
            g_object_ref(row);
            held.push_back(row);
            GtkWidget* parent = gtk_widget_get_parent(row);
            if (parent && GTK_IS_LIST_BOX(parent)) gtk_list_box_remove(GTK_LIST_BOX(parent), row);
        }
    // What is left in this list: pair holders, now empty or holding rows that moved elsewhere (those
    // were taken out above when their own section was rebuilt first, or are taken out now).
    for (GtkWidget* c = gtk_widget_get_first_child(sec.list); c;) {
        GtkWidget* next = gtk_widget_get_next_sibling(c);
        if (GTK_IS_LIST_BOX_ROW(c) && g_idOf.find(c) == g_idOf.end()) DismantleHolder(sec.list, c, held);
        c = next;
    }
    for (const auto& line : sec.lines) {
        std::vector<GtkWidget*> rows;
        for (const std::string& id : line) {
            auto it = g_rows.find(id);
            if (it != g_rows.end()) rows.push_back(it->second);
        }
        if (rows.empty()) continue;
        if (rows.size() == 1) {
            gtk_widget_remove_css_class(rows[0], "pair-left");
            gtk_widget_remove_css_class(rows[0], "pair-right");
            gtk_widget_set_hexpand(rows[0], FALSE);
            gtk_list_box_append(GTK_LIST_BOX(sec.list), rows[0]);
            continue;
        }
        GtkWidget* holder = gtk_list_box_row_new();
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(holder), FALSE);
        gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(holder), FALSE);
        gtk_widget_set_focusable(holder, FALSE);
        gtk_widget_add_css_class(holder, "pairrow");
        // A divider between the two, which Rearrange mode lets the user drag.
        GtkWidget* pane = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_paned_set_wide_handle(GTK_PANED(pane), TRUE);
        gtk_paned_set_shrink_start_child(GTK_PANED(pane), FALSE);
        gtk_paned_set_shrink_end_child(GTK_PANED(pane), FALSE);
        gtk_paned_set_resize_start_child(GTK_PANED(pane), TRUE);
        gtk_paned_set_resize_end_child(GTK_PANED(pane), TRUE);
        gtk_widget_add_css_class(pane, "pairpane");
        for (size_t k = 0; k < rows.size(); ++k) {
            gtk_widget_set_hexpand(rows[k], TRUE);
            gtk_widget_add_css_class(rows[k], k == 0 ? "pair-left" : "pair-right");
            gtk_widget_remove_css_class(rows[k], k == 0 ? "pair-right" : "pair-left");
        }
        for (size_t k = 0; k < 2; ++k) {
            GtkWidget* half = gtk_list_box_new();
            gtk_list_box_set_selection_mode(GTK_LIST_BOX(half), GTK_SELECTION_NONE);
            gtk_widget_add_css_class(half, "pairlist");
            // The section's colour bar goes on the half, which is always the pair's full height; on the
            // row it stopped where a shorter row ended (two rows in a pair rarely wrap to the same height).
            {
                char** classes = gtk_widget_get_css_classes(rows[k]);
                for (char** c = classes; c && *c; ++c)
                    if (g_str_has_prefix(*c, "cat-")) gtk_widget_add_css_class(half, *c);
                g_strfreev(classes);
            }
            gtk_list_box_append(GTK_LIST_BOX(half), rows[k]);
            if (k == 0) gtk_paned_set_start_child(GTK_PANED(pane), half);
            else gtk_paned_set_end_child(GTK_PANED(pane), half);
        }
        g_signal_connect(pane, "destroy", G_CALLBACK(OnPanedDestroy), nullptr);
        g_object_set_data_full(G_OBJECT(pane), "dlssnr-left", g_strdup(line[0].c_str()), g_free);
        g_signal_connect(pane, "notify::max-position", G_CALLBACK(OnPanedMax), nullptr);
        g_signal_connect(pane, "notify::position", G_CALLBACK(OnPanedMoved), nullptr);
        g_paneds.push_back(pane);
        if (GtkWidget* h = HandleOf(pane)) gtk_widget_set_can_target(h, g_editing);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(holder), pane);
        gtk_list_box_append(GTK_LIST_BOX(sec.list), holder);
    }
    for (GtkWidget* r : held) g_object_unref(r);
}

// A section whose rows have all been moved elsewhere is only its title and description: hidden, except in
// Rearrange mode, where it stays so rows can be dropped back on its title.
void UpdateEmptySections() {
    for (auto& up : g_secs) {
        GtkWidget* box = up->list ? gtk_widget_get_parent(up->list) : nullptr;
        if (!box) continue;
        bool empty = true;
        for (const auto& line : up->lines)
            if (!line.empty()) { empty = false; break; }
        gtk_widget_set_visible(box, !empty || g_editing);
        if (empty) gtk_widget_add_css_class(box, "section-empty");
        else gtk_widget_remove_css_class(box, "section-empty");
    }
}

void RebuildAll() {
    // Two passes: the first takes every row out of every holder, the second places them. A row that
    // moved between sections is then never left inside the other section's holder.
    for (auto& up : g_secs) Rebuild(*up);
    for (auto& up : g_secs) Rebuild(*up);
    UpdateEmptySections();
}

void Save() {
    const std::string path = Path();
    MakeDirs(Dirname(path));
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "# DLSS5-NR-VKLayer Enhanced: the window's layout (Rearrange mode). Delete this file to reset.\n";
    for (auto& up : g_secs) {
        out << "section " << up->key << "\n";
        for (const auto& line : up->lines) {
            out << "  ";
            for (size_t k = 0; k < line.size(); ++k) out << (k ? "\t" : "") << line[k];
            if (line.size() == 2) {
                auto it = g_ratio.find(line[0]);
                if (it != g_ratio.end()) {
                    char buf[32];
                    g_ascii_formatd(buf, sizeof(buf), "%.3f", it->second);
                    out << "\t@" << buf;
                }
            }
            out << "\n";
        }
    }
}

void Load() {
    std::ifstream in(Path());
    if (!in) return;
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> file;
    std::vector<std::string> order;
    std::string cur, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("section ", 0) == 0) {
            cur = line.substr(8);
            if (!file.count(cur)) order.push_back(cur);
            file[cur];
            continue;
        }
        if (cur.empty() || line.rfind("  ", 0) != 0) continue;
        std::vector<std::string> ids;
        size_t b = 2;
        while (b <= line.size()) {
            const size_t t = line.find('\t', b);
            const std::string id = line.substr(b, t == std::string::npos ? std::string::npos : t - b);
            if (!id.empty() && id[0] == '@') {
                if (!ids.empty()) {
                    const double r = g_ascii_strtod(id.c_str() + 1, nullptr);
                    if (r >= 0.15 && r <= 0.85) g_ratio[ids[0]] = r;
                }
            } else if (!id.empty()) {
                ids.push_back(id);
            }
            if (t == std::string::npos) break;
            b = t + 1;
        }
        if (!ids.empty()) file[cur].push_back(ids);
    }
    std::set<std::string> used;
    for (const std::string& key : order) {
        auto it = g_secByKey.find(key);
        if (it == g_secByKey.end()) continue;
        Sec* sec = it->second;
        sec->lines.clear();
        for (const auto& l : file[key]) {
            std::vector<std::string> keep;
            for (const std::string& id : l)
                if (g_rows.count(id) && !used.count(id) && keep.size() < 2) {
                    keep.push_back(id);
                    used.insert(id);
                }
            if (!keep.empty()) sec->lines.push_back(keep);
        }
    }
    // Everything else: in its own section, after what the file placed there.
    for (auto& up : g_secs) {
        const bool inFile = file.count(up->key) != 0;
        if (!inFile) up->lines.clear();
        for (const std::string& id : up->defaults)
            if (!used.count(id)) {
                up->lines.push_back({id});
                used.insert(id);
            }
    }
    RebuildAll();
}

void Reset() {
    g_remove(Path().c_str());
    g_ratio.clear();
    for (auto& up : g_secs) {
        up->lines.clear();
        for (const std::string& id : up->defaults) up->lines.push_back({id});
    }
    RebuildAll();
}

// The drop zones on a row: its left and right quarter put the dragged row beside it, the rest above or
// below it.
enum Zone { Before, After, Left, Right };
Zone ZoneAt(GtkWidget* row, double x, double y) {
    const double w = gtk_widget_get_width(row), h = gtk_widget_get_height(row);
    if (x < w * 0.25) return Left;
    if (x > w * 0.75) return Right;
    return y < h * 0.5 ? Before : After;
}

void ClearHint(GtkWidget* row) {
    for (const char* c : {"drop-before", "drop-after", "drop-left", "drop-right"}) gtk_widget_remove_css_class(row, c);
}

// What a dragged row carries: its id in a type of this app's own. As a plain string, a text box it was
// dropped on (the chiaki-ng size, the runner path) took it as typed text.
struct RowId {
    char* id;
};
GType RowIdType() {
    static const GType type = g_boxed_type_register_static(
        "DlssnrLayoutRowId",
        [](gpointer p) -> gpointer { return new RowId{g_strdup(static_cast<RowId*>(p)->id)}; },
        [](gpointer p) {
            g_free(static_cast<RowId*>(p)->id);
            delete static_cast<RowId*>(p);
        });
    return type;
}
// The id a drop carries, or nullptr when it is not a row of this window.
const char* DroppedId(const GValue* value) {
    if (!G_VALUE_HOLDS(value, RowIdType())) return nullptr;
    auto* r = static_cast<RowId*>(g_value_get_boxed(value));
    return r ? r->id : nullptr;
}

GdkContentProvider* OnDragPrepare(GtkDragSource*, double x, double y, gpointer row) {
    if (!g_editing) return nullptr;
    auto it = g_idOf.find(GTK_WIDGET(row));
    if (it == g_idOf.end()) return nullptr;
    g_dragId = it->second;
    g_hotX = x;
    g_hotY = y;
    RowId id{const_cast<char*>(it->second.c_str())};
    return gdk_content_provider_new_typed(RowIdType(), &id);  // copied by the provider
}

// The drag image: a small chip with the row's name. A picture of the whole row was nearly the card's
// width and covered the very place being aimed at.
GdkTexture* ChipTexture(const std::string& text) {
    const double pad = 12.0, h = 30.0;
    cairo_surface_t* probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t* pc = cairo_create(probe);
    cairo_select_font_face(pc, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, 13.0);
    cairo_text_extents_t te;
    cairo_text_extents(pc, text.c_str(), &te);
    cairo_destroy(pc);
    cairo_surface_destroy(probe);
    const int w = int(std::min(360.0, te.x_advance + pad * 2.0 + 14.0));
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, int(h));
    cairo_t* cr = cairo_create(surf);
    const double r = h / 2.0;
    cairo_new_path(cr);
    cairo_arc(cr, r, r, r, G_PI * 0.5, G_PI * 1.5);
    cairo_arc(cr, w - r, r, r, G_PI * 1.5, G_PI * 2.5);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 0.21, 0.52, 0.89, 0.92);  // libadwaita's accent blue
    cairo_fill(cr);
    // A grip: three dots on the left.
    cairo_set_source_rgba(cr, 1, 1, 1, 0.8);
    for (int k = 0; k < 3; ++k) {
        cairo_new_path(cr);
        cairo_arc(cr, pad, 9.0 + k * 6.0, 1.6, 0, 2 * G_PI);
        cairo_fill(cr);
    }
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13.0);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, pad + 10.0, h / 2.0 - te.height / 2.0 - te.y_bearing);
    cairo_show_text(cr, text.c_str());
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    GBytes* bytes = g_bytes_new(cairo_image_surface_get_data(surf), gsize(stride) * gsize(h));
    GdkTexture* tex = gdk_memory_texture_new(w, int(h), GDK_MEMORY_DEFAULT, bytes, gsize(stride));
    g_bytes_unref(bytes);
    cairo_surface_destroy(surf);
    return tex;
}

void OnDragBegin(GtkDragSource* src, GdkDrag*, gpointer row) {
    std::string name = g_dragId;
    const size_t sep = name.rfind("::");
    if (sep != std::string::npos) name = name.substr(sep + 2);
    if (!name.empty() && name[0] == '#') name = "Graph";
    GdkTexture* tex = ChipTexture(name);
    gtk_drag_source_set_icon(src, GDK_PAINTABLE(tex), 8, 15);
    g_object_unref(tex);
    gtk_widget_add_css_class(GTK_WIDGET(row), "dragging");
    // Everything holds still while a row is in the air.
    if (GtkRoot* root = gtk_widget_get_root(GTK_WIDGET(row))) gtk_widget_add_css_class(GTK_WIDGET(root), "layout-dragging");
}

void OnDragEnd(GtkDragSource*, GdkDrag*, gboolean, gpointer row) {
    gtk_widget_remove_css_class(GTK_WIDGET(row), "dragging");
    if (GtkRoot* root = gtk_widget_get_root(GTK_WIDGET(row))) gtk_widget_remove_css_class(GTK_WIDGET(root), "layout-dragging");
    g_dragId.clear();
}

GdkDragAction OnDropMotion(GtkDropTarget*, double x, double y, gpointer row) {
    ClearHint(GTK_WIDGET(row));
    if (!g_editing) return GdkDragAction(0);
    static const char* const kHint[] = {"drop-before", "drop-after", "drop-left", "drop-right"};
    gtk_widget_add_css_class(GTK_WIDGET(row), kHint[ZoneAt(GTK_WIDGET(row), x, y)]);
    return GDK_ACTION_MOVE;
}

void OnDropLeave(GtkDropTarget*, gpointer row) { ClearHint(GTK_WIDGET(row)); }

gboolean OnDrop(GtkDropTarget*, const GValue* value, double x, double y, gpointer rowp) {
    GtkWidget* row = GTK_WIDGET(rowp);
    ClearHint(row);
    const char* id = DroppedId(value);
    if (!g_editing || !id) return FALSE;
    const std::string dragged = id;
    auto tit = g_idOf.find(row);
    if (tit == g_idOf.end() || dragged == tit->second || !g_rows.count(dragged)) return FALSE;
    const std::string target = tit->second;
    const Zone zone = ZoneAt(row, x, y);

    Sec* from = nullptr;
    size_t fl = 0, fp = 0;
    if (!Find(dragged, &from, &fl, &fp)) return FALSE;
    from->lines[fl].erase(from->lines[fl].begin() + long(fp));
    if (from->lines[fl].empty()) from->lines.erase(from->lines.begin() + long(fl));

    Sec* to = nullptr;
    size_t tl = 0, tp = 0;
    if (!Find(target, &to, &tl, &tp)) return FALSE;
    if ((zone == Left || zone == Right) && to->lines[tl].size() < 2) {
        auto& l = to->lines[tl];
        l.insert(zone == Left ? l.begin() : l.end(), dragged);
    } else {
        // Beside a row that already has a partner is above or below that line instead.
        const bool before = zone == Before || zone == Left;
        to->lines.insert(to->lines.begin() + long(before ? tl : tl + 1), std::vector<std::string>{dragged});
    }
    RebuildAll();
    Save();
    return TRUE;
}

// A row dropped on a section's title or description goes to the end of that section.
gboolean OnSectionDrop(GtkDropTarget*, const GValue* value, double, double, gpointer keyp) {
    const char* id = DroppedId(value);
    if (!g_editing || !id) return FALSE;
    const std::string dragged = id;
    auto sit = g_secByKey.find(static_cast<const char*>(keyp));
    if (sit == g_secByKey.end() || !g_rows.count(dragged)) return FALSE;
    Sec* from = nullptr;
    size_t fl = 0, fp = 0;
    if (!Find(dragged, &from, &fl, &fp)) return FALSE;
    from->lines[fl].erase(from->lines[fl].begin() + long(fp));
    if (from->lines[fl].empty()) from->lines.erase(from->lines.begin() + long(fl));
    sit->second->lines.push_back({dragged});
    RebuildAll();
    Save();
    return TRUE;
}

GdkDragAction OnSectionMotion(GtkDropTarget*, double, double, gpointer head) {
    if (!g_editing) return GdkDragAction(0);
    gtk_widget_add_css_class(GTK_WIDGET(head), "drop-section");
    return GDK_ACTION_MOVE;
}

void OnSectionLeave(GtkDropTarget*, gpointer head) { gtk_widget_remove_css_class(GTK_WIDGET(head), "drop-section"); }

// The section's title and description take drops for the end of the section. Called by AddSection.
void RegisterSectionHead(GtkWidget* head, const std::string& key) {
    GtkDropTarget* dt = gtk_drop_target_new(RowIdType(), GDK_ACTION_MOVE);
    char* k = g_strdup(key.c_str());
    g_object_set_data_full(G_OBJECT(head), "dlssnr-section", k, g_free);
    g_signal_connect(dt, "motion", G_CALLBACK(OnSectionMotion), head);
    g_signal_connect(dt, "leave", G_CALLBACK(OnSectionLeave), head);
    g_signal_connect(dt, "drop", G_CALLBACK(OnSectionDrop), k);
    gtk_widget_add_controller(head, GTK_EVENT_CONTROLLER(dt));
}

// Called for every row as it is added to a section.
void Register(const Section& s, GtkWidget* row) {
    if (s.key.empty()) return;
    Sec* sec = SecOf(s.key, s.list);
    std::string local;
    if (ADW_IS_PREFERENCES_ROW(row)) {
        const char* t = adw_preferences_row_get_title(ADW_PREFERENCES_ROW(row));
        if (t && *t) local = t;
    }
    if (local.empty()) local = "#" + std::to_string(sec->defaults.size());
    std::string id = s.key + "::" + local;
    for (int n = 2; g_rows.count(id); ++n) id = s.key + "::" + local + " (" + std::to_string(n) + ")";
    g_rows[id] = row;
    g_idOf[row] = id;
    sec->defaults.push_back(id);
    sec->lines.push_back({id});

    GtkDragSource* src = gtk_drag_source_new();
    gtk_drag_source_set_actions(src, GDK_ACTION_MOVE);
    g_signal_connect(src, "prepare", G_CALLBACK(OnDragPrepare), row);
    g_signal_connect(src, "drag-begin", G_CALLBACK(OnDragBegin), row);
    g_signal_connect(src, "drag-end", G_CALLBACK(OnDragEnd), row);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(src));
    GtkDropTarget* dt = gtk_drop_target_new(RowIdType(), GDK_ACTION_MOVE);
    g_signal_connect(dt, "motion", G_CALLBACK(OnDropMotion), row);
    g_signal_connect(dt, "leave", G_CALLBACK(OnDropLeave), row);
    g_signal_connect(dt, "drop", G_CALLBACK(OnDrop), row);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(dt));
}

}  // namespace layout

GtkWidget* AddPage(GtkWidget* stack, const char* name, const char* title, const char* icon) {
    GtkWidget* col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 22);
    gtk_widget_set_margin_start(col, 18);
    gtk_widget_set_margin_end(col, 18);
    gtk_widget_set_margin_top(col, 12);
    gtk_widget_set_margin_bottom(col, 24);
    GtkWidget* clamp = adw_clamp_new();
    adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 980);
    adw_clamp_set_child(ADW_CLAMP(clamp), col);
    GtkWidget* scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), clamp);
    gtk_widget_set_vexpand(scroll, TRUE);
    adw_view_stack_add_titled_with_icon(ADW_VIEW_STACK(stack), scroll, name, title, icon);
    g_object_set_data_full(G_OBJECT(col), "dlssnr-page", g_strdup(name), g_free);
    return col;
}

GtkWidget* Dim(const char* text, bool caption = false) {
    GtkWidget* l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_widget_add_css_class(l, "dim-label");
    if (caption) gtk_widget_add_css_class(l, "caption");
    return l;
}

// ── the settings list, for ENV_MOD ──────────────────────────────────────────────────────────────
// Every saved setting the window shows, recorded as its row is built: the config.ini key, where it sits
// (page/section), its title and help, what kind of value it takes and the range or choices. Written to
// settings-schema.json in the config folder each time the window starts, so ENV_MOD can give each game
// profile an editor for all of it -- in-game keys included -- that follows this window without a second
// list to keep in step. ENV_MOD only reads it.
struct SchemaRow {
    std::string key, section, title, help, kind;
    double lo = 0, hi = 0, step = 0;
    bool flip = false;   // the saved value is the inverse of the switch
    uint32_t bit = 0;    // per-pass rows: the override bit
    std::vector<std::string> options;
};
std::vector<SchemaRow> g_schema, g_passSchema;
std::string g_schemaSection;  // "page/section" of the section being built

void SchemaAdd(Field field, const char* kind, const char* title, const char* help, double lo = 0, double hi = 0,
               double step = 0, const std::vector<const char*>* options = nullptr, bool guiInvert = false) {
    const SettingEntry* e = nullptr;
    for (const SettingEntry& x : kSettings)
        if (x.field == field) e = &x;
    if (!e) return;  // shown, but not a saved setting
    for (const SchemaRow& r : g_schema)
        if (r.key == e->key) return;  // the first place a setting appears is where it is described
    SchemaRow r;
    r.key = e->key;
    r.section = g_schemaSection;
    r.title = title ? title : "";
    r.help = help ? help : "";
    r.kind = kind;
    r.lo = lo;
    r.hi = hi;
    r.step = step;
    r.flip = guiInvert != e->invert;
    if (options)
        for (const char* o : *options)
            if (o) r.options.push_back(o);
    g_schema.push_back(std::move(r));
}

// A small theme icon before each section's coloured dot, by the section's title (only for the look).
// Symbolic names that Adwaita has, so every icon theme falls back to something.
const char* SectionIcon(const std::string& title) {
    static const std::unordered_map<std::string, const char*> kIcons = {
        {"Appearance", "applications-graphics"}, {"Auto-inject", "media-playback-start"},
        {"Behaviour", "emblem-system"}, {"Capture", "camera-photo"}, {"Color", "color-select"},
        {"Compare", "view-dual"}, {"Composition", "insert-image"}, {"Cost", "battery-full-charging"},
        {"Defaults", "preferences-other"}, {"ENV_MOD", "applications-utilities"},
        {"Frame generation", "window-new"}, {"Frame rate and pacing", "alarm"}, {"Game", "input-gaming"},
        {"In-game OSD", "dialog-information"}, {"In-game key", "input-keyboard"},
        {"Input and precision", "zoom-in"}, {"Inspect", "edit-find"}, {"Maintenance", "applications-system"},
        {"Motion", "object-flip-horizontal"}, {"NVIDIA NGX binaries", "application-x-executable"},
        {"Neural rendering", "starred"}, {"Overrides", "document-properties"}, {"Pass", "view-list"},
        {"Performance", "power-profile-performance"}, {"Runner", "system-run"},
        {"Save the current settings", "document-save"}, {"Saved profiles", "document-open"},
        {"Setup", "preferences-system"}, {"Streaming window", "video-display"},
        {"System tray and startup", "view-more"}, {"Updates", "software-update-available"},
        {"Window Identity", "view-reveal"}, {"EXPERIMENTAL", "applications-science"}};
    const auto it = kIcons.find(title);
    return it == kIcons.end() ? nullptr : it->second;
}

Section AddSection(GtkWidget* page, const char* title, const char* color, const char* description = nullptr) {
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    GtkWidget* head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(head, 4);
    GtkWidget* dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(dot, "catdot");
    gtk_widget_add_css_class(dot, (std::string("cat-") + color).c_str());
    GtkWidget* t = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(t), 0.0f);
    gtk_widget_add_css_class(t, "title-4");
    GtkWidget* meta = Dim("", true);
    gtk_widget_set_valign(meta, GTK_ALIGN_END);
    gtk_widget_set_hexpand(meta, TRUE);
    if (const char* icon = SectionIcon(title)) {
        GtkWidget* img = gtk_image_new_from_icon_name((std::string(icon) + "-symbolic").c_str());
        gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
        gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(img, "secicon");
        gtk_box_append(GTK_BOX(head), img);
    }
    gtk_box_append(GTK_BOX(head), dot);
    gtk_box_append(GTK_BOX(head), t);
    gtk_box_append(GTK_BOX(head), meta);
    gtk_box_append(GTK_BOX(box), head);
    if (description && *description) {
        GtkWidget* d = Dim(description);
        gtk_widget_set_margin_start(d, 4);
        gtk_box_append(GTK_BOX(box), d);
    }
    GtkWidget* list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "boxed-list");
    gtk_box_append(GTK_BOX(box), list);
    gtk_box_append(GTK_BOX(page), box);
    const char* pageName = static_cast<const char*>(g_object_get_data(G_OBJECT(page), "dlssnr-page"));
    const std::string key = std::string(pageName ? pageName : "?") + "/" + title;
    g_schemaSection = key;
    // In Rearrange mode the title (and the description under it) take a row for the end of the section.
    layout::RegisterSectionHead(head, key);
    if (GtkWidget* d = gtk_widget_get_next_sibling(head); d && d != list) layout::RegisterSectionHead(d, key);
    // And the list itself: an emptied section's dashed area, and the gaps between rows (rows take their
    // own drops first).
    layout::RegisterSectionHead(list, key);
    return Section{list, color, meta, key};
}

GtkWidget* Append(Section& s, GtkWidget* row) {
    gtk_widget_add_css_class(row, "secrow");
    gtk_widget_add_css_class(row, (std::string("cat-") + s.color).c_str());
    gtk_list_box_append(GTK_LIST_BOX(s.list), row);
    layout::Register(s, row);
    return row;
}

// Native Windows: a Linux-only feature stays where it is, greyed out and marked LINUX ONLY, so the
// window is the same window on both systems. No-ops on Linux.
const char* const kLinuxOnlyMarkup = "<span weight=\"bold\" foreground=\"#f6d32d\">LINUX ONLY</span>";

void LinuxOnly(Section& s) {
    if (!kNativeWindows) return;
    gtk_widget_set_sensitive(s.list, FALSE);
    gtk_label_set_markup(GTK_LABEL(s.meta), kLinuxOnlyMarkup);
    gtk_widget_remove_css_class(s.meta, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(s.meta), 1.0f);
    gtk_widget_set_tooltip_text(s.meta, "This part works on Linux only. It is kept here, greyed out, so the window "
                                        "matches the Linux one.");
}

void LinuxOnlyRow(GtkWidget* row) {
    if (!kNativeWindows || !row) return;
    gtk_widget_set_sensitive(row, FALSE);
    if (ADW_IS_SWITCH_ROW(row)) {
        // A switch for something Windows does not have shows off, whatever the Linux setting is. Its
        // handlers do not run, so the stored setting stays as it was.
        const guint notify = g_signal_lookup("notify", G_OBJECT_TYPE(row));
        g_signal_handlers_block_matched(row, G_SIGNAL_MATCH_ID, notify, 0, nullptr, nullptr, nullptr);
        adw_switch_row_set_active(ADW_SWITCH_ROW(row), FALSE);
        g_signal_handlers_unblock_matched(row, G_SIGNAL_MATCH_ID, notify, 0, nullptr, nullptr, nullptr);
    }
    GtkWidget* tag = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(tag), kLinuxOnlyMarkup);
    gtk_widget_set_valign(tag, GTK_ALIGN_CENTER);
    if (ADW_IS_ACTION_ROW(row)) adw_action_row_add_suffix(ADW_ACTION_ROW(row), tag);
    else if (ADW_IS_ENTRY_ROW(row)) adw_entry_row_add_suffix(ADW_ENTRY_ROW(row), tag);
}

std::string FirstLine(const char* text) {
    if (!text) return std::string();
    const char* nl = strchr(text, '\n');
    return nl ? std::string(text, size_t(nl - text)) : std::string(text);
}

// Title, the first line of the help as the subtitle, and the whole help as the tooltip when it says more.
GtkWidget* Titled(GtkWidget* row, const char* title, const char* help) {
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    const std::string sub = FirstLine(help);
    if (!sub.empty() && ADW_IS_ACTION_ROW(row)) adw_action_row_set_subtitle(ADW_ACTION_ROW(row), sub.c_str());
    if (help && strchr(help, '\n')) gtk_widget_set_tooltip_text(row, help);
    return row;
}

GtkWidget* ActionRow(Section& s, const char* title, const char* help = nullptr) {
    return Append(s, Titled(adw_action_row_new(), title, help));
}

Bound* Push(Bound::Kind kind, Field field, Latch latch, bool invert, GtkWidget* row) {
    A.bound.push_back(Bound{kind, field, latch, invert, row});
    Bound* b = &A.bound.back();
    A.reloading = true;
    ReloadOne(*b);
    A.reloading = false;
    return b;
}

Bound* AddBool(Section& s, const char* title, Field field, const char* help, Latch latch = Live,
               bool invert = false) {
    GtkWidget* row = Append(s, Titled(adw_switch_row_new(), title, help));
    SchemaAdd(field, "bool", title, help, 0, 1, 1, nullptr, invert);
    Bound* b = Push(Bound::Bool, field, latch, invert, row);
    g_signal_connect(row, "notify::active", G_CALLBACK(OnSwitch), b);
    return b;
}

Bound* AddSpin(Bound::Kind kind, Section& s, const char* title, Field field, double lo, double hi, double step,
               const char* help, Latch latch) {
    GtkWidget* row = adw_spin_row_new_with_range(lo, hi, step);
    adw_spin_row_set_digits(ADW_SPIN_ROW(row), kind == Bound::Float ? (step < 0.01 ? 3u : 2u) : 0u);
    Append(s, Titled(row, title, help));
    SchemaAdd(field, kind == Bound::Int ? "int" : kind == Bound::Float ? "float" : "percent", title, help, lo, hi, step);
    Bound* b = Push(kind, field, latch, false, row);
    g_signal_connect(row, "notify::value", G_CALLBACK(OnSpin), b);
    return b;
}

Bound* AddInt(Section& s, const char* title, Field field, int lo, int hi, const char* help, Latch latch = Live) {
    return AddSpin(Bound::Int, s, title, field, lo, hi, 1, help, latch);
}

Bound* AddFloat(Section& s, const char* title, Field field, double lo, double hi, double step, const char* help,
                Latch latch = Live) {
    return AddSpin(Bound::Float, s, title, field, lo, hi, step, help, latch);
}

Bound* AddPercent(Section& s, const char* title, Field field, int lo, int hi, const char* help, Latch latch = Live) {
    return AddSpin(Bound::Percent, s, title, field, lo, hi, 5, help, latch);
}

GtkStringList* Strings(const std::vector<const char*>& options) {
    GtkStringList* sl = gtk_string_list_new(nullptr);
    for (const char* o : options) gtk_string_list_append(sl, o);
    return sl;
}

GtkWidget* ComboRow(const std::vector<const char*>& options) {
    GtkWidget* row = adw_combo_row_new();
    GtkStringList* sl = Strings(options);
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(sl));
    g_object_unref(sl);
    return row;
}

Bound* AddChoice(Section& s, const char* title, Field field, const std::vector<const char*>& options,
                 const char* help, Latch latch = Live) {
    GtkWidget* row = Append(s, Titled(ComboRow(options), title, help));
    SchemaAdd(field, "choice", title, help, 0, double(options.size()) - 1, 1, &options);
    Bound* b = Push(Bound::Choice, field, latch, false, row);
    g_signal_connect(row, "notify::selected", G_CALLBACK(OnCombo), b);
    return b;
}

GtkWidget* Button(const char* label, const char* cssClass = nullptr) {
    GtkWidget* b = gtk_button_new_with_label(label);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    if (cssClass) gtk_widget_add_css_class(b, cssClass);
    return b;
}

void UpdateCompositionVisibility() {
    if (!A.hdr) return;
    const bool bypass = A.hdr->compositionBypass.load() != 0;
    for (Bound* b : A.compositionRows) gtk_widget_set_visible(b->row, !bypass);
    if (A.bypassBound) {
        // While the model runs alongside the frame the layer decides what is presented (the current
        // frame with the model's edit moved onto it, or the raw answer with DLSSNR_PIPE_RAW=1).
        const bool alongside = A.hdr->pipeline.load() != 0;
        gtk_widget_set_sensitive(A.bypassBound->row, !alongside);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(A.bypassBound->row),
                                    alongside ? "Not used while the model runs alongside the frame: the layer then "
                                                "shows the current frame with the model's edit moved onto it."
                                              : "Off: the model's raw answer is the picture. On: the answer is "
                                                "blended onto the frame under the limits below.");
    }
}

// The project logo for the top of the Info page, white or dark lettering to suit the style. Generated from
// packaging/logo/ (drawn at twice its size so it stays sharp on a HiDPI screen).
const char* const kLogoOnDark = R"logo(<svg xmlns="http://www.w3.org/2000/svg" width="2400" height="640" viewBox="0 0 1200 320">
  <defs>
    <linearGradient id="word" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff"/><stop offset="1" stop-color="#c9cfcb"/>
    </linearGradient>
    <linearGradient id="enh" x1="0" y1="0" x2="1" y2="0">
      <stop offset="0" stop-color="#a6e22e"/><stop offset="1" stop-color="#76b900"/>
    </linearGradient>
  </defs>
  <g transform="translate(32 32)">
  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#1e2721"/><stop offset="1" stop-color="#060907"/>
    </linearGradient>
    <radialGradient id="glow" cx="0.52" cy="0.5" r="0.58">
      <stop offset="0" stop-color="#76b900" stop-opacity="0.42"/><stop offset="1" stop-color="#76b900" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="fill" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#d6ff6b"/><stop offset="0.5" stop-color="#76b900"/><stop offset="1" stop-color="#3d7500"/>
    </linearGradient>
    <linearGradient id="rim" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff"/><stop offset="0.45" stop-color="#cfd4d1"/><stop offset="1" stop-color="#7d837f"/>
    </linearGradient>
    <linearGradient id="edge" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.38"/><stop offset="1" stop-color="#ffffff" stop-opacity="0.06"/>
    </linearGradient>
    <linearGradient id="shine" x1="0" y1="0" x2="0.9" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.16"/><stop offset="0.42" stop-color="#ffffff" stop-opacity="0"/>
    </linearGradient>
    <clipPath id="tile"><rect x="8" y="8" width="240" height="240" rx="56"/></clipPath>
  </defs>
  <rect x="8" y="8" width="240" height="240" rx="56" fill="url(#bg)"/>
  <g clip-path="url(#tile)">
    <rect x="8" y="8" width="240" height="240" fill="url(#glow)"/>
    <g fill="none" stroke="#76b900" stroke-opacity="0.55" stroke-width="5" stroke-linecap="round" stroke-linejoin="round">
      <path d="M 30 120 H 66"/>
      <path d="M 30 174 H 48 L 62 188"/>
      <path d="M 40 70 L 60 70 L 72 58"/>
      <path d="M 226 98 H 206 L 194 86"/>
      <path d="M 226 204 H 204 L 190 218"/>
      <path d="M 208 44 L 194 58"/>
    </g>
    <g fill="#a6e22e">
      <circle cx="30" cy="120" r="7"/><circle cx="30" cy="174" r="7"/><circle cx="40" cy="70" r="6"/>
      <circle cx="226" cy="98" r="7"/><circle cx="226" cy="204" r="7"/><circle cx="208" cy="44" r="6"/>
    </g>
    <g fill="#060907" stroke="#a6e22e" stroke-width="3">
      <circle cx="66" cy="120" r="4.5"/><circle cx="62" cy="188" r="4.5"/><circle cx="72" cy="58" r="4"/>
      <circle cx="194" cy="86" r="4.5"/><circle cx="190" cy="218" r="4.5"/><circle cx="194" cy="58" r="4"/>
    </g>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="#000000" fill-opacity="0.45" transform="translate(4 6)"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="url(#fill)" stroke="url(#rim)" stroke-width="7" stroke-linejoin="round" paint-order="stroke"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="none" stroke="#0b0f0c" stroke-opacity="0.55" stroke-width="1.5" stroke-linejoin="round"/>
    <rect x="8" y="8" width="240" height="240" fill="url(#shine)"/>
  </g>
  <rect x="9.5" y="9.5" width="237" height="237" rx="54.5" fill="none" stroke="url(#edge)" stroke-width="3"/>
  </g>
  <text x="330" y="150" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="92" font-weight="800"
        letter-spacing="-1" fill="url(#word)">DLSS5-<tspan fill="#76b900">NR</tspan>-VKLayer</text>
  <text x="334" y="214" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="46" font-weight="700"
        letter-spacing="14" fill="url(#enh)">ENHANCED</text>
  <rect x="334" y="240" width="96" height="5" rx="2.5" fill="#76b900"/>
  <text x="446" y="248" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="26" font-weight="500"
        fill="#9aa39d">Neural rendering for Vulkan games on Linux</text>
</svg>
)logo";
const char* const kLogoOnLight = R"logo(<svg xmlns="http://www.w3.org/2000/svg" width="2400" height="640" viewBox="0 0 1200 320">
  <defs>
    <linearGradient id="word" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#1f2621"/><stop offset="1" stop-color="#3a433d"/>
    </linearGradient>
    <linearGradient id="enh" x1="0" y1="0" x2="1" y2="0">
      <stop offset="0" stop-color="#5a9a00"/><stop offset="1" stop-color="#3f7a00"/>
    </linearGradient>
  </defs>
  <g transform="translate(32 32)">
  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#1e2721"/><stop offset="1" stop-color="#060907"/>
    </linearGradient>
    <radialGradient id="glow" cx="0.52" cy="0.5" r="0.58">
      <stop offset="0" stop-color="#76b900" stop-opacity="0.42"/><stop offset="1" stop-color="#76b900" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="fill" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#d6ff6b"/><stop offset="0.5" stop-color="#76b900"/><stop offset="1" stop-color="#3d7500"/>
    </linearGradient>
    <linearGradient id="rim" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff"/><stop offset="0.45" stop-color="#cfd4d1"/><stop offset="1" stop-color="#7d837f"/>
    </linearGradient>
    <linearGradient id="edge" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.38"/><stop offset="1" stop-color="#ffffff" stop-opacity="0.06"/>
    </linearGradient>
    <linearGradient id="shine" x1="0" y1="0" x2="0.9" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.16"/><stop offset="0.42" stop-color="#ffffff" stop-opacity="0"/>
    </linearGradient>
    <clipPath id="tile"><rect x="8" y="8" width="240" height="240" rx="56"/></clipPath>
  </defs>
  <rect x="8" y="8" width="240" height="240" rx="56" fill="url(#bg)"/>
  <g clip-path="url(#tile)">
    <rect x="8" y="8" width="240" height="240" fill="url(#glow)"/>
    <g fill="none" stroke="#76b900" stroke-opacity="0.55" stroke-width="5" stroke-linecap="round" stroke-linejoin="round">
      <path d="M 30 120 H 66"/>
      <path d="M 30 174 H 48 L 62 188"/>
      <path d="M 40 70 L 60 70 L 72 58"/>
      <path d="M 226 98 H 206 L 194 86"/>
      <path d="M 226 204 H 204 L 190 218"/>
      <path d="M 208 44 L 194 58"/>
    </g>
    <g fill="#a6e22e">
      <circle cx="30" cy="120" r="7"/><circle cx="30" cy="174" r="7"/><circle cx="40" cy="70" r="6"/>
      <circle cx="226" cy="98" r="7"/><circle cx="226" cy="204" r="7"/><circle cx="208" cy="44" r="6"/>
    </g>
    <g fill="#060907" stroke="#a6e22e" stroke-width="3">
      <circle cx="66" cy="120" r="4.5"/><circle cx="62" cy="188" r="4.5"/><circle cx="72" cy="58" r="4"/>
      <circle cx="194" cy="86" r="4.5"/><circle cx="190" cy="218" r="4.5"/><circle cx="194" cy="58" r="4"/>
    </g>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="#000000" fill-opacity="0.45" transform="translate(4 6)"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="url(#fill)" stroke="url(#rim)" stroke-width="7" stroke-linejoin="round" paint-order="stroke"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="none" stroke="#0b0f0c" stroke-opacity="0.55" stroke-width="1.5" stroke-linejoin="round"/>
    <rect x="8" y="8" width="240" height="240" fill="url(#shine)"/>
  </g>
  <rect x="9.5" y="9.5" width="237" height="237" rx="54.5" fill="none" stroke="url(#edge)" stroke-width="3"/>
  </g>
  <text x="330" y="150" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="92" font-weight="800"
        letter-spacing="-1" fill="url(#word)">DLSS5-<tspan fill="#76b900">NR</tspan>-VKLayer</text>
  <text x="334" y="214" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="46" font-weight="700"
        letter-spacing="14" fill="url(#enh)">ENHANCED</text>
  <rect x="334" y="240" width="96" height="5" rx="2.5" fill="#76b900"/>
  <text x="446" y="248" font-family="Inter, 'Noto Sans', 'DejaVu Sans', sans-serif" font-size="26" font-weight="500"
        fill="#5c665f">Neural rendering for Vulkan games on Linux</text>
</svg>
)logo";

// ── Info (the main page) ────────────────────────────────────────────────────────────────────────
GtkWidget* InfoRow(Section& s, const char* key) {
    GtkWidget* row = ActionRow(s, key);
    // One line: a long value (a path, the layer's message) is shortened in the middle and shown whole
    // on hover.
    GtkWidget* v = gtk_label_new("—");
    gtk_label_set_xalign(GTK_LABEL(v), 1.0f);
    gtk_label_set_single_line_mode(GTK_LABEL(v), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_width_chars(GTK_LABEL(v), 12);
    gtk_label_set_max_width_chars(GTK_LABEL(v), 70);
    gtk_widget_add_css_class(v, "info-value");
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), v);
    return v;
}

void SetText(GtkWidget* label, const std::string& text) {
    if (text == gtk_label_get_text(GTK_LABEL(label))) return;
    gtk_label_set_text(GTK_LABEL(label), text.c_str());
    gtk_widget_set_tooltip_text(label, text.size() > 30 ? text.c_str() : nullptr);
}

// ── the FPS counter ─────────────────────────────────────────────────────────────────────────────
void DrawPerfGraph(GtkDrawingArea* area, cairo_t* cr, int w, int h, gpointer) {
    const Perf& P = A.perf;
    GdkRGBA fg{0.8f, 0.8f, 0.8f, 1.0f};
    gtk_widget_get_color(GTK_WIDGET(area), &fg);

    double peak = 0.0;
    for (double v : P.history) peak = std::max(peak, v);
    // A round top: the next multiple of 30 above the peak, at least 60.
    const double top = std::max(60.0, std::ceil(peak * 1.1 / 30.0) * 30.0);
    const double padTop = 6.0, padBottom = 4.0, padLeft = 40.0, padRight = 6.0;
    const double gw = w - padLeft - padRight, gh = h - padTop - padBottom;
    if (gw <= 10 || gh <= 10) return;

    // Grid: 0, half, top, labelled on the left.
    cairo_set_line_width(cr, 1.0);
    cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 10.0);
    for (int i = 0; i <= 2; ++i) {
        const double v = top * i / 2.0;
        const double y = std::floor(padTop + gh - gh * v / top) + 0.5;
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, i == 0 ? 0.30 : 0.12);
        cairo_move_to(cr, padLeft, y);
        cairo_line_to(cr, padLeft + gw, y);
        cairo_stroke(cr);
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.55);
        const std::string t = Fmt("%.0f", v);
        cairo_move_to(cr, 4.0, y + 3.5);
        cairo_show_text(cr, t.c_str());
    }
    if (P.history.size() < 2) return;

    // Newest on the right; the full minute spans the width. Between samples the whole curve slides left
    // by the time that has passed, so it scrolls smoothly at the display's rate instead of stepping.
    const double step = gw / double(kPerfHistory - 1);
    const size_t n = P.history.size();
    double frac = 0.0;
    if (P.lastSampleUs) {
        frac = double(g_get_monotonic_time() - P.lastSampleUs) / (kPerfSampleMs * 1000.0);
        frac = frac < 0.0 ? 0.0 : (frac > 1.0 ? 1.0 : frac);
    }
    const auto X = [&](size_t i) { return padLeft + gw - (double(n - 1 - i) + frac) * step; };
    const auto Y = [&](double v) { return padTop + gh - gh * std::min(v, top) / top; };

    cairo_save(cr);
    cairo_rectangle(cr, padLeft, 0, gw, h);
    cairo_clip(cr);

    // A smooth line through the points (Catmull-Rom as Bezier curves), not straight segments.
    const auto curve = [&](const std::vector<std::pair<double, double>>& pts, bool startPath) {
        if (startPath) cairo_move_to(cr, pts[0].first, pts[0].second);
        else cairo_line_to(cr, pts[0].first, pts[0].second);
        for (size_t k = 0; k + 1 < pts.size(); ++k) {
            const auto& p0 = pts[k ? k - 1 : 0];
            const auto& p1 = pts[k];
            const auto& p2 = pts[k + 1];
            const auto& p3 = pts[k + 2 < pts.size() ? k + 2 : k + 1];
            cairo_curve_to(cr, p1.first + (p2.first - p0.first) / 6.0, p1.second + (p2.second - p0.second) / 6.0,
                           p2.first - (p3.first - p1.first) / 6.0, p2.second - (p3.second - p1.second) / 6.0,
                           p2.first, p2.second);
        }
    };

    // Only the stretches where the game was presenting; a 0 (no game, paused) is a gap, not a line.
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    size_t i = 0;
    while (i < n) {
        while (i < n && P.history[i] <= 0.0) ++i;
        const size_t a = i;
        while (i < n && P.history[i] > 0.0) ++i;
        const size_t b = i;  // [a, b) is one stretch
        if (b <= a) continue;
        std::vector<std::pair<double, double>> pts;
        for (size_t k = a; k < b; ++k) pts.emplace_back(X(k), Y(P.history[k]));
        // The newest stretch reaches the right edge at its latest value, so nothing gapes while it slides.
        if (b == n) pts.emplace_back(padLeft + gw, Y(P.history[n - 1]));
        if (pts.size() == 1) pts.emplace_back(pts[0].first + step, pts[0].second);
        cairo_new_path(cr);
        cairo_move_to(cr, pts.front().first, padTop + gh);
        curve(pts, false);
        cairo_line_to(cr, pts.back().first, padTop + gh);
        cairo_close_path(cr);
        cairo_set_source_rgba(cr, 0.20, 0.82, 0.48, 0.18);
        cairo_fill(cr);
        cairo_new_path(cr);
        curve(pts, true);
        cairo_set_source_rgba(cr, 0.20, 0.82, 0.48, 1.0);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

// Redraw the graph on every frame the display shows while a game is presenting, so the slide is smooth.
gboolean OnGraphFrame(GtkWidget* graph, GdkFrameClock*, gpointer) {
    if (A.perf.live || !A.perf.history.empty()) gtk_widget_queue_draw(graph);
    return G_SOURCE_CONTINUE;
}

// ── frame generation: what this card and this monitor can show ──
GtkWidget* g_fgFitRow = nullptr;
GtkWidget* g_warpStatusRow = nullptr;  // frame warp: what the layer says it is doing

void UpdateWarpStatus() {
    if (!g_warpStatusRow || !A.hdr) return;
    std::string text;
    const uint32_t want = A.hdr->latewarpWant.load();
    if (!A.hdr->warpOn.load() && want != 2) {
        text = want == 0 && A.hdr->helperState.load() != 0
                   ? "Off. nvngx_latewarp.dll is not in the binaries folder, so it could not run."
                   : "Off.";
    } else {
        switch (A.hdr->latewarpState.load()) {
            case 1:
                text = Fmt("Warping: the last frame turned %.2f degrees, in %.2f ms.",
                           double(BitsToFloat(A.hdr->latewarpYawBits.load())),
                           double(BitsToFloat(A.hdr->latewarpMsBits.load())));
                break;
            case 2:
                text = "Failed: NVIDIA latewarp refused to run. The helper log says why ([latewarp] lines).";
                break;
            case 3:
                text = "Paused: the cursor shows (a menu).";
                break;
            case 4:
                text = "On, but the game's layer cannot read the mouse (no X server, and not in the 'input' group).";
                break;
            case 5:
                text = "On, but nvngx_latewarp.dll is not in the binaries folder. Copy it from a Reflex 2 game you own.";
                break;
            case 6:
                text = "On, but paused while frame generation runs.";
                break;
            default:
                text = "On. Works while neural rendering is on; starts with the next frame of a running game.";
        }
    }
    adw_action_row_set_subtitle(ADW_ACTION_ROW(g_warpStatusRow), text.c_str());
}

// The most generated frames per real one the card's frame generation supports: RTX 50 (Blackwell,
// device ids 0x2B00-0x2FFF) multi-frame generation goes to 6x, RTX 40 (Ada, 0x2600-0x2AFF) to 2x.
// -1 when the card is not known (no device id saved).
int CardMaxFrameGen() {
    if (A.dxvkVendor.empty() || A.dxvkDevice.empty()) return -1;
    if (A.dxvkVendor != "10de") return 0;
    const unsigned id = unsigned(strtoul(A.dxvkDevice.c_str(), nullptr, 16));
    if (id >= 0x2B00 && id < 0x3000) return 6;
    if (id >= 0x2600 && id < 0x2B00) return 2;
    return 0;
}

// The fastest monitor connected, as the desktop runs it now.
bool FastestMonitor(std::string* name, double* hz) {
    GdkDisplay* d = gdk_display_get_default();
    if (!d) return false;
    GListModel* list = gdk_display_get_monitors(d);
    const guint n = g_list_model_get_n_items(list);
    bool found = false;
    for (guint i = 0; i < n; ++i) {
        GdkMonitor* m = GDK_MONITOR(g_list_model_get_item(list, i));
        const double rate = gdk_monitor_get_refresh_rate(m) / 1000.0;
        if (rate > *hz || !found) {
            *hz = rate;
            const char* model = gdk_monitor_get_model(m);
            const char* maker = gdk_monitor_get_manufacturer(m);
            *name = model && *model ? model : (maker && *maker ? maker : "your monitor");
            found = true;
        }
        g_object_unref(m);
    }
    return found && *hz > 1.0;
}

void UpdateFrameGenFit() {
    if (!g_fgFitRow) return;
    const int card = CardMaxFrameGen();
    std::string monitor;
    double hz = 0.0;
    const bool haveMonitor = FastestMonitor(&monitor, &hz);
    // The rate the frames come at: measured while a game runs, 60 (a PS5 stream) otherwise.
    const double fps = A.perf.live && A.perf.gameFps > 5.0 ? A.perf.gameFps : 60.0;
    const int fit = haveMonitor ? int(hz / fps + 0.02) : 0;
    std::string text;
    if (card < 0)
        text = haveMonitor ? Fmt("Your monitor (%s, %.0f Hz) fits up to %dx at %.0f fps.", monitor.c_str(), hz,
                                 fit, fps)
                           : std::string("The card and the monitor could not be read.");
    else if (card == 0)
        text = "Frame generation needs an NVIDIA RTX 40 or RTX 50 series card.";
    else if (!haveMonitor)
        text = Fmt("Your card accepts up to %dx.", card);
    else if (fit < 2)
        text = Fmt("Your card accepts up to %dx, but %s runs at %.0f Hz: not even 2x fits at %.0f fps. "
                   "Go and buy an Alienware AW3426DW (280 Hz) ;o)", card, monitor.c_str(), hz, fps);
    else if (fit < card)
        text = Fmt("Your card accepts up to %dx, but your monitor (%s, %.0f Hz) is only %dx compatible at "
                   "%.0f fps. Go and buy an Alienware AW3426DW (280 Hz) ;o)", card, monitor.c_str(), hz, fit, fps);
    else
        text = Fmt("Your card accepts up to %dx and your monitor (%s, %.0f Hz) shows it all at %.0f fps. "
                   "Nice setup!", card, monitor.c_str(), hz, fps);
    static std::string last;
    if (text == last) return;
    last = text;
    adw_action_row_set_subtitle(ADW_ACTION_ROW(g_fgFitRow), text.c_str());
}

void BuildPerf(GtkWidget* page) {
    Perf& P = A.perf;
    Section s = AddSection(page, "Performance", "green",
                           "Frames on screen, measured by the layer: the game's, plus generated ones with frame "
                           "generation on.");
    GtkWidget* fpsRow = ActionRow(s, "FPS");
    P.fpsRow = fpsRow;
    P.fpsLabel = gtk_label_new("—");
    gtk_widget_add_css_class(P.fpsLabel, "perf-big");
    gtk_label_set_xalign(GTK_LABEL(P.fpsLabel), 1.0f);
    // Under the number: "FG 2x" while frame generation is on.
    P.fgLabel = gtk_label_new("");
    gtk_widget_add_css_class(P.fgLabel, "perf-fg");
    gtk_label_set_xalign(GTK_LABEL(P.fgLabel), 1.0f);
    gtk_widget_set_visible(P.fgLabel, FALSE);
    GtkWidget* fpsBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(fpsBox, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(fpsBox), P.fpsLabel);
    gtk_box_append(GTK_BOX(fpsBox), P.fgLabel);
    adw_action_row_add_suffix(ADW_ACTION_ROW(fpsRow), fpsBox);

    GtkWidget* ftRow = ActionRow(s, "Frame time", "The average time between frames on screen.");
    P.frameTimeLabel = gtk_label_new("—");
    gtk_widget_add_css_class(P.frameTimeLabel, "perf-mid");
    adw_action_row_add_suffix(ADW_ACTION_ROW(ftRow), P.frameTimeLabel);

    GtkWidget* statsRow = ActionRow(s, "Last minute", "Lowest, average and highest FPS while the game was presenting.");
    P.statsLabel = gtk_label_new("—");
    gtk_widget_add_css_class(P.statsLabel, "info-value");
    adw_action_row_add_suffix(ADW_ACTION_ROW(statsRow), P.statsLabel);

    P.graph = gtk_drawing_area_new();
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(P.graph), 110);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(P.graph), DrawPerfGraph, nullptr, nullptr);
    gtk_widget_add_tick_callback(P.graph, OnGraphFrame, nullptr, nullptr);
    gtk_widget_set_hexpand(P.graph, TRUE);
    gtk_widget_set_margin_start(P.graph, 10);
    gtk_widget_set_margin_end(P.graph, 14);
    gtk_widget_set_margin_top(P.graph, 10);
    gtk_widget_set_margin_bottom(P.graph, 10);
    GtkWidget* graphRow = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(graphRow), FALSE);
    gtk_widget_set_focusable(graphRow, FALSE);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(graphRow), P.graph);
    gtk_widget_set_tooltip_text(graphRow, "FPS over the last minute, newest on the right.");
    Append(s, graphRow);
}

void UpdatePacing();  // the pacing card, refreshed with the FPS counter

void SamplePerf() {
    Perf& P = A.perf;
    const ShmHeader* h = A.hdr;
    const gint64 now = g_get_monotonic_time();
    bool alive = false;
    uint64_t frames = 0, gen = 0;
    if (ShmHeaderValid(h)) {
        const uint32_t pid = h->layerPid.load();
        alive = pid != 0 && PidAlive(pid) && h->layerCompositionUp.load();
        frames = ShmLoad64(h->layerFramesLo, h->layerFramesHi);
        gen = h->layerGenFrames.load();
    }
    // Gone, or restarted (either counter going backwards).
    if (!alive || (!P.window.empty() && (frames < P.window.back().frames || gen < P.window.back().gen)))
        P.window.clear();
    if (alive) {
        P.window.push_back(PerfSample{now, frames, gen});
        // Keep just over half a second: drop the oldest while the next one still spans it.
        while (P.window.size() > 2 && now - P.window[1].t >= 500000) P.window.pop_front();
    }
    P.live = false;
    P.fps = P.gameFps = P.genFps = 0.0;
    if (P.window.size() >= 2) {
        const double dt = double(now - P.window.front().t) / 1e6;
        const double df = double(frames - P.window.front().frames);
        const double dg = double(gen - P.window.front().gen);
        if (dt > 0.15) {
            P.gameFps = df / dt;
            P.genFps = dg / dt;
            P.fps = P.gameFps + P.genFps;
            P.live = df > 0.0;
        }
    }
    P.history.push_back(P.live ? P.fps : 0.0);
    while (P.history.size() > kPerfHistory) P.history.pop_front();
    P.lastSampleUs = now;
    // The graph every sample; the numbers and the rest of the cards every third, so they stay readable.
    if (++P.tick % 3 != 0) return;
    {
        const uint32_t fg = ShmHeaderValid(h) ? h->fgMode.load() : 0u;
        // Remembered while no helper runs too: the helper builds for it when it starts with FG off.
        if (fg >= 1 && fg <= 5 && h->fgLastOn.load() != fg) const_cast<ShmHeader*>(h)->fgLastOn.store(fg);
        const bool showing = P.live && P.genFps >= 0.5;
        const uint32_t fgCap = ShmHeaderValid(h) ? h->fgCap.load() : 0u;
        if (fg && alive && fgCap >= 1 && fg > fgCap) {
            SetText(P.fgLabel, Fmt("FG %ux · %ux fits the display", fg + 1, fgCap + 1));
            gtk_widget_set_visible(P.fgLabel, TRUE);
        } else if (fg && alive) {
            SetText(P.fgLabel, showing ? Fmt("FG %ux", fg + 1) : Fmt("FG %ux · waiting", fg + 1));
            gtk_widget_set_visible(P.fgLabel, TRUE);
        } else {
            gtk_widget_set_visible(P.fgLabel, FALSE);
        }
    }
    if (P.fpsRow)
        adw_action_row_set_subtitle(ADW_ACTION_ROW(P.fpsRow),
                                    P.live && P.genFps >= 0.5
                                        ? Fmt("%.0f from the game + %.0f generated", P.gameFps, P.genFps).c_str()
                                        : "");

    if (P.live) {
        SetText(P.fpsLabel, Fmt("%.0f", P.fps));
        SetText(P.frameTimeLabel, Fmt("%.2f ms", 1000.0 / P.fps));
        gtk_widget_remove_css_class(P.fpsLabel, "perf-idle");
        gtk_widget_remove_css_class(P.frameTimeLabel, "perf-idle");
    } else {
        SetText(P.fpsLabel, "—");
        SetText(P.frameTimeLabel, alive ? std::string("not presenting") : std::string("no game"));
        gtk_widget_add_css_class(P.fpsLabel, "perf-idle");
        gtk_widget_add_css_class(P.frameTimeLabel, "perf-idle");
    }
    double lo = 0.0, hi = 0.0, sum = 0.0;
    size_t count = 0;
    for (double v : P.history) {
        if (v <= 0.0) continue;
        lo = count ? std::min(lo, v) : v;
        hi = std::max(hi, v);
        sum += v;
        ++count;
    }
    SetText(P.statsLabel, count ? Fmt("min %.0f   avg %.0f   max %.0f", lo, sum / double(count), hi) : std::string("—"));
    gtk_widget_queue_draw(P.graph);
    UpdateFrameGenFit();
    UpdateWarpStatus();
    UpdatePacing();
}

// ── frame rate and pacing: the card under Performance ──────────────────────────────────────────
// The GPU's own utilisation, from NVIDIA's management library, loaded when first asked for so the
// window runs where there is none.
namespace nvml {
struct Util { unsigned int gpu, memory; };
struct Memory { unsigned long long total, free, used; };
using FnInit = int (*)();
using FnHandle = int (*)(unsigned int, void**);
using FnUtil = int (*)(void*, Util*);
using FnUint = int (*)(void*, unsigned int*);           // power (mW), power limit (mW)
using FnTemp = int (*)(void*, int, unsigned int*);      // sensor 0 = the GPU
using FnClock = int (*)(void*, int, unsigned int*);     // clock 0 = graphics (MHz)
using FnMem = int (*)(void*, Memory*);
void* g_dev = nullptr;
FnUtil g_util = nullptr;
FnUint g_power = nullptr, g_limit = nullptr;
FnTemp g_temp = nullptr;
FnClock g_clock = nullptr;
FnMem g_mem = nullptr;
bool g_tried = false;

// GPU busy %, or -1 when it cannot be read.
int GpuPercent() {
    if (!g_tried) {
        g_tried = true;
#ifdef _WIN32
        void* lib = LibOpen("nvml.dll");
        if (!lib) lib = reinterpret_cast<void*>(LoadLibraryW(L"C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll"));
#else
        void* lib = LibOpen("libnvidia-ml.so.1");
#endif
        if (!lib) return -1;
        auto init = reinterpret_cast<FnInit>(LibSym(lib, "nvmlInit_v2"));
        auto handle = reinterpret_cast<FnHandle>(LibSym(lib, "nvmlDeviceGetHandleByIndex_v2"));
        g_util = reinterpret_cast<FnUtil>(LibSym(lib, "nvmlDeviceGetUtilizationRates"));
        g_power = reinterpret_cast<FnUint>(LibSym(lib, "nvmlDeviceGetPowerUsage"));
        g_limit = reinterpret_cast<FnUint>(LibSym(lib, "nvmlDeviceGetEnforcedPowerLimit"));
        g_temp = reinterpret_cast<FnTemp>(LibSym(lib, "nvmlDeviceGetTemperature"));
        g_clock = reinterpret_cast<FnClock>(LibSym(lib, "nvmlDeviceGetClockInfo"));
        g_mem = reinterpret_cast<FnMem>(LibSym(lib, "nvmlDeviceGetMemoryInfo"));
        if (!init || !handle || !g_util || init() != 0 || handle(0, &g_dev) != 0) {
            g_dev = nullptr;
            return -1;
        }
    }
    if (!g_dev || !g_util) return -1;
    Util u{};
    return g_util(g_dev, &u) == 0 ? int(u.gpu) : -1;
}

// The rest of the card's readings; each -1 when it cannot be read. Call after GpuPercent.
struct Extra { double watts = -1, limitW = -1, tempC = -1, clockMHz = -1, vramUsedGB = -1, vramTotalGB = -1; };
Extra Read() {
    Extra e;
    if (!g_dev) return e;
    unsigned int v = 0;
    if (g_power && g_power(g_dev, &v) == 0) e.watts = v / 1000.0;
    if (g_limit && g_limit(g_dev, &v) == 0) e.limitW = v / 1000.0;
    if (g_temp && g_temp(g_dev, 0, &v) == 0) e.tempC = v;
    if (g_clock && g_clock(g_dev, 0, &v) == 0) e.clockMHz = v;
    Memory m{};
    if (g_mem && g_mem(g_dev, &m) == 0) {
        e.vramUsedGB = double(m.used) / 1073741824.0;
        e.vramTotalGB = double(m.total) / 1073741824.0;
    }
    return e;
}
}  // namespace nvml

// The processor: busy share from /proc/stat, package power from the RAPL energy counter (powercap,
// "package-0"; AMD Zen exposes it too), temperature from k10temp (AMD, Tctl) or coretemp (Intel).
// Busy and power are measured over at least a second, so the numbers settle instead of flickering.
namespace cpu {
double g_busyPct = -1, g_watts = -1;
unsigned long long g_lastIdle = 0, g_lastTotal = 0;
unsigned long long g_lastEnergy = 0, g_energyRange = 0;
gint64 g_lastUs = 0;
std::string g_energyPath, g_tempPath;
bool g_looked = false;

std::string ReadLine(const std::string& path) {
    std::ifstream in(path);
    std::string l;
    std::getline(in, l);
    return l;
}

void Find() {
    g_looked = true;
    for (int i = 0; i < 4; ++i) {
        const std::string zone = "/sys/class/powercap/intel-rapl:" + std::to_string(i);
        if (ReadLine(zone + "/name") == "package-0" && !ReadLine(zone + "/energy_uj").empty()) {
            g_energyPath = zone + "/energy_uj";
            g_energyRange = std::strtoull(ReadLine(zone + "/max_energy_range_uj").c_str(), nullptr, 10);
            break;
        }
    }
    for (int i = 0; i < 32; ++i) {
        const std::string hw = "/sys/class/hwmon/hwmon" + std::to_string(i);
        const std::string name = ReadLine(hw + "/name");
        if ((name == "k10temp" || name == "coretemp" || name == "zenpower") && Exists(hw + "/temp1_input")) {
            g_tempPath = hw + "/temp1_input";
            break;
        }
    }
}

void Sample() {
    if (!g_looked) Find();
    const gint64 now = g_get_monotonic_time();
    if (g_lastUs && now - g_lastUs < 1000000) return;
#ifdef _WIN32
    // GetSystemTimes: kernel time includes idle time.
    unsigned long long idle = 0, total = 0;
    {
        FILETIME fi{}, fk{}, fu{};
        if (!GetSystemTimes(&fi, &fk, &fu)) return;
        auto u64 = [](const FILETIME& f) { return (unsigned long long)f.dwHighDateTime << 32 | f.dwLowDateTime; };
        idle = u64(fi);
        total = u64(fk) + u64(fu);
    }
#else
    // cpu  user nice system idle iowait irq softirq steal
    unsigned long long v[8] = {};
    {
        std::ifstream st("/proc/stat");
        std::string label;
        st >> label;
        for (auto& x : v) st >> x;
    }
    const unsigned long long idle = v[3] + v[4];
    unsigned long long total = 0;
    for (auto x : v) total += x;
#endif
    unsigned long long energy = 0;
    if (!g_energyPath.empty()) energy = std::strtoull(ReadLine(g_energyPath).c_str(), nullptr, 10);
    if (g_lastUs) {
        const double dt = double(now - g_lastUs) / 1e6;
        if (total > g_lastTotal)
            g_busyPct = 100.0 * (1.0 - double(idle - g_lastIdle) / double(total - g_lastTotal));
        if (!g_energyPath.empty() && dt > 0.0) {
            unsigned long long d = energy >= g_lastEnergy ? energy - g_lastEnergy
                                                          : (g_energyRange ? g_energyRange - g_lastEnergy + energy : 0);
            g_watts = d ? double(d) / 1e6 / dt : g_watts;
        }
    }
    g_lastIdle = idle;
    g_lastTotal = total;
    g_lastEnergy = energy;
    g_lastUs = now;
}

double TempC() {
    if (!g_looked) Find();
    if (g_tempPath.empty()) return -1;
    const std::string t = ReadLine(g_tempPath);
    return t.empty() ? -1 : std::strtod(t.c_str(), nullptr) / 1000.0;
}
}  // namespace cpu

struct Pacing {
    GtkWidget *fpsLabel = nullptr, *lowLabel = nullptr, *holdLabel = nullptr, *skipLabel = nullptr,
              *enabledLabel = nullptr, *gauges = nullptr, *powerLabel = nullptr, *tempLabel = nullptr,
              *cardLabel = nullptr;
    // The four gauges' readings; < 0 = no reading.
    double procMs = -1, gpuPct = -1, cpuPct = -1, loadPct = -1;
};
Pacing g_pace;

void DrawGauge(cairo_t* cr, double cx, double cy, double r, double fill, const std::string& value,
               const char* label, const GdkRGBA& fg) {
    const double start = G_PI * 0.75, sweep = G_PI * 1.5;
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, 7.0);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.15);
    // A fresh path for each ring: text leaves the pen where it ended, and an arc started from there
    // draws a line to its first point (the stray lines between the gauges).
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r, start, start + sweep);
    cairo_stroke(cr);
    if (fill >= 0.0) {
        const double f = fill > 1.0 ? 1.0 : fill;
        // Green while there is room, orange past 75 %, red past 95 %.
        if (f < 0.75) cairo_set_source_rgb(cr, 0.20, 0.82, 0.48);
        else if (f < 0.95) cairo_set_source_rgb(cr, 1.00, 0.64, 0.18);
        else cairo_set_source_rgb(cr, 0.93, 0.27, 0.27);
        if (f > 0.001) {
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, r, start, start + sweep * f);
            cairo_stroke(cr);
        }
    }
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, fill >= 0.0 ? 0.95 : 0.45);
    cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13.0);
    cairo_text_extents_t te;
    cairo_text_extents(cr, value.c_str(), &te);
    cairo_move_to(cr, cx - te.width / 2 - te.x_bearing, cy - te.height / 2 - te.y_bearing);
    cairo_show_text(cr, value.c_str());
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 10.5);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.65);
    cairo_text_extents(cr, label, &te);
    cairo_move_to(cr, cx - te.width / 2 - te.x_bearing, cy + r + 14.0);
    cairo_show_text(cr, label);
}

void DrawGauges(GtkDrawingArea* area, cairo_t* cr, int w, int h, gpointer) {
    GdkRGBA fg{0.85f, 0.85f, 0.85f, 1.0f};
    gtk_widget_get_color(GTK_WIDGET(area), &fg);
    const double r = std::min(30.0, (h - 26.0) / 2.0);
    const double cy = r + 6.0;
    const double step = w / 4.0;
    const Pacing& P = g_pace;
    const auto pct = [](double v) { return v >= 0 ? Fmt("%.0f%%", v) : std::string("—"); };
    DrawGauge(cr, step * 0.5, cy, r, P.procMs >= 0 ? P.procMs / 16.7 : -1,
              P.procMs > 0 ? Fmt("%.1f", P.procMs) : std::string("—"), "Processing (ms)", fg);
    DrawGauge(cr, step * 1.5, cy, r, P.gpuPct >= 0 ? P.gpuPct / 100.0 : -1, pct(P.gpuPct), "GPU usage", fg);
    DrawGauge(cr, step * 2.5, cy, r, P.cpuPct >= 0 ? P.cpuPct / 100.0 : -1, pct(P.cpuPct), "CPU usage", fg);
    DrawGauge(cr, step * 3.5, cy, r, P.loadPct >= 0 ? P.loadPct / 100.0 : -1, pct(P.loadPct), "Load budget", fg);
}

void BuildPacing(GtkWidget* page) {
    Pacing& P = g_pace;
    Section s = AddSection(page, "Frame rate and pacing", "blue",
                           "How evenly the frames reach the screen, and how much of each frame's time the work takes.");
    GtkWidget* fpsRow = ActionRow(s, "Game fps", "The game's own frames per second, and its slowest 1%.");
    P.fpsLabel = gtk_label_new("—");
    gtk_widget_add_css_class(P.fpsLabel, "perf-mid");
    P.lowLabel = gtk_label_new("");
    gtk_widget_add_css_class(P.lowLabel, "info-value");
    adw_action_row_add_suffix(ADW_ACTION_ROW(fpsRow), P.fpsLabel);
    adw_action_row_add_suffix(ADW_ACTION_ROW(fpsRow), P.lowLabel);

    P.gauges = gtk_drawing_area_new();
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(P.gauges), 96);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(P.gauges), DrawGauges, nullptr, nullptr);
    gtk_widget_set_hexpand(P.gauges, TRUE);
    gtk_widget_set_margin_top(P.gauges, 10);
    gtk_widget_set_margin_bottom(P.gauges, 8);
    GtkWidget* gaugeRow = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(gaugeRow), FALSE);
    gtk_widget_set_focusable(gaugeRow, FALSE);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(gaugeRow), P.gauges);
    gtk_widget_set_tooltip_text(gaugeRow,
                                "Processing: the layer's time per frame, the model's round trip included.\n"
                                "GPU usage: how busy the graphics card is (NVIDIA's own reading).\n"
                                "CPU usage: how busy the processor is, all cores together.\n"
                                "Load budget: processing time as a share of the time between the game's frames; "
                                "past 100% the work is slowing the game down.");
    Append(s, gaugeRow);

    P.powerLabel = InfoRow(s, "Power");
    P.tempLabel = InfoRow(s, "Temperatures");
    P.cardLabel = InfoRow(s, "Graphics card");
    P.holdLabel = InfoRow(s, "Waiting to present");
    P.skipLabel = InfoRow(s, "Skipped frames");
    P.enabledLabel = InfoRow(s, "Enabled");
}

void UpdatePacing() {
    Pacing& P = g_pace;
    if (!P.fpsLabel) return;
    const ShmHeader* h = A.hdr;
    const bool live = A.perf.live && ShmHeaderValid(h);
    const std::string dash = "—";
    if (!live) {
        SetText(P.fpsLabel, dash);
        SetText(P.lowLabel, "");
        SetText(P.holdLabel, dash);
        P.procMs = P.loadPct = -1;
    } else {
        SetText(P.fpsLabel, Fmt("%.1f", A.perf.gameFps));
        const float p99 = BitsToFloat(h->layerFrameP99Bits.load());
        SetText(P.lowLabel, p99 > 0.0f ? Fmt("·  1%% low %.0f", 1000.0 / double(p99)) : std::string(""));
        const float hold = BitsToFloat(h->layerHoldMsBits.load());
        SetText(P.holdLabel, h->fgMode.load() && A.perf.genFps >= 0.5
                                 ? Fmt("%.2f ms before each real frame (pacing)", double(hold))
                                 : std::string("none (only with frame generation)"));
        P.procMs = double(BitsToFloat(h->layerMsBits.load()));
        P.loadPct = A.perf.gameFps > 1.0 && P.procMs > 0 ? P.procMs / (1000.0 / A.perf.gameFps) * 100.0 : -1;
    }
    P.gpuPct = double(nvml::GpuPercent());
    cpu::Sample();
    P.cpuPct = cpu::g_busyPct;
    {
        const nvml::Extra g = nvml::Read();
        std::string power;
        if (g.watts >= 0) power = g.limitW > 0 ? Fmt("GPU %.0f W of %.0f W", g.watts, g.limitW) : Fmt("GPU %.0f W", g.watts);
        if (cpu::g_watts >= 0) power += (power.empty() ? "" : "  ·  ") + Fmt("CPU %.0f W", cpu::g_watts);
        if (g.watts >= 0 && cpu::g_watts >= 0) power += Fmt("  ·  together %.0f W", g.watts + cpu::g_watts);
        SetText(P.powerLabel, power.empty() ? dash : power);
        std::string temps;
        if (g.tempC >= 0) temps = Fmt("GPU %.0f °C", g.tempC);
        const double ct = cpu::TempC();
        if (ct >= 0) temps += (temps.empty() ? "" : "  ·  ") + Fmt("CPU %.0f °C", ct);
        SetText(P.tempLabel, temps.empty() ? dash : temps);
        std::string card;
        if (g.clockMHz >= 0) card = Fmt("%.0f MHz", g.clockMHz);
        if (g.vramTotalGB > 0)
            card += (card.empty() ? "" : "  ·  ") + Fmt("VRAM %.1f of %.0f GB", g.vramUsedGB, g.vramTotalGB);
        SetText(P.cardLabel, card.empty() ? dash : card);
    }
    if (ShmHeaderValid(h)) {
        SetText(P.skipLabel, Fmt("%u without the model · %u generated skipped", h->layerPassedThrough.load(),
                                 h->layerGenSkipped.load()));
        std::string on;
        const auto add = [&](const std::string& t) { on += (on.empty() ? "" : " · ") + t; };
        if (h->enabled.load()) add("Neural rendering");
        if (h->fgMode.load()) add(Fmt("Frame generation %ux", h->fgMode.load() + 1));
        add(h->pipeline.load() ? "Alongside the frame" : "In sync");
        if (h->hdrActive.load()) add("HDR");
        if (h->compareMode.load()) add("Compare");
        SetText(P.enabledLabel, on);
    } else {
        SetText(P.skipLabel, dash);
        SetText(P.enabledLabel, dash);
    }
    gtk_widget_queue_draw(P.gauges);
}

gboolean OnPerfTick(gpointer) {
    if (!A.win) return G_SOURCE_REMOVE;
    SamplePerf();
    return G_SOURCE_CONTINUE;
}

// Decorative light only. The Info page's status card remains the source of live data.
void DrawCores(cairo_t* cr, int w, int h, double t, bool dark) {
    constexpr double tau = 6.283185307179586;
    const double gutter = (w - (h - 20) * 3.75) * .5;
    if (gutter < 38 || h < 40) return;
    const double r = std::min(gutter * .255, h * .245);
    for (int side : {-1, 1}) {
        cairo_save(cr);
        cairo_translate(cr, side < 0 ? 0 : w, h * .5);
        cairo_scale(cr, -side, 1);
        cairo_rectangle(cr, 2, -h * .43, gutter - 3, h * .86);
        cairo_clip(cr);
        auto ink = [&](double alpha) {
            cairo_set_source_rgba(cr, dark ? .60 : .17, dark ? 1 : .48, dark ? .13 : .04, alpha);
        };
        auto light = [&](double x, double y, double radius, double power) {
            auto* p = cairo_pattern_create_radial(x, y, 0, x, y, radius);
            cairo_pattern_add_color_stop_rgba(p, 0, .74, 1, .24, power);
            cairo_pattern_add_color_stop_rgba(p, .32, .36, 1, .05, power * .35);
            cairo_pattern_add_color_stop_rgba(p, 1, .24, .93, .12, 0);
            cairo_set_source(cr, p);
            cairo_pattern_destroy(p);
            cairo_rectangle(cr, x - radius, y - radius, 2 * radius, 2 * radius);
            cairo_fill(cr);
        };
        const double cx = gutter * .48;
        const double phase = t * .85 + side * .7;
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        // Parallel PCB tracks carry staggered packets toward the centre logo.
        for (int i = -4; i <= 4; ++i) {
            const double a = i * h * .082, b = i * h * .046;
            const double bend = cx + r * 1.14 - std::abs(i) * 3;
            const double len = std::abs(a - b);
            cairo_move_to(cr, 0, a);
            cairo_line_to(cr, bend, a);
            cairo_line_to(cr, bend + len, b);
            cairo_line_to(cr, gutter, b);
            ink(.22 + .1 * std::cos(i + phase));
            cairo_set_line_width(cr, .85);
            cairo_stroke(cr);
            const double x = std::fmod(t * (62 + i * 4) + (i + 5) * 89., gutter);
            const double y = len ? a + (b - a) * std::clamp((x - bend) / len, 0., 1.) : a;
            light(x, y, 10, .72);
            cairo_arc(cr, x, y, 1.45, 0, tau);
            ink(.98);
            cairo_fill(cr);
        }
        cairo_translate(cr, cx, 0);
        light(0, 0, r * 1.85, .58);
        cairo_arc(cr, 0, 0, r, 0, tau);
        cairo_set_source_rgba(cr, .02, .10, .045, dark ? .94 : .8);
        cairo_fill(cr);
        // Project a spinning, tilted sphere. Bright near-side edges stand
        // out against a dim back hemisphere, even on the light theme.
        struct Point { double x, y, z; };
        Point grid[9][14];
        const double tilt = .38 * std::sin(phase * .76);
        for (int j = 0; j < 9; ++j) {
            const double lat = (j - 4) * tau / 16;
            for (int k = 0; k < 14; ++k) {
                const double lon = k * tau / 14 + phase + j * .12;
                const double x = std::cos(lat) * std::cos(lon);
                const double y = std::sin(lat);
                const double z = std::cos(lat) * std::sin(lon);
                grid[j][k] = {r*x, r*(y*std::cos(tilt) - z*std::sin(tilt)),
                              y*std::sin(tilt) + z*std::cos(tilt)};
            }
        }
        cairo_set_line_width(cr, .85);
        for (int j = 0; j < 8; ++j) {
            for (int k = 0; k < 14; ++k) {
                const auto p = grid[j][k], q = grid[j][(k+1)%14], v = grid[j+1][k];
                const double depth = std::max(0., p.z);
                cairo_move_to(cr, q.x, q.y);
                cairo_line_to(cr, p.x, p.y);
                cairo_line_to(cr, v.x, v.y);
                ink(.13 + depth * .62);
                cairo_stroke(cr);
                if (depth > .18 && (j+k)%3 == 0) {
                    cairo_arc(cr, p.x, p.y, .6 + depth, 0, tau);
                    cairo_set_source_rgba(cr, .85, 1, .62, .96);
                    cairo_fill(cr);
                }
            }
        }
        for (int ring = 0; ring < 2; ++ring) {
            const double angle = phase * (ring ? -1.6 : 1.25);
            const double radius = r * (1.13 + .15 * ring);
            for (int n = 0; n < 3; ++n) {
                const double start = angle + n * tau / 3;
                cairo_arc(cr, 0, 0, radius, start, start + (ring ? .89 : 1.68));
                cairo_set_line_width(cr, ring ? 1.8 : 1);
                ink(ring ? .54 : .87);
                cairo_stroke(cr);
            }
            light(radius * std::cos(angle), radius * std::sin(angle), 9, 1);
        }
        cairo_restore(cr);
    }
}

struct CoreClock { gint64 last = 0; double time = 0; };

gboolean AdvanceCores(GtkWidget* area, GdkFrameClock* clock, gpointer data) {
    auto& timer = *static_cast<CoreClock*>(data);
    const gint64 now = gdk_frame_clock_get_frame_time(clock);
    if (now - timer.last < 33000) return G_SOURCE_CONTINUE;
    const auto delta = now - timer.last;
    timer.last = now;
    GtkRoot* root = gtk_widget_get_root(area);
    if (!GTK_IS_WINDOW(root) || !gtk_window_is_active(GTK_WINDOW(root)) ||
        gtk_widget_get_width(area) < 640) return G_SOURCE_CONTINUE;
    gboolean animate = TRUE;
    g_object_get(gtk_widget_get_settings(area), "gtk-enable-animations", &animate, nullptr);
    if (animate) {
        timer.time += std::min(.1, delta / 1e6);
        gtk_widget_queue_draw(area);
    }
    return G_SOURCE_CONTINUE;
}

GtkWidget* g_logo = nullptr;

// Draws whichever logo suits the current style; called again when the style switches light/dark.
void UpdateLogo() {
    if (!g_logo) return;
    const bool dark = adw_style_manager_get_dark(adw_style_manager_get_default());
    const char* svg = dark ? kLogoOnDark : kLogoOnLight;
    GBytes* bytes = g_bytes_new_static(svg, strlen(svg));
    GError* err = nullptr;
    GdkTexture* tex = gdk_texture_new_from_bytes(bytes, &err);  // SVG through gdk-pixbuf's librsvg loader
    g_bytes_unref(bytes);
    if (!tex) {
        if (err) g_error_free(err);
        gtk_widget_set_visible(g_logo, FALSE);  // no SVG loader: the page simply starts at the status card
        return;
    }
    gtk_picture_set_paintable(GTK_PICTURE(g_logo), GDK_PAINTABLE(tex));
    gtk_widget_set_visible(g_logo, TRUE);
    // The banner's background (CSS .logo-banner) follows the theme: dark behind the light lettering.
    gtk_widget_remove_css_class(g_logo, dark ? "on-light" : "on-dark");
    gtk_widget_add_css_class(g_logo, dark ? "on-dark" : "on-light");
    g_object_unref(tex);
}

void OnStyleDark(GObject*, GParamSpec*, gpointer) { UpdateLogo(); }

std::string JsonStr(const std::string& v) {
    std::string o = "\"";
    for (unsigned char c : v) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\t') o += "\\t";
        else if (c < 0x20) o += Fmt("\\u%04x", unsigned(c));
        else o += char(c);
    }
    return o + "\"";
}

std::string JsonRow(const SchemaRow& r, bool pass) {
    std::string o = "{\"" + std::string(pass ? "suffix" : "key") + "\":" + JsonStr(r.key) +
                    ",\"section\":" + JsonStr(r.section) + ",\"title\":" + JsonStr(r.title) +
                    ",\"help\":" + JsonStr(r.help) + ",\"kind\":" + JsonStr(r.kind) + ",\"min\":" +
                    FloatText(float(r.lo)) + ",\"max\":" + FloatText(float(r.hi)) + ",\"step\":" +
                    FloatText(float(r.step));
    if (r.flip) o += ",\"flip\":true";
    if (pass) o += ",\"bit\":" + std::to_string(r.bit);
    if (!r.options.empty()) {
        o += ",\"options\":[";
        for (size_t i = 0; i < r.options.size(); ++i) o += (i ? "," : "") + JsonStr(r.options[i]);
        o += "]";
    }
    return o + "}";
}

// settings-schema.json: see SchemaRow. Rewritten only when it changes.
void WriteSchema() {
    std::string o = "{\n\"version\":" + JsonStr(DLSSNR_VERSION) + ",\n\"shm_version\":" +
                    std::to_string(kShmVersion) + ",\n\"max_passes\":" + std::to_string(kMaxPasses) +
                    ",\n\"pass_key\":\"set_pass_{pass}_{suffix}\",\n\"settings\":[\n";
    for (size_t i = 0; i < g_schema.size(); ++i) o += (i ? ",\n" : "") + JsonRow(g_schema[i], false);
    o += "\n],\n\"pass_settings\":[\n";
    for (size_t i = 0; i < g_passSchema.size(); ++i) o += (i ? ",\n" : "") + JsonRow(g_passSchema[i], true);
    o += "\n],\n\"defaults\":{";
    {
        // The values a fresh header holds: what "Reset to default" in ENV_MOD goes back to.
        void* mem = calloc(1, kHeaderBytes);
        if (mem) {
            ShmHeader* d = static_cast<ShmHeader*>(mem);
            ShmInitDefaults(d);
            std::ostringstream text;
            dlssnr_cfg::WriteSettingsText(d, text);
            free(mem);
            std::istringstream in(text.str());
            std::string line;
            bool first = true;
            while (std::getline(in, line)) {
                const size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                o += (first ? "" : ",") + JsonStr(line.substr(0, eq)) + ":" + JsonStr(line.substr(eq + 1));
                first = false;
            }
        }
    }
    // A key binding is a Linux KEY_ code plus these bits; the names are the ones this window shows.
    o += "},\n\"modifiers\":{\"Ctrl\":" + std::to_string(dlssnr::kModCtrl) + ",\"Alt\":" +
         std::to_string(dlssnr::kModAlt) + ",\"Shift\":" + std::to_string(dlssnr::kModShift) + ",\"Super\":" +
         std::to_string(dlssnr::kModSuper) + "},\n\"key_names\":{";
    bool first = true;
    for (uint32_t code = 1; code < 768; ++code) {
        const char* n = dlssnr::BaseKeyNameFromCode(code);
        if (!n || !strcmp(n, "?")) continue;
        o += (first ? "" : ",") + JsonStr(std::to_string(code)) + ":" + JsonStr(n);
        first = false;
    }
    o += "},\n\"gdk_aliases\":{\"PRINT\":\"SYSRQ\",\"PRIOR\":\"PAGEUP\",\"NEXT\":\"PAGEDOWN\",\"DEADGRAVE\":\"GRAVE\","
         "\"BRACKETLEFT\":\"[\",\"BRACKETRIGHT\":\"]\",\"COMMA\":\",\",\"PERIOD\":\".\"}\n}\n";
    const std::string path = ConfigDir() + "/settings-schema.json";
    {
        std::ifstream in(path);
        std::stringstream old;
        old << in.rdbuf();
        if (in && old.str() == o) return;
    }
    MakeDirs(ConfigDir());
    std::ofstream out(path, std::ios::trunc);
    out << o;
}

void BuildInfo(GtkWidget* stack) {
    GtkWidget* page = AddPage(stack, "info", "Info", "dialog-information-symbolic");
    InfoLabels& I = A.info;

    // The logo, across the top of the main page.
    g_logo = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(g_logo), GTK_CONTENT_FIT_CONTAIN);
    gtk_picture_set_can_shrink(GTK_PICTURE(g_logo), TRUE);
    gtk_widget_set_size_request(g_logo, -1, 170);  // 150 for the logo, the rest the banner's padding
    gtk_widget_set_hexpand(g_logo, TRUE);
    gtk_widget_set_margin_top(g_logo, 4);
    gtk_widget_add_css_class(g_logo, "logo-banner");
    GtkWidget* frame = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(frame), g_logo);
    GtkWidget* cores = gtk_drawing_area_new();
    gtk_widget_set_can_target(cores, FALSE);
    gtk_widget_set_margin_top(cores, 4);
    gtk_overlay_add_overlay(GTK_OVERLAY(frame), cores);
    g_object_bind_property(g_logo, "visible", frame, "visible", G_BINDING_SYNC_CREATE);
    auto* timer = new CoreClock;
    g_object_set_data_full(G_OBJECT(cores), "clock", timer, [](gpointer p) { delete static_cast<CoreClock*>(p); });
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(cores),
        [](GtkDrawingArea*, cairo_t* cr, int w, int h, gpointer data) {
            DrawCores(cr, w, h, static_cast<CoreClock*>(data)->time,
                      adw_style_manager_get_dark(adw_style_manager_get_default()));
        }, timer, nullptr);
    gtk_widget_add_tick_callback(cores, AdvanceCores, timer, nullptr);
    gtk_box_append(GTK_BOX(page), frame);
    UpdateLogo();
    g_signal_connect(adw_style_manager_get_default(), "notify::dark", G_CALLBACK(OnStyleDark), nullptr);
    {
        // The status card: a large dot and one line, the helper's own words under it.
        GtkWidget* list = gtk_list_box_new();
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
        gtk_widget_add_css_class(list, "boxed-list");
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
        gtk_widget_set_margin_start(box, 18);
        gtk_widget_set_margin_end(box, 18);
        gtk_widget_set_margin_top(box, 16);
        gtk_widget_set_margin_bottom(box, 16);
        I.statusDot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_valign(I.statusDot, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(I.statusDot, "bigdot");
        GtkWidget* text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        I.statusBig = gtk_label_new(nullptr);
        gtk_label_set_xalign(GTK_LABEL(I.statusBig), 0.0f);
        gtk_widget_add_css_class(I.statusBig, "title-2");
        I.statusDetail = Dim("");
        gtk_box_append(GTK_BOX(text), I.statusBig);
        gtk_box_append(GTK_BOX(text), I.statusDetail);
        gtk_box_append(GTK_BOX(box), I.statusDot);
        gtk_box_append(GTK_BOX(box), text);
        GtkWidget* row = gtk_list_box_row_new();
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        gtk_list_box_append(GTK_LIST_BOX(list), row);
        gtk_box_append(GTK_BOX(page), list);
    }
    BuildPerf(page);
    BuildPacing(page);
    {
        Section s = AddSection(page, "Game", "blue");
        I.game = InfoRow(s, "Game");
        I.process = InfoRow(s, "Process");
        I.hook = InfoRow(s, "Hooked via");
        I.resolution = InfoRow(s, "Resolution");
        I.format = InfoRow(s, "Swapchain format");
        I.hdr = InfoRow(s, "HDR");
        I.layerMs = InfoRow(s, "Layer time per frame");
        I.transport = InfoRow(s, "Frame transport");
        I.composition = InfoRow(s, "Composition");
        I.layerSays = InfoRow(s, "Layer says");
    }
    {
        Section s = AddSection(page, "Neural rendering", "purple");
        I.nr = InfoRow(s, "Neural rendering");
        I.compare = InfoRow(s, "Compare");
        I.frameGen = InfoRow(s, "Frame generation");
        I.model = InfoRow(s, "Model");
        I.mode = InfoRow(s, "Mode");
        I.passes = InfoRow(s, "Passes");
        I.evalMs = InfoRow(s, "Model time");
        I.uploadMs = InfoRow(s, "Upload / readback");
        I.answers = InfoRow(s, "Answers per second");
        I.vram = InfoRow(s, "Helper VRAM");
        I.whitePoint = InfoRow(s, "Measured white");
    }
    {
        Section s = AddSection(page, "Setup", "gray");
        I.runner = InfoRow(s, "Runner");
        LinuxOnlyRow(gtk_widget_get_ancestor(I.runner, ADW_TYPE_ACTION_ROW));
        I.binaries = InfoRow(s, "NGX binaries");
        I.shm = InfoRow(s, "Shared memory");
        I.log = InfoRow(s, "Helper log");
        // The build time, so a test build can be told from the one before it at a glance.
        SetText(InfoRow(s, "Version"), DLSSNR_PRODUCT " " DLSSNR_VERSION "  -  NEW BUILD " __DATE__ " " __TIME__ " UTC");
        I.version = InfoRow(s, "Protocol");
    }
    {
        // Read only: ENV_MOD keeps the game profiles; this says which one set up the game.
        Section s = AddSection(page, "ENV_MOD", "green", "The game ENV_MOD started and the game profile it used, while that game runs.");
        LinuxOnly(s);
        I.envGame = InfoRow(s, "Game");
        I.envProfile = InfoRow(s, "Game profile");
        I.envDlss5 = InfoRow(s, "DLSS5 profile");
        I.envSettings = InfoRow(s, "Game's own settings");
        I.envTime = InfoRow(s, "Started");
    }
}

void SetDot(GtkWidget* dot, const char* state) {
    for (const char* c : {"st-active", "st-idle", "st-off", "st-bad"}) gtk_widget_remove_css_class(dot, c);
    gtk_widget_add_css_class(dot, state);
}

// The DX12/DX11 hook (dxgi.dll proxy, Windows only) rewrites %LOCALAPPDATA%\dlssnr\dx_status.txt about once
// a second while a game presents. It is used when it is fresh and names a live process.
struct DxStatus {
    bool live = false;
    uint32_t pid = 0, width = 0, height = 0;
    std::string exe, api, format;
    double fps = 0.0;
    bool chain = false, marker = true;
};

DxStatus ReadDxStatus() {
    DxStatus d;
    if (!kNativeWindows) return d;
#ifdef _WIN32
    std::ifstream in(WinDir() + "\\dx_status.txt");
    if (!in) return d;
    unsigned long long t = 0;
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "pid") d.pid = uint32_t(strtoul(v.c_str(), nullptr, 10));
        else if (k == "exe") d.exe = v;
        else if (k == "api") d.api = v;
        else if (k == "width") d.width = uint32_t(strtoul(v.c_str(), nullptr, 10));
        else if (k == "height") d.height = uint32_t(strtoul(v.c_str(), nullptr, 10));
        else if (k == "format") d.format = v;
        else if (k == "fps") d.fps = strtod(v.c_str(), nullptr);
        else if (k == "chain") d.chain = v == "1";
        else if (k == "marker") d.marker = v != "0";
        else if (k == "time") t = strtoull(v.c_str(), nullptr, 10);
    }
    const unsigned long long now = static_cast<unsigned long long>(g_get_real_time() / 1000000);
    d.live = d.pid && PidAlive(d.pid) && t + 5 >= now;
#endif
    return d;
}

std::string DxHookText(const DxStatus& d) {
    std::string s = "dxgi.dll proxy, " + d.api;
    if (d.chain) s += ", chained to the game's own dxgi.dll";
    s += d.marker ? " — hook test (green square), no neural rendering yet" : " — hook test, no neural rendering yet";
    return s;
}

// Is the game ENV_MOD started still running? The process it handed over (env_mod-run becomes the launch
// chain: systemd-inhibit, gamemoderun, umu-run, pressure-vessel, Proton) can outlive the game by minutes:
// when a game quits, Wine's own processes (wineserver, explorer.exe, services.exe ...) often stay. So the
// tree under that process counts as running only while something in it is not one of those helpers.
// Also says which helpers are left. Linux only (/proc). ENV_MOD's exit watcher uses the same list.
bool LaunchHasGame(int pid, std::string* leftovers) {
#ifdef _WIN32
    (void)pid; (void)leftovers;
    return false;
#else
    static const std::set<std::string> kHelpers = {
        // launchers and containers
        "systemd-inhibit", "powerprofilesct", "gamemoderun", "python3", "python", "umu-run", "srt-bwrap",
        "bwrap", "pv-adverb", "x86_64-linux-gn", "i386-linux-gnu-", "steam-runtime-l", "proton", "reaper",
        "sh", "bash", "dash", "env", "timeout", "sleep", "tee", "cat", "env_mod-run",
        // Wine / Proton's own
        "wineserver", "wine", "wine64", "wine-preloader", "wine64-preloade", "start.exe", "steam.exe",
        "services.exe", "winedevice.exe", "svchost.exe", "plugplay.exe", "explorer.exe", "rpcss.exe",
        "tabtip.exe", "xalia.exe", "lsass.exe", "conhost.exe", "rundll32.exe", "winemenubuilder",
        "wineboot.exe", "mscorsvw.exe", "sihost.exe", "taskhostw.exe", "cmd.exe", "winedbg", "winedbg.exe"};
    if (pid <= 0 || !Exists("/proc/" + std::to_string(pid))) return false;
    std::unordered_map<int, std::vector<int>> children;
    if (GDir* dir = g_dir_open("/proc", 0, nullptr)) {
        while (const char* name = g_dir_read_name(dir)) {
            const int p = atoi(name);
            if (p <= 0) continue;
            gchar* stat = nullptr;
            if (!g_file_get_contents(("/proc/" + std::string(name) + "/stat").c_str(), &stat, nullptr, nullptr))
                continue;
            // "pid (comm) state ppid ...": the comm may hold spaces and parentheses, so after the last ')'.
            const char* close = strrchr(stat, ')');
            int ppid = 0;
            if (close) sscanf(close + 1, " %*c %d", &ppid);
            g_free(stat);
            if (ppid > 0) children[ppid].push_back(p);
        }
        g_dir_close(dir);
    }
    std::set<std::string> left;
    std::vector<int> todo{pid};
    while (!todo.empty()) {
        const int p = todo.back();
        todo.pop_back();
        gchar* comm = nullptr;
        if (g_file_get_contents(("/proc/" + std::to_string(p) + "/comm").c_str(), &comm, nullptr, nullptr)) {
            std::string c = comm;
            g_free(comm);
            while (!c.empty() && (c.back() == '\n' || c.back() == ' ')) c.pop_back();
            if (!kHelpers.count(c)) return true;
            left.insert(c);
        }
        for (int k : children[p]) todo.push_back(k);
    }
    if (leftovers) {
        leftovers->clear();
        for (const auto& c : left)
            if ((c.size() > 4 && c.compare(c.size() - 4, 4, ".exe") == 0) || c == "wineserver")
                *leftovers += (leftovers->empty() ? "" : ", ") + c;
    }
    return false;
#endif
}

void UpdateInfo(bool mismatch, bool layerAlive, bool idle, bool active, const std::string& state, double fps,
                double answersPerSec) {
    InfoLabels& I = A.info;
    const ShmHeader* h = A.hdr;
    const char* dash = "—";

    // The status card, mirrored as the small dot in the header bar.
    const char* cls = "st-off";
    std::string big, small;
    if (!h) {
        big = "Shared memory not attached";
        small = "Not attached";
    } else if (mismatch) {
        cls = "st-bad";
        big = Fmt("Version mismatch: shared memory v%u, this build v%u", h->version.load(), kShmVersion);
        small = "Mismatch";
    } else if (active) {
        cls = "st-active";
        big = "Active";
        small = "Active";
    } else if (idle) {
        cls = "st-idle";
        big = "Idle — the game is not presenting frames";
        small = "Idle";
    } else {
        big = "Inactive — no game with the layer is running";
        small = "Inactive";
    }
    SetDot(I.statusDot, cls);
    SetText(I.statusBig, big);
    const char* color = active ? "#33d17a" : idle ? "#ffa348" : mismatch ? "#f66151" : "#9a9996";
    gtk_label_set_markup(GTK_LABEL(A.headerDot),
                         Fmt("<span foreground=\"%s\">●</span> %s", color, Escape(small).c_str()).c_str());
    SetText(I.statusDetail, mismatch ? std::string("The layer or the helper is out of date. Update them together.")
                                     : "Helper: " + state);

    SetText(I.runner, kNativeWindows        ? std::string("not used: the helper runs natively")
                      : A.runnerPath.empty() ? std::string("not set — choose one under Settings")
                                             : A.runnerPath);
    SetText(I.binaries, BinariesMissing() ? "missing — nvngx_dlssnr.dll is not in " + EffectiveBinariesDir()
                                          : "found in " + EffectiveBinariesDir());
    SetText(I.shm, A.shmPath);
    SetText(I.log, A.logPath);
    SetText(I.version, h ? Fmt("shared memory v%u, this build v%u", h->version.load(), kShmVersion) : dash);
    if (I.envGame && !kNativeWindows) {
        // dlssnr-helper apply writes launcher-game.ini beside the shared memory each time ENV_MOD starts a game.
        bool ok = false;
        std::string game, time, envProfile, dlss5, settings, fg, pid;
        for (const auto& kv : ReadIni(Dirname(A.shmPath) + "/launcher-game.ini", &ok)) {
            if (kv.first == "game") game = kv.second;
            else if (kv.first == "time") time = kv.second;
            else if (kv.first == "envmod_profile") envProfile = kv.second;
            else if (kv.first == "dlss5_profile") dlss5 = kv.second;
            else if (kv.first == "settings") settings = kv.second;
            else if (kv.first == "fg") fg = kv.second;
            else if (kv.first == "pid") pid = kv.second;
        }
        // Running: a game process is still in the launch ENV_MOD handed over (see LaunchHasGame). The first
        // minute counts as running too: the chain starts before the game does. Files from before the pid
        // was written cannot tell, so they count as ended.
        std::string leftovers;
        const int gamePid = atoi(pid.c_str());
        const bool chainAlive = ok && !game.empty() && gamePid > 0 && Exists("/proc/" + pid);
        GDateTime* started = nullptr;
        {
            GTimeZone* tz = g_time_zone_new_local();
            std::string iso = time;
            if (iso.size() > 10) iso[10] = 'T';
            started = g_date_time_new_from_iso8601(iso.c_str(), tz);
            g_time_zone_unref(tz);
        }
        const gint64 age = started ? g_get_real_time() / G_USEC_PER_SEC - g_date_time_to_unix(started) : 9999;
        if (started) g_date_time_unref(started);
        const bool running = chainAlive && (age < 60 || LaunchHasGame(gamePid, &leftovers));
        if (!running) {
            std::string last = "no game running through ENV_MOD (last: " + game + ")";
            if (chainAlive && !leftovers.empty()) last += "; Wine is still closing: " + leftovers;
            SetText(I.envGame, ok && !game.empty() ? last
                                                   : std::string("no game started through ENV_MOD since the last reboot"));
            for (GtkWidget* w : {I.envProfile, I.envDlss5, I.envSettings, I.envTime}) SetText(w, dash);
        } else {
            SetText(I.envGame, game);
            if (envProfile.empty()) SetText(I.envProfile, dash);
            else {
                gchar* base = g_path_get_basename(envProfile.c_str());
                SetText(I.envProfile, std::string(base) + (Exists(envProfile) ? "" : "  (file is gone)"));
                g_free(base);
            }
            SetText(I.envDlss5, dlss5.empty() ? std::string("none (current settings kept)") : dlss5);
            const int n = atoi(settings.c_str());
            SetText(I.envSettings, (n > 0 ? Fmt("%d settings applied", n) : std::string("none")) +
                                       (fg.empty() || fg == "keep" ? std::string() : ", frame generation " + fg));
            SetText(I.envTime, time);
        }
    }
    const DxStatus dx = ReadDxStatus();
    if (!h || mismatch) {
        if (dx.live) SetText(I.hook, DxHookText(dx));
        return;
    }

    if (layerAlive) {
        const std::string game = ShmLoadString(h->gameNameSeq, h->gameName, kNameBytes);
        SetText(I.game, game.empty() ? std::string("(unnamed)") : game);
        SetText(I.process, Fmt("pid %u", h->layerPid.load()));
        // A DX12 game reaches the Vulkan layer through DXVK/vkd3d-proton (Proton on Linux). On Windows the
        // dxgi.dll proxy may sit in the same process: NVIDIA presents Vulkan through a DXGI swapchain.
        if (dx.live && dx.pid == h->layerPid.load())
            SetText(I.hook, "Vulkan layer (implicit), plus the dxgi.dll proxy on the driver's " + dx.api +
                                " swapchain (NVIDIA presents Vulkan through DXGI)");
        else
            SetText(I.hook, kNativeWindows ? "Vulkan layer (implicit). DX12/DX11 only through DXVK/vkd3d-proton"
                                           : "Vulkan layer (implicit layer). DX12/DX11 games through Proton's DXVK/vkd3d-proton");
        const uint32_t w = h->layerWidth.load(), ht = h->layerHeight.load();
        SetText(I.resolution, w && ht ? Fmt("%u × %u", w, ht) : dash);
        const uint32_t fmt = h->layerFormat.load();
        const char* fname = VkFormatName(fmt);
        SetText(I.format, fmt ? (fname ? Fmt("%s (%u)", fname, fmt) : Fmt("VkFormat %u", fmt)) : dash);
        SetText(I.hdr, Fmt("%s, model input %s", h->hdrDetected.load() ? "HDR swapchain" : "SDR swapchain",
                           h->hdrActive.load() ? "float16 (real light)" : "8-bit"));
        const float layerMs = BitsToFloat(h->layerMsBits.load());
        SetText(I.layerMs, layerMs > 0.0f ? Fmt("%.2f ms", double(layerMs))
                                          : std::string("not measured (launch with DLSSNR_TIME=1)"));
        const uint32_t proxySeq = h->layerProxySeq.load();
        SetText(I.transport, proxySeq != 0 && proxySeq == h->proxyExportSeq.load()
                                 ? (kNativeWindows ? "Win32 handles (GPU to GPU, no copy)" : "dma-buf (GPU to GPU, no copy)")
                                                                                   : "shared memory copy");
        SetText(I.composition, h->layerCompositionUp.load() ? "up" : "not built");
        const std::string says = ShmLoadString(h->layerReasonSeq, h->layerReason, kReasonBytes);
        SetText(I.layerSays, says.empty() ? dash : says);
    } else {
        for (GtkWidget* l : {I.game, I.process, I.hook, I.resolution, I.format, I.hdr, I.layerMs, I.transport,
                             I.composition, I.layerSays})
            SetText(l, dash);
        if (dx.live) {  // a DX12/DX11 game seen only by the dxgi.dll proxy
            SetText(I.game, dx.exe);
            SetText(I.process, Fmt("pid %u", dx.pid));
            SetText(I.hook, DxHookText(dx));
            SetText(I.resolution, Fmt("%u × %u, %.0f presents per second", dx.width, dx.height, dx.fps));
            SetText(I.format, dx.format);
        }
    }

    const uint32_t key = h->toggleKey.load();
    const char* keyName = key ? dlssnr::KeyNameFromCode(key) : nullptr;
    const uint32_t ckey = h->compareKey.load();
    const char* ckeyName = ckey ? dlssnr::KeyNameFromCode(ckey) : nullptr;
    SetText(I.nr, std::string(h->enabled.load() ? "on" : "off") +
                      (keyName && *keyName ? Fmt(" (toggle key %s)", keyName) : std::string(" (no toggle key)")));
    static const char* const kCompare[] = {"off", "side by side", "wipe"};
    const uint32_t cm = h->compareMode.load();
    SetText(I.compare, std::string(cm < 3 ? kCompare[cm] : "off") +
                           (ckeyName && *ckeyName ? Fmt(" (compare key %s)", ckeyName) : std::string(" (no compare key)")));
    {
        const uint32_t fg = h->fgMode.load();
        // A streaming app is held to what the display shows (fgCap): the mode it runs, and the one chosen.
        const uint32_t cap = h->fgCap.load();
        const bool held = fg && cap >= 1 && fg > cap;
        const std::string mode = held ? Fmt("%ux (%ux chosen, %ux fits the display)", cap + 1, fg + 1, cap + 1)
                                      : Fmt("%ux", fg + 1);
        std::string t;
        if (!fg) t = "off";
        else if (h->pipeline.load()) t = mode + " — not shown while the model runs alongside the frame";
        else if (A.genPerSec >= 0.5) t = mode + Fmt(" — %.0f generated frames per second", A.genPerSec);
        else t = mode + " — waiting for frames";
        SetText(I.frameGen, t);
    }
    SetText(I.model, h->modelUp.load() ? Fmt("loaded, %u feature(s) built", h->helperFeatures.load())
                                       : std::string("not loaded"));
    SetText(I.mode, h->pipeline.load() ? "alongside the frame (pipelined)" : "the game waits for the model (in sync)");
    SetText(I.passes, Fmt("%u", ShmPasses(h)));
    SetText(I.evalMs, Fmt("%.2f ms", double(BitsToFloat(h->helperEvalMsBits.load()))));
    {
        const float up = BitsToFloat(h->helperUploadMsBits.load()), back = BitsToFloat(h->helperReadbackMsBits.load());
        SetText(I.uploadMs, up > 0.0f || back > 0.0f ? Fmt("%.2f / %.2f ms", double(up), double(back))
                                                     : std::string("none (GPU to GPU)"));
    }
    SetText(I.answers, A.helperRunning ? Fmt("%.1f", answersPerSec) : dash);
    SetText(I.vram, h->helperVramMB.load() ? Fmt("%u MB", h->helperVramMB.load()) : dash);
    const float white = BitsToFloat(h->layerMeasuredWhiteBits.load());
    SetText(I.whitePoint, white > 0.0f ? Fmt("%.3f", double(white))
                                       : std::string(h->hdrActive.load() ? "—" : "— (HDR only)"));
}

// ── Rendering ───────────────────────────────────────────────────────────────────────────────────
void BuildRendering(GtkWidget* stack) {
    GtkWidget* page = AddPage(stack, "rendering", "Rendering", "video-display-symbolic");
    {
        Section s = AddSection(page, "Neural rendering", "green", "What the model is told to do.");
        AddBool(s, "Enabled", &ShmHeader::enabled, "Run the model at all. Off leaves the game's own frame untouched.");
        AddChoice(s, "Style", &ShmHeader::style, {"Default", "Natural", "Cinematic"}, "The model's own processing profiles.",
                  AtCreate);
        AddInt(s, "Preset", &ShmHeader::preset, 0, 15, "The model's own render preset.", AtCreate);
        AddFloat(s, "Intensity", &ShmHeader::intensityBits, 0.0, 4.0, 0.05, "How hard the model works.", AtCreate);
        AddFloat(s, "Local structure", &ShmHeader::localStructureBits, 0.0, 4.0, 0.05, "Fine structure the model adds.",
                 AtCreate);
        AddFloat(s, "Local tone", &ShmHeader::localToneBits, 0.0, 4.0, 0.05, "Local contrast the model adds.", AtCreate);
        AddFloat(s, "Skin structure", &ShmHeader::skinStructureBits, -1.0, 4.0, 0.05,
                 "-1 follows local structure (the model's default). It is not a strength of zero.", AtCreate);
        AddBool(s, "Auto skin mask", &ShmHeader::autoMask, "The model's automatic skin mask.", AtCreate);
        AddFloat(s, "Sharpness", &ShmHeader::sharpnessBits, 0.0, 1.0, 0.05,
                 "The one strength the model reads every frame, so it takes effect at once.");
    }
    {
        Section s = AddSection(page, "Frame generation", "blue",
                               "NVIDIA's frame generation model makes a frame between every two, and the layer shows "
                               "it half a frame before the real one: 60 fps becomes 120.");
        AddInt(s, "Display refresh (Hz)", &ShmHeader::displayHzSet, 0, 1000,
               "For streaming apps (chiaki-ng, Moonlight, Steam Link, Parsec): frame generation is held to the "
               "largest multiple whose frames the monitor can show (a 60 fps stream at 280 Hz: 4x). 0 (default) "
               "takes the highest refresh rate of your monitors. Games are not limited.");
        AddChoice(s, "Frame generation", &ShmHeader::fgMode, {"Off", "2x", "3x", "4x", "5x", "6x"},
                  "2x: one generated frame per real frame; 3x-6x: two to five (RTX 50 only).\n"
                  "Every generated frame is shown, evenly spaced between the real ones (4x at 45 fps: 180 on "
                  "screen). The helper builds for one mode: changing it restarts the helper by itself (with this "
                  "window open); restart the game if frames are skipped afterwards.\n"
                  "Works on the in-sync path (\"Run the model alongside the frame\" off) and 8-bit SDR frames.\n"
                  "Switching it on while a game runs works, but the game gets its spare swapchain image only when "
                  "it starts: restart the game if frames are skipped.");
        g_fgFitRow = ActionRow(s, "What fits");
        gtk_widget_set_tooltip_text(g_fgFitRow,
                                    "Frames on screen = the game's fps x the mode. More than the monitor's refresh "
                                    "rate is never seen and makes motion uneven.");
        UpdateFrameGenFit();
    }
    {
        Section s = AddSection(page, "EXPERIMENTAL", "red",
                               "New features that are still being tried out. Off by default; expect rough edges.");
        Bound* warp = AddBool(s, "Frame Warp",
                              &ShmHeader::warpOn,
                              "NVIDIA Reflex 2 Frame Warp on every frame: just before a frame is shown, NVIDIA's latewarp "
                              "turns it by the mouse movement since the game read the mouse for it, and fills the edges "
                              "the turn uncovers. A camera turn shows up about a frame sooner.\n"
                              "Needs nvngx_latewarp.dll, which is not included: copy it from a Reflex 2 game you own "
                              "(The Finals, for one) into the binaries folder. Works while neural rendering is on, and "
                              "pauses while frame generation runs or the cursor shows (menus). Turns only: moving "
                              "sideways is not corrected. Set the two rows below for each game.");
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(warp->row), TRUE);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(warp->row), "<b>Frame Warp</b>");
        LinuxOnlyRow(warp->row);
        Bound* gain = AddFloat(s, "Pixels per mouse count", &ShmHeader::warpGainBits, 0.01, 5.0, 0.01,
                               "How far a turn moves the picture for one count of the mouse, at 1920 pixels wide.\n"
                               "Depends on the game's mouse sensitivity. If the picture swings ahead of the turn and "
                               "settles back when you stop, lower it; if turns still lag, raise it. 0.25 suits a "
                               "typical sensitivity. Saved with the game's profile.");
        LinuxOnlyRow(gain->row);
        LinuxOnlyRow(AddInt(s, "Field of view (degrees across)", &ShmHeader::warpFovDeg, 20, 170,
                            "The game's horizontal field of view. The warp turns the picture as a camera with this "
                            "view would; the game's own setting is the right value (90 if unsure).")->row);
        // The game's HUD is in the frame: these corners are left unwarped (NVIDIA's no-warp mask).
        static const char* kHudHelp =
            "Keep HUD still: NVIDIA leaves this corner of the frame unwarped, so the game's HUD there does not "
            "move with a turn.\nThe scene inside the corner does not turn either. Size the corners with the two "
            "rows below.";
        const std::pair<const char*, Field> corners[] = {
            {"Keep HUD still: top left", &ShmHeader::warpHudTopLeft},
            {"Keep HUD still: top right", &ShmHeader::warpHudTopRight},
            {"Keep HUD still: bottom left", &ShmHeader::warpHudBottomLeft},
            {"Keep HUD still: bottom right", &ShmHeader::warpHudBottomRight}};
        for (const auto& c : corners) LinuxOnlyRow(AddBool(s, c.first, c.second, kHudHelp)->row);
        LinuxOnlyRow(AddInt(s, "HUD corner width (%)", &ShmHeader::warpHudWidthPct, 1, 50,
                            "How wide each kept corner is, in percent of the frame's width.")->row);
        LinuxOnlyRow(AddInt(s, "HUD corner height (%)", &ShmHeader::warpHudHeightPct, 1, 50,
                            "How tall each kept corner is, in percent of the frame's height.")->row);
        g_warpStatusRow = ActionRow(s, "Status");
        UpdateWarpStatus();
    }
    {
        Section s = AddSection(page, "Cost", "orange", "How much the model costs, and how its time is spent.");
        AddBool(s, "Run the model alongside the frame", &ShmHeader::pipeline,
                "Experimental, and the biggest lever on frame rate: the game no longer waits for the model.\n"
                "Off (default): the game waits for the model every frame, so the model's time adds to the game's.\n"
                "On: the game presents without waiting. The model's edit is a few frames old, so the layer measures "
                "how far the picture moved and moves the edit to match.\n"
                "DLSSNR_PIPELINE=0/1 overrides this from a launch option.");
        AddInt(s, "Settle the edit (%)", &ShmHeader::settlePercent, 0, 100,
               "Alongside only: how far toward a new answer the picture moves each frame (100 = at once).\n"
               "Lower values ramp between answers: smoother, also weaker. 8-bit proxy only.");
        AddInt(s, "Steady the motion estimate (%)", &ShmHeader::motionSmoothPercent, 0, 100,
               "Alongside only: filters the measured camera motion so the moved edit does not shake.\n"
               "0 uses it raw; 100 (default) is the full filter. Lower it if the picture lags a fast turn.");
        AddInt(s, "Gap between answers (frames)", &ShmHeader::publishStride, 0, 64,
               "Alongside only: sends a frame to the model every N frames, so answers arrive evenly.\n"
               "0 (default) sends as soon as the last answer is back. Also lowers the model's cost.");
        AddInt(s, "Passes", &ShmHeader::passes, 1, int(kMaxPasses),
               "How many times the model runs over one frame; the cost is close to linear.\n"
               "Each pass is shown the last one's answer. Per-pass overrides are on the Passes page.",
               AtCreate);
        AddPercent(s, "Model resolution (%)", &ShmHeader::workingScaleBits, 25, 200,
                   "The fraction of the frame the model works at. The frame itself is never reduced.\n"
                   "Below 100% also cuts what crosses shared memory, quadratically. Above 100% supersamples: "
                   "expensive.");
        AddChoice(s, "Down-leg filter", &ShmHeader::scalingDownscaler,
                  {"(fsr1, unsupported)", "Bicubic", "Catmull-Rom", "Lanczos2", "Lanczos3", "Kaiser2", "Kaiser3", "Magic"},
                  "How a supersampled answer is brought back to the frame's size. Only used above 100%.");
    }
    {
        Section s = AddSection(page, "Motion", "blue", "Motion vectors for the model, estimated on the GPU.");
        AddBool(s, "Estimate motion vectors", &ShmHeader::mvecEnabled,
                "Lets the model reason about what moved between frames.\n"
                "Estimated on the GPU's optical-flow engine. Off hands the model a zero field.");
        AddChoice(s, "Motion quality", &ShmHeader::mvecQuality, {"Fast", "Balanced", "Quality"},
                  "How much of the frame's budget the flow estimate may take.");
        AddChoice(s, "Motion units", &ShmHeader::mvecScaleMode, {"Normalised", "Pixels", "UV 0..1"},
                  "What the numbers in the field mean to the model. Pixels is what the estimate produces.");
        AddChoice(s, "Motion pixel size", &ShmHeader::mvecPixelSize, {"1 px", "2 px", "4 px", "8 px"},
                  "The optical-flow grid spacing. Unsupported grids fall back to the nearest the GPU can use.");
    }
    {
        Section s = AddSection(page, "Input and precision", "yellow");
        AddChoice(s, "HDR input", &ShmHeader::hdrMode, {"Auto", "Off", "Force float16"},
                  "Let the model see the frame's real light instead of a tone-mapped copy.\n"
                  "Auto turns it on for HDR swapchains. Off keeps the 8-bit proxy. Force is an A/B tool for SDR.\n"
                  "If the model refuses float input it falls back to 8-bit on its own.");
        AddBool(s, "16-bit SDR intermediates", &ShmHeader::sdr16Multipass,
                "Keep the images between SDR passes at 16-bit. Off saves VRAM and bandwidth; HDR is always float16.",
                AtCreate);
    }
}

// ── Composition ─────────────────────────────────────────────────────────────────────────────────
// Part of the Tuning page (Composition, Passes and Profiles share one tab).
void BuildComposition(GtkWidget* page) {
    {
        Section s = AddSection(page, "Composition", "purple", "How much of the model's answer lands on the frame.");
        A.bypassBound = AddBool(s, "Enabled", &ShmHeader::compositionBypass, "", Live, /*invert=*/true);
        A.compositionRows.push_back(AddFloat(s, "Detail strength", &ShmHeader::transferStrengthBits, 0.0, 4.0, 0.05,
                                             "How much of the model's edit reaches the frame. At zero the frame is "
                                             "the game's own."));
        A.compositionRows.push_back(AddFloat(s, "Color strength", &ShmHeader::colourStrengthBits, 0.0, 4.0, 0.05,
                                             "How much of the model's color comes with its light. At zero the game's "
                                             "hue is kept exactly."));
        A.compositionRows.push_back(AddInt(s, "Color bound (%)", &ShmHeader::colourTrustPercent, 0, 800,
                                           "How far the model may move a pixel's color away from the game's own.\n"
                                           "A normal correction passes whole; a much larger one is capped, keeping "
                                           "its direction.\n200 is the default. Lower it if colored fringes appear "
                                           "along high-contrast edges."));
        A.compositionRows.push_back(AddInt(s, "Smooth the relighting (%)", &ShmHeader::ratioSmoothPercent, 0, 100,
                                           "Takes the relighting from the pixel's neighbourhood, so a high Highlight "
                                           "guard does not speckle.\n0 is the old per-pixel behaviour."));
        A.compositionRows.push_back(AddFloat(s, "Highlight guard", &ShmHeader::maxRatioBits, 1.0, 30.0, 0.5,
                                             "How far the pass may move the light over a pixel's neighbourhood.\n"
                                             "Detail differs from its neighbours by tens of percent, a blowout by "
                                             "multiples; only the second is refused."));
        A.compositionRows.push_back(AddChoice(s, "How the answer is applied", &ShmHeader::transfer,
                                              {"Classic", "Matched residual", "Native + edit"},
                                              "How an answer made at a different size from the frame is brought back.\n"
                                              "Classic and Matched residual scale the frame's pixel by a luminance "
                                              "ratio.\nNative + edit adds only the model's difference: no ratio, no "
                                              "blowups. Use it if a high Highlight guard makes surfaces patchy."));
    }
    {
        Section s = AddSection(page, "Color", "yellow", "The color the composition works in.");
        AddChoice(s, "Frame holds", &ShmHeader::colourMode, {"Auto", "A finished picture", "Linear light"},
                  "Whether the game presents a tone-mapped picture or open-ended light. Auto is right almost always.");
        AddChoice(s, "White point from", &ShmHeader::whitePointSource, {"The slider below", "Measured off the frame"},
                  "Only meaningful on a linear frame.");
        AddFloat(s, "Paper white", &ShmHeader::whitePointBits, 0.01, 2000.0, 0.1,
                 "What the model should treat as white, when it is not being measured.");
        AddFloat(s, "White point scale", &ShmHeader::whitePointScaleBits, 0.01, 100.0, 0.05,
                 "Multiplies whichever white point is in use. Higher puts highlights lower on the curve.");
        AddFloat(s, "Trim (measured)", &ShmHeader::whitePointTrimBits, 0.01, 100.0, 0.05,
                 "Multiplies a measured white point only.");
    }
}

// ── Inspect ─────────────────────────────────────────────────────────────────────────────────────
// The key rows: a button showing the binding ("Ctrl+Alt+N", or "None"); click it, then press the key
// with any modifiers. The header holds a binding: a Linux KEY_ code plus modifier bits (hotkey.h).
GtkWidget* g_keyCapture = nullptr;  // the button waiting for a key, or nullptr

Field KeyField(intptr_t which) {
    return which == 9   ? &ShmHeader::warpKey
           : which == 8 ? &ShmHeader::passDownKey
           : which == 7 ? &ShmHeader::passUpKey
           : which == 6 ? &ShmHeader::compareRightKey
           : which == 5 ? &ShmHeader::compareLeftKey
           : which == 4 ? &ShmHeader::fgKey
           : which == 3 ? &ShmHeader::injectKey
           : which == 2 ? &ShmHeader::osdKey
           : which == 1 ? &ShmHeader::compareKey
                        : &ShmHeader::toggleKey;
}

std::string KeyLabel(uint32_t code) { return code ? dlssnr::KeyNameFromCode(code) : "None"; }

void ReloadKeyRow(GtkWidget* row, uint32_t key) {
    if (!row) return;
    GtkWidget* b = static_cast<GtkWidget*>(g_object_get_data(G_OBJECT(row), "dlssnr-keybtn"));
    if (!b || b == g_keyCapture) return;
    const std::string label = KeyLabel(key);
    if (label != gtk_button_get_label(GTK_BUTTON(b))) gtk_button_set_label(GTK_BUTTON(b), label.c_str());
}

void ReloadToggleKey() {
    if (!A.hdr) return;
    ReloadKeyRow(A.keyRow, A.hdr->toggleKey.load());
    ReloadKeyRow(A.compareKeyRow, A.hdr->compareKey.load());
    ReloadKeyRow(A.osdKeyRow, A.hdr->osdKey.load());
    ReloadKeyRow(A.injectKeyRow, A.hdr->injectKey.load());
    ReloadKeyRow(A.fgKeyRow, A.hdr->fgKey.load());
    ReloadKeyRow(A.compareLeftKeyRow, A.hdr->compareLeftKey.load());
    ReloadKeyRow(A.compareRightKeyRow, A.hdr->compareRightKey.load());
    ReloadKeyRow(A.passUpKeyRow, A.hdr->passUpKey.load());
    ReloadKeyRow(A.passDownKeyRow, A.hdr->passDownKey.load());
    ReloadKeyRow(A.warpKeyRow, A.hdr->warpKey.load());
}

void StoreKey(GtkWidget* btn, uint32_t code) {
    if (!A.hdr) return;
    const intptr_t which = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "dlssnr-which"));
    (A.hdr->*KeyField(which)).store(code);
    A.hdr->controlSeq.fetch_add(1);
}

void StopKeyCapture() {
    if (!g_keyCapture) return;
    gtk_widget_remove_css_class(g_keyCapture, "suggested-action");
    g_keyCapture = nullptr;
    ReloadToggleKey();
}

void OnKeyButton(GtkButton* b, gpointer) {
    const bool same = g_keyCapture == GTK_WIDGET(b);
    StopKeyCapture();
    if (same) return;  // a second click cancels
    g_keyCapture = GTK_WIDGET(b);
    gtk_button_set_label(b, "Press keys…");
    gtk_widget_add_css_class(g_keyCapture, "suggested-action");
}

void OnKeyClear(GtkButton* b, gpointer row) {
    StopKeyCapture();
    GtkWidget* key = static_cast<GtkWidget*>(g_object_get_data(G_OBJECT(row), "dlssnr-keybtn"));
    if (key) StoreKey(key, 0);
    ReloadToggleKey();
    (void)b;
}

// The binding for a key event: the key as it is without Shift (so Shift+1 is "Shift+1", not "!"),
// named the way hotkey.cpp names it, and the modifiers held. 0 when the key is not one it knows.
uint32_t BindingFromKey(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state) {
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
    guint plain = keyval;
    if (ev) {
        guint k = 0;
        if (gdk_display_translate_key(gdk_event_get_display(ev), keycode, GdkModifierType(0),
                                      int(gdk_key_event_get_layout(ev)), &k, nullptr, nullptr, nullptr))
            plain = k;
    }
    plain = gdk_keyval_to_upper(plain);
    const char* n = gdk_keyval_name(plain);
    if (!n) return 0;
    std::string name;
    for (const char* p = n; *p; ++p)
        if (*p != '_') name.push_back(char(g_ascii_toupper(*p)));
    if (name == "PRINT") name = "SYSRQ";
    if (name == "PRIOR") name = "PAGEUP";
    if (name == "NEXT") name = "PAGEDOWN";
    if (name == "DEAD_GRAVE") name = "GRAVE";
    if (name == "BRACKETLEFT") name = "[";
    if (name == "BRACKETRIGHT") name = "]";
    if (name == "COMMA") name = ",";
    if (name == "PERIOD") name = ".";
    const uint32_t base = dlssnr::BaseKeyCodeFromName(name);
    if (!base) return 0;
    uint32_t mods = 0;
    if (state & GDK_CONTROL_MASK) mods |= dlssnr::kModCtrl;
    if (state & GDK_ALT_MASK) mods |= dlssnr::kModAlt;
    if (state & GDK_SHIFT_MASK) mods |= dlssnr::kModShift;
    if (state & (GDK_SUPER_MASK | GDK_META_MASK)) mods |= dlssnr::kModSuper;
    return base | mods;
}

gboolean OnCaptureKey(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state, gpointer) {
    if (!g_keyCapture) return FALSE;
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
    if (ev && gdk_key_event_is_modifier(ev)) return TRUE;  // wait for the key itself
    const GdkModifierType mods = GdkModifierType(state & gtk_accelerator_get_default_mod_mask());
    if (keyval == GDK_KEY_Escape && !mods) {
        StopKeyCapture();
        return TRUE;
    }
    const uint32_t code = BindingFromKey(c, keyval, keycode, mods);
    if (!code) {
        Toast("That key cannot be used in game: try F1-F12, a letter, a digit, or Home/End/Insert/Delete/Page");
        return TRUE;
    }
    GtkWidget* b = g_keyCapture;
    StopKeyCapture();
    StoreKey(b, code);
    ReloadToggleKey();
    Toast(std::string("Key set: ") + dlssnr::KeyNameFromCode(code));
    return TRUE;
}

// A key row: title and help, the binding button, and a button that clears it.
GtkWidget* KeyRow(Section& s, const char* title, const char* help, intptr_t which, uint32_t current) {
    GtkWidget* row = Append(s, Titled(adw_action_row_new(), title, help));
    SchemaAdd(KeyField(which), "key", title, help);
    GtkWidget* b = gtk_button_new_with_label(KeyLabel(current).c_str());
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    // A long binding ("Ctrl+Alt+Shift+I") may shorten with an ellipsis rather than push the row past a
    // narrow window's edge; the whole name shows again once the window is wide enough.
    if (GtkWidget* l = gtk_button_get_child(GTK_BUTTON(b)); l && GTK_IS_LABEL(l)) {
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_START);
        gtk_label_set_width_chars(GTK_LABEL(l), 6);
    }
    gtk_widget_set_tooltip_text(b, "Click, then press the key, with Ctrl, Alt, Shift or Super if you want them. "
                                   "Esc or a second click cancels.");
    g_object_set_data(G_OBJECT(b), "dlssnr-which", GINT_TO_POINTER(int(which)));
    g_object_set_data(G_OBJECT(row), "dlssnr-keybtn", b);
    g_signal_connect(b, "clicked", G_CALLBACK(OnKeyButton), nullptr);
    GtkWidget* clear = gtk_button_new_from_icon_name("edit-clear-symbolic");
    gtk_widget_add_css_class(clear, "flat");
    gtk_widget_set_valign(clear, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(clear, "No key");
    g_signal_connect(clear, "clicked", G_CALLBACK(OnKeyClear), row);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), b);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), clear);
    return row;
}

// ── auto-inject ──
// A second layer manifest, made from the installed one, that loads the layer into every Vulkan program
// on its own -- no VKLayer_DLSS5=1 -- where it starts asleep and passes every frame through until the
// Inject button or the inject key wakes it. Its disable_environment is VKLayer_DLSS5, so a program that
// asks for the layer the ordinary way gets the ordinary manifest only, never both.
namespace autoinject {

#ifdef _WIN32
// Windows: the loader's per-user list, HKCU\\SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers. Each value's name
// is a manifest path, 0 meaning enabled. install.ps1 puts VkLayer_NV_dlssnr_auto.json (already the
// always-loaded, asleep variant) beside the layer; turning auto-inject on is registering it.
const wchar_t* const kLayersKey = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";

std::string Manifest() {
    for (const std::string& c : {Dirname(dlssnr::plat::ProgramPath()) + "\\VkLayer_NV_dlssnr_auto.json",
                                 WinDir() + "\\layer\\VkLayer_NV_dlssnr_auto.json"})
        if (Exists(c)) return c;
    return std::string();
}

// Every registered value naming a VkLayer_NV_dlssnr_auto.json, wherever it is.
std::vector<std::wstring> Registered() {
    std::vector<std::wstring> out;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kLayersKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return out;
    for (DWORD i = 0;; ++i) {
        wchar_t name[2048];
        DWORD len = DWORD(sizeof(name) / sizeof(name[0]));
        if (RegEnumValueW(k, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        const std::wstring n(name, len);
        const size_t slash = n.find_last_of(L"\\/");
        const std::wstring base = slash == std::wstring::npos ? n : n.substr(slash + 1);
        if (_wcsicmp(base.c_str(), L"VkLayer_NV_dlssnr_auto.json") == 0) out.push_back(n);
    }
    RegCloseKey(k);
    return out;
}

bool On() { return !Registered().empty(); }

bool TurnOn(std::string* err) {
    const std::string manifest = Manifest();
    if (manifest.empty()) {
        *err = "VkLayer_NV_dlssnr_auto.json was not found beside this program or in " + WinDir() +
               "\\layer. Install the layer first (install.ps1).";
        return false;
    }
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kLayersKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS) {
        *err = "Could not open HKCU\\SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers.";
        return false;
    }
    const DWORD zero = 0;
    const bool ok = RegSetValueExW(k, dlssnr::plat::Wide(manifest).c_str(), 0, REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&zero), sizeof(zero)) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) *err = "Could not register " + manifest + ".";
    return ok;
}

void TurnOff() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kLayersKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    for (const std::wstring& n : Registered()) RegDeleteValueW(k, n.c_str());
    RegCloseKey(k);
}

#else

constexpr const char* kPrefix = "VK_LAYER_NV_dlssnr";
constexpr const char* kAutoPrefix = "VK_LAYER_NV_dlssnr_auto";

std::string UserDir() {
    const char* x = g_getenv("XDG_DATA_HOME");
    return (x && *x ? std::string(x) : Home() + "/.local/share") + "/vulkan/implicit_layer.d";
}

std::vector<std::string> ListDir(const std::string& dir, bool autoOnes) {
    std::vector<std::string> out;
    GDir* d = g_dir_open(dir.c_str(), 0, nullptr);
    if (!d) return out;
    while (const char* n = g_dir_read_name(d)) {
        const std::string name(n);
        if (!g_str_has_prefix(n, kPrefix) || !g_str_has_suffix(n, ".json")) continue;
        if (g_str_has_prefix(n, kAutoPrefix) != (autoOnes ? TRUE : FALSE)) continue;
        out.push_back(dir + "/" + name);
    }
    g_dir_close(d);
    std::sort(out.begin(), out.end());
    return out;
}

// The installed layer's own manifests, from the first folder in the loader's search order that has them.
std::vector<std::string> Sources() {
    std::vector<std::string> dirs{UserDir()};
    const char* xdd = g_getenv("XDG_DATA_DIRS");
    gchar** parts = g_strsplit(xdd && *xdd ? xdd : "/usr/local/share:/usr/share", ":", -1);
    for (gchar** p = parts; *p; ++p)
        if (**p) dirs.push_back(std::string(*p) + "/vulkan/implicit_layer.d");
    g_strfreev(parts);
    dirs.push_back("/etc/vulkan/implicit_layer.d");
    for (const std::string& dir : dirs) {
        std::vector<std::string> found = ListDir(dir, false);
        if (!found.empty()) return found;
    }
    return {};
}

std::vector<std::string> Installed() { return ListDir(UserDir(), true); }

bool On() { return !Installed().empty(); }

std::string Replace(const std::string& text, const char* pattern, const char* with, bool* matched) {
    GRegex* re = g_regex_new(pattern, GRegexCompileFlags(0), GRegexMatchFlags(0), nullptr);
    if (!re) return text;
    if (matched) *matched = g_regex_match(re, text.c_str(), GRegexMatchFlags(0), nullptr);
    gchar* r = g_regex_replace(re, text.c_str(), -1, 0, with, GRegexMatchFlags(0), nullptr);
    std::string out = r ? r : text;
    g_free(r);
    g_regex_unref(re);
    return out;
}

// The installed manifest with a name of its own, no enable_environment (so the loader always loads it),
// VKLayer_DLSS5 as its disable_environment, and a library path that still works from the user's folder.
bool Transform(const std::string& text, const std::string& dir, std::string* out) {
    bool named = false, disabled = false;
    std::string t = Replace(text, "(\"name\"\\s*:\\s*\"VK_LAYER_NV_dlssnr[^\"]*)\"", "\\1_auto\"", &named);
    t = Replace(t, "\"enable_environment\"\\s*:\\s*\\{[^}]*\\}\\s*,?\\s*", "", nullptr);
    t = Replace(t, "\"disable_environment\"\\s*:\\s*\\{[^}]*\\}",
                "\"disable_environment\": { \"VKLayer_DLSS5\": \"1\" }", &disabled);
    if (!named || !disabled) return false;
    // A relative library path is relative to the manifest's folder; the copy lives elsewhere.
    GRegex* re = g_regex_new("\"library_path\"\\s*:\\s*\"([^\"]*)\"", GRegexCompileFlags(0), GRegexMatchFlags(0), nullptr);
    GMatchInfo* mi = nullptr;
    if (re && g_regex_match(re, t.c_str(), GRegexMatchFlags(0), &mi)) {
        gchar* lib = g_match_info_fetch(mi, 1);
        if (lib && lib[0] != '/' && strchr(lib, '/')) {
            gchar* abs = g_canonicalize_filename(lib, dir.c_str());
            gint start = 0, end = 0;
            g_match_info_fetch_pos(mi, 1, &start, &end);
            t.replace(size_t(start), size_t(end - start), abs);
            g_free(abs);
        }
        g_free(lib);
    }
    if (mi) g_match_info_free(mi);
    if (re) g_regex_unref(re);
    *out = t;
    return true;
}

bool TurnOn(std::string* err) {
    const std::vector<std::string> sources = Sources();
    if (sources.empty()) {
        *err = "The layer's manifest (VK_LAYER_NV_dlssnr*.json) was not found in any Vulkan layer folder. "
               "Install the layer first (./local_install.sh or the package).";
        return false;
    }
    const std::string dir = UserDir();
    g_mkdir_with_parents(dir.c_str(), 0755);
    int written = 0;
    for (const std::string& src : sources) {
        gchar* text = nullptr;
        if (!g_file_get_contents(src.c_str(), &text, nullptr, nullptr)) continue;
        std::string out;
        gchar* srcDir = g_path_get_dirname(src.c_str());
        const bool ok = Transform(text, srcDir, &out);
        g_free(srcDir);
        g_free(text);
        if (!ok) continue;
        gchar* base = g_path_get_basename(src.c_str());
        const std::string name = std::string(kAutoPrefix) + (base + strlen(kPrefix));
        g_free(base);
        if (g_file_set_contents((dir + "/" + name).c_str(), out.c_str(), -1, nullptr)) ++written;
    }
    if (!written) *err = "Could not write the auto-inject manifest to " + dir + ".";
    return written > 0;
}

void TurnOff() {
    for (const std::string& f : Installed()) g_remove(f.c_str());
}
#endif

}  // namespace autoinject

// Whether an auto-injected program is awake now: it names itself in injectOwner and keeps injectBeatMs
// fresh on CLOCK_MONOTONIC, which g_get_monotonic_time reads too.
bool InjectedNow() {
    if (!A.hdr || !ShmHeaderValid(A.hdr)) return false;
    const uint32_t now = uint32_t(uint64_t(g_get_monotonic_time() / 1000));
    return A.hdr->injectOwner.load() != 0 && now - A.hdr->injectBeatMs.load() < 2000u;
}

bool g_injectUiReloading = false;

void UpdateInjectUi() {
    const bool on = autoinject::On();
    const bool injected = on && InjectedNow();
    const std::string game =
        injected ? ShmLoadString(A.hdr->gameNameSeq, A.hdr->gameName, kNameBytes) : std::string();
    if (A.injectBtn) {
        gtk_button_set_label(GTK_BUTTON(A.injectBtn), injected ? "Stop inject" : "Inject");
        gtk_widget_set_tooltip_text(A.injectBtn,
                                    !on ? "Auto-inject is off. Click to turn it on (Inspect -> Auto-inject)"
                                    : injected ? ("Put " + (game.empty() ? std::string("the game") : game) +
                                                  " back to sleep: its frames pass through untouched").c_str()
                                               : "Wake the layer in the game that is running now");
        if (injected) gtk_widget_add_css_class(A.injectBtn, "accent");
        else gtk_widget_remove_css_class(A.injectBtn, "accent");
    }
    for (GtkWidget* row : {A.autoInjectRow, A.autoInjectSettingsRow}) {
        if (row && adw_switch_row_get_active(ADW_SWITCH_ROW(row)) != on) {
            g_injectUiReloading = true;
            adw_switch_row_set_active(ADW_SWITCH_ROW(row), on);
            g_injectUiReloading = false;
        }
    }
    if (A.injectStateRow)
        adw_action_row_set_subtitle(ADW_ACTION_ROW(A.injectStateRow),
                                    !on ? "Auto-inject is off"
                                    : injected ? ("Injected: " + (game.empty() ? std::string("a game") : game)).c_str()
                                               : "Asleep: nothing injected");
}

void OnAutoInjectSwitch(GObject* o, GParamSpec*, gpointer) {
    if (g_injectUiReloading) return;
    if (adw_switch_row_get_active(ADW_SWITCH_ROW(o))) {
        std::string err;
        if (autoinject::TurnOn(&err)) Toast("Auto-inject on: games started from now on load the layer asleep");
        else Alert("Auto-inject could not be turned on", err);
    } else {
        autoinject::TurnOff();
        Toast("Auto-inject off: games started from now on run without the layer");
    }
    UpdateInjectUi();
}

void OnInjectBtn(GtkButton*, gpointer) {
    if (!autoinject::On()) {
        std::string err;
        if (!autoinject::TurnOn(&err)) {
            Alert("Auto-inject could not be turned on", err);
            return;
        }
        UpdateInjectUi();
        Alert("Auto-inject is on",
              "Games started from now on load the layer asleep. A game that is already running started without "
              "it: start it again, then click Inject (or press the inject key) while it runs.");
        return;
    }
    if (!EnsureShm() || !A.hdr) {
        Alert("Could not open the shared memory file", A.shmPath);
        return;
    }
    const bool injected = InjectedNow();
    A.hdr->injectBid.store(0);
    A.hdr->injectWant.store(injected ? 2u : 1u);
    A.hdr->injectSeq.fetch_add(1);
    Toast(injected ? "Putting the game back to sleep…" : "Injecting into the running game…");
}

void OnCapture(GtkButton*, gpointer) {
    if (!A.hdr) return;
    const int n = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(A.captureSpin));
    A.hdr->captureRequest.store(uint32_t(n));
    A.hdr->controlSeq.fetch_add(1);
    Toast(Fmt("Capturing %d frame pair(s)", n));
}

void BuildInspect(GtkWidget* stack) {
    GtkWidget* page = AddPage(stack, "inspect", "Inspect", "system-search-symbolic");
    {
        Section s = AddSection(page, "In-game OSD", "purple",
                               "A small panel in the game's top-left corner: frames per second (with generated ones), "
                               "frame time and 1% low, GPU and CPU load, power and temperatures, VRAM, and what is on.");
        AddBool(s, "Show the OSD", &ShmHeader::osdShown,
                "The OSD key below does the same in game.\n"
                "Drawn on every frame, generated ones included. Not on HDR swapchains.");
        A.osdKeyRow = KeyRow(s, "OSD key",
                             kNativeWindows ? "Shows and hides the OSD in game. F9 unless you pick another.\n"
                                              "Same rules as the toggle key (Inspect -> In-game key). Use a "
                                              "different key for each."
                                            : "Shows and hides the OSD in game. F10 unless you pick another.\n"
                                              "Same rules as the toggle key (Inspect -> In-game key). Use a "
                                              "different key for each.",
                             2, A.hdr ? A.hdr->osdKey.load() : 0u);
    }
    {
        Section s = AddSection(page, "Inspect", "blue", "Tools for looking at what the model does.");
        AddBool(s, "Apply the model's edit", &ShmHeader::applyModel,
                "Off keeps the pass running but shows the clean frame: same cost, only the picture differs.");
        AddBool(s, "Hold frame", &ShmHeader::holdFrame,
                "Freeze the frame the pass works on, so a setting change re-runs the model on the same picture.\n"
                "The only clean way to compare two settings.");
        AddChoice(s, "Proxy", &ShmHeader::reversibleMode,
                  {"Soft knee", "Neutwo", "Neutwo, replace", "Hybrid", "Hybrid, replace"},
                  "Which picture the model is shown, and whether its answer is composed or substituted.\n"
                  "Soft knee is the default; the replace modes are known to flash on bright lights.");
        AddChoice(s, "Debug view", &ShmHeader::debugView,
                  {"Off", "The picture the model saw", "Its raw answer", "What it changed", "Where the color bound engages",
                   "The color before the bound"},
                  "Shows an intermediate picture instead of the result.\n"
                  "\"What it changed\" is amplified and centred on grey. \"Where the color bound engages\" is green "
                  "where the model's color passes whole and red where it is held back.");
        AddFloat(s, "Debug scale", &ShmHeader::debugScaleBits, 0.01, 100.0, 0.1,
                 "What the debug views are multiplied by on their way out.");
    }
    {
        Section s = AddSection(page, "Compare", "green", "The pass against itself, in game.");
        AddChoice(s, "Compare", &ShmHeader::compareMode, {"Off", "Side by side", "Wipe"},
                  "The wipe cuts one frame and resamples nothing, so it is the one to play with.");
        AddFloat(s, "Split", &ShmHeader::compareSplitBits, 0.0, 1.0, 0.01,
                 "Where the line between the two sides sits. In game (wipe), drag the round handle with the mouse, "
                 "or hold the compare keys (In-game key, below).");
        AddFloat(s, "Zoom", &ShmHeader::compareZoomBits, 1.0, 2.0, 0.05,
                 "Side by side only: 1 fits the whole frame, 2 fills the half and crops.");
        AddBool(s, "Swap sides", &ShmHeader::compareSwap, "Which side the edited frame sits on.");
    }
    {
        Section s = AddSection(page, "Auto-inject", "red",
                               "The layer in every Vulkan game, asleep: no VKLayer_DLSS5=1 and no ENV_MOD profile "
                               "needed. Wake it in the running game with the Inject button or the inject key.");
        A.autoInjectRow = Append(s, Titled(adw_switch_row_new(), "Auto-inject",
                                           "Loads the layer into every Vulkan program on the NVIDIA card, asleep.\n"
                                           "Asleep, it passes every frame through untouched. It reaches games started "
                                           "after you turn it on.\n"
                                           "A program started with VKLayer_DLSS5=1 (ENV_MOD, launch options) is awake "
                                           "from its start, as before. DLSSNR_DISABLE=1 keeps a program out "
                                           "completely: use it for games with anti-cheat."));
        g_signal_connect(A.autoInjectRow, "notify::active", G_CALLBACK(OnAutoInjectSwitch), nullptr);
        A.injectStateRow = ActionRow(s, "Now");
        A.injectKeyRow = KeyRow(s, "Inject key",
                                "Wakes the layer in the game you are playing, and puts it back to sleep, with an "
                                "INJECTED / ASLEEP label.\n"
                                "Same rules as the toggle key (In-game key, below). Use a different key for each.",
                                3, A.hdr ? A.hdr->injectKey.load() : 0u);
        GtkWidget* cmd = ActionRow(s, "Desktop shortcut instead",
                                   "If the key does nothing, bind this command to a shortcut in your desktop's settings.");
        GtkWidget* code = gtk_label_new(Fmt("dlssnr-shmctl %s inject", A.shmPath.c_str()).c_str());
        gtk_label_set_selectable(GTK_LABEL(code), TRUE);
        gtk_label_set_wrap(GTK_LABEL(code), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(code), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(code), 40);
        gtk_widget_add_css_class(code, "info-value");
        adw_action_row_add_suffix(ADW_ACTION_ROW(cmd), code);
        LinuxOnlyRow(cmd);
        UpdateInjectUi();
    }
    {
        Section s = AddSection(page, "In-game key", "orange");
        A.keyRow = KeyRow(s, "Toggle key",
                                    kNativeWindows
                                        ? "Turns neural rendering on and off in game, with a DLSS5-NR ON / OFF label.\n"
                                          "Works while the game's window is in front. Not F10: Windows uses it "
                                          "for the menu bar."
                                        : "Turns neural rendering on and off in game, with a DLSS5-NR ON / OFF label.\n"
                                          "Works on an X11 or XWayland session, and anywhere you are in the 'input' "
                                          "group. Not for games presenting through winewayland.",
                                    0, A.hdr ? A.hdr->toggleKey.load() : 0u);
        A.compareKeyRow = KeyRow(s, "Compare key",
                                           "Switches the compare view: off, or back to the last compare mode used "
                                           "(wipe until one has been), with a COMPARE label.\n"
                                           "Same rules as the toggle key. Use a different key for each.",
                                 1, A.hdr ? A.hdr->compareKey.load() : 0u);
        A.fgKeyRow = KeyRow(s, "Frame generation key",
                                      "Switches frame generation between off and 2x, with a FRAME GEN label.\n"
                                      "A game started with frame generation off gets its spare swapchain image only "
                                      "when it recreates its swapchain: if frames are skipped, change the resolution "
                                      "once or restart the game.\n"
                                      "Same rules as the toggle key. Use a different key for each.",
                            4, A.hdr ? A.hdr->fgKey.load() : 0u);
        // The compare view's keys. They act only while compare is on, so the game keeps them otherwise.
        A.compareLeftKeyRow = KeyRow(s, "Compare: move line left",
                                     "Hold it in game to move the compare line left; a tap moves it a little. Works "
                                     "only while the compare view is on (wipe). Or drag the line's round handle "
                                     "with the mouse.",
                                     5, A.hdr ? A.hdr->compareLeftKey.load() : 0u);
        A.compareRightKeyRow = KeyRow(s, "Compare: move line right", "The same, to the right.",
                                      6, A.hdr ? A.hdr->compareRightKey.load() : 0u);
        A.passUpKeyRow = KeyRow(s, "Compare: one pass more",
                                "While the compare view is on: one more model pass (Passes, on the Rendering page), "
                                "with a PASSES label. Up to what the VRAM budget allows.",
                                7, A.hdr ? A.hdr->passUpKey.load() : 0u);
        A.passDownKeyRow = KeyRow(s, "Compare: one pass fewer", "The same, one pass fewer (not below 1).",
                                  8, A.hdr ? A.hdr->passDownKey.load() : 0u);
        A.warpKeyRow = KeyRow(s, "Frame warp key",
                              "Switches frame warp (Rendering, EXPERIMENTAL) on and off, with a FRAME WARP label.\n"
                              "Same rules as the toggle key. Use a different key for each.",
                              9, A.hdr ? A.hdr->warpKey.load() : 0u);
        LinuxOnlyRow(A.warpKeyRow);
        GtkWidget* cmd = ActionRow(s, "Desktop shortcut instead",
                                   "If the key does nothing, bind this command to a shortcut in your desktop's settings.");
        GtkWidget* code = gtk_label_new(Fmt("dlssnr-shmctl %s toggle enabled", A.shmPath.c_str()).c_str());
        gtk_label_set_selectable(GTK_LABEL(code), TRUE);
        gtk_label_set_wrap(GTK_LABEL(code), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(code), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(code), 40);
        gtk_widget_add_css_class(code, "info-value");
        adw_action_row_add_suffix(ADW_ACTION_ROW(cmd), code);
        LinuxOnlyRow(cmd);
    }
    {
        Section s = AddSection(page, "Capture", "gray");
        GtkWidget* row = ActionRow(s, "Capture frames",
                                   "Writes that many matched before/after pairs to the state directory.");
        A.captureSpin = gtk_spin_button_new_with_range(1, 64, 1);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(A.captureSpin), 8);
        gtk_widget_set_valign(A.captureSpin, GTK_ALIGN_CENTER);
        GtkWidget* btn = Button("Capture");
        g_signal_connect(btn, "clicked", G_CALLBACK(OnCapture), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), A.captureSpin);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
    }
}

// ── Passes ──────────────────────────────────────────────────────────────────────────────────────
void WritePass(uint32_t pass) {
    if (!A.hdr || A.reloading || pass >= kMaxPasses) return;
    PassControl& pc = A.hdr->pass[pass];
    uint32_t mask = 0;
    for (const PassRow& r : A.passRows) {
        const bool on = gtk_check_button_get_active(GTK_CHECK_BUTTON(r.on));
        gtk_widget_set_sensitive(r.value, on);
        if (!on) continue;
        mask |= r.bit;
        uint32_t v = 0;
        switch (r.kind) {
            case PassRow::Float: v = FloatToBits(float(gtk_spin_button_get_value(GTK_SPIN_BUTTON(r.value)))); break;
            case PassRow::Int: v = uint32_t(std::max(0, gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(r.value)))); break;
            case PassRow::Choice: v = gtk_drop_down_get_selected(GTK_DROP_DOWN(r.value)); break;
            case PassRow::Bool: v = gtk_switch_get_active(GTK_SWITCH(r.value)) ? 1u : 0u; break;
        }
        (pc.*r.field).store(v);
    }
    pc.overrideMask.store(mask);
    A.hdr->controlSeq.fetch_add(1);
    A.hdr->tuningSeq.fetch_add(1);  // read when the pass's feature is built
}

void LoadPass(uint32_t pass) {
    if (!A.hdr || pass >= kMaxPasses || A.passRows.empty()) return;
    const PassControl& pc = A.hdr->pass[pass];
    const uint32_t mask = pc.overrideMask.load();
    A.reloading = true;
    for (PassRow& r : A.passRows) {
        const bool on = (mask & r.bit) != 0;
        gtk_check_button_set_active(GTK_CHECK_BUTTON(r.on), on);
        gtk_widget_set_sensitive(r.value, on);
        const uint32_t raw = (pc.*r.field).load();
        switch (r.kind) {
            case PassRow::Float: gtk_spin_button_set_value(GTK_SPIN_BUTTON(r.value), double(BitsToFloat(raw))); break;
            case PassRow::Int: gtk_spin_button_set_value(GTK_SPIN_BUTTON(r.value), double(raw)); break;
            case PassRow::Choice: gtk_drop_down_set_selected(GTK_DROP_DOWN(r.value), raw < 3 ? raw : 0); break;
            case PassRow::Bool: gtk_switch_set_active(GTK_SWITCH(r.value), raw != 0); break;
        }
    }
    A.reloading = false;
}

void OnPassValue() { WritePass(A.curPass); }
void OnPassToggled(GtkCheckButton*, gpointer) { OnPassValue(); }
void OnPassSpin(GtkSpinButton*, gpointer) { OnPassValue(); }
void OnPassNotify(GObject*, GParamSpec*, gpointer) { OnPassValue(); }

void OnPassSelected(GObject* o, GParamSpec*, gpointer) {
    const guint s = adw_combo_row_get_selected(ADW_COMBO_ROW(o));
    if (s == GTK_INVALID_LIST_POSITION) return;
    A.curPass = s;
    LoadPass(A.curPass);
}

// Part of the Tuning page (Composition, Passes and Profiles share one tab).
void BuildPasses(GtkWidget* page) {
    {
        Section s = AddSection(page, "Pass", "blue",
                               "A pass follows the Rendering page for anything it does not tick. These are read when "
                               "the pass's model feature is built, so a change takes a moment to show.");
        std::vector<std::string> names;
        for (uint32_t i = 0; i < ShmPassCeiling(A.hdr); ++i) names.push_back(Fmt("Pass %u", i + 1));
        std::vector<const char*> ptrs;
        for (const std::string& n : names) ptrs.push_back(n.c_str());
        GtkWidget* sel = Append(s, Titled(ComboRow(ptrs), "Settings for", "Which pass the overrides below belong to."));
        g_signal_connect(sel, "notify::selected", G_CALLBACK(OnPassSelected), nullptr);
    }
    Section s = AddSection(page, "Overrides", "purple", "Tick a setting to override it for this pass.");
    const auto add = [&](const char* title, PassRow::Kind kind, uint32_t bit, PassField field, GtkWidget* value) {
        GtkWidget* row = ActionRow(s, title);
        GtkWidget* on = gtk_check_button_new();
        gtk_widget_set_valign(on, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(on, "Override this setting for this pass");
        gtk_widget_set_valign(value, GTK_ALIGN_CENTER);
        adw_action_row_add_prefix(ADW_ACTION_ROW(row), on);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), value);
        A.passRows.push_back(PassRow{kind, bit, field, on, value});
        for (const PassSettingEntry& e : kPassSettings) {
            if (e.field != field) continue;
            SchemaRow r;
            r.key = e.suffix;
            r.section = g_schemaSection;
            r.title = title;
            r.bit = bit;
            r.kind = kind == PassRow::Float ? "float" : kind == PassRow::Int ? "int" : kind == PassRow::Choice ? "choice" : "bool";
            if (GTK_IS_SPIN_BUTTON(value)) {
                gtk_spin_button_get_range(GTK_SPIN_BUTTON(value), &r.lo, &r.hi);
                double page = 0;
                gtk_spin_button_get_increments(GTK_SPIN_BUTTON(value), &r.step, &page);
            } else if (GTK_IS_DROP_DOWN(value)) {
                if (GtkStringList* sl = GTK_STRING_LIST(gtk_drop_down_get_model(GTK_DROP_DOWN(value))))
                    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(sl)); ++i)
                        r.options.push_back(gtk_string_list_get_string(sl, i));
                r.hi = double(r.options.size()) - 1;
                r.step = 1;
            } else {
                r.hi = 1;
                r.step = 1;
            }
            g_passSchema.push_back(std::move(r));
        }
        g_signal_connect(on, "toggled", G_CALLBACK(OnPassToggled), nullptr);
        if (kind == PassRow::Float || kind == PassRow::Int)
            g_signal_connect(value, "value-changed", G_CALLBACK(OnPassSpin), nullptr);
        else if (kind == PassRow::Choice)
            g_signal_connect(value, "notify::selected", G_CALLBACK(OnPassNotify), nullptr);
        else
            g_signal_connect(value, "notify::active", G_CALLBACK(OnPassNotify), nullptr);
    };
    const auto spin = [](double lo, double hi, double step, guint digits) {
        GtkWidget* w = gtk_spin_button_new_with_range(lo, hi, step);
        gtk_spin_button_set_digits(GTK_SPIN_BUTTON(w), digits);
        return w;
    };
    const char* const styles[] = {"Default", "Natural", "Cinematic", nullptr};
    add("Intensity", PassRow::Float, kOverrideIntensity, &PassControl::intensityBits, spin(0, 4, 0.05, 2));
    add("Local structure", PassRow::Float, kOverrideLocalStructure, &PassControl::localStructureBits, spin(0, 4, 0.05, 2));
    add("Local tone", PassRow::Float, kOverrideLocalTone, &PassControl::localToneBits, spin(0, 4, 0.05, 2));
    add("Skin structure", PassRow::Float, kOverrideSkinStructure, &PassControl::skinStructureBits, spin(-1, 4, 0.05, 2));
    add("Sharpness", PassRow::Float, kOverrideSharpness, &PassControl::sharpnessBits, spin(0, 1, 0.05, 2));
    add("Style", PassRow::Choice, kOverrideStyle, &PassControl::style, gtk_drop_down_new_from_strings(styles));
    add("Preset", PassRow::Int, kOverridePreset, &PassControl::preset, spin(0, 15, 1, 0));
    add("Auto skin mask", PassRow::Bool, kOverrideAutoMask, &PassControl::autoMask, gtk_switch_new());
    LoadPass(0);
}

// ── Profiles ────────────────────────────────────────────────────────────────────────────────────
std::string ProfileName(const std::string& path) {
    gchar* base = g_path_get_basename(path.c_str());
    std::string name = base;
    g_free(base);
    if (EndsWithNoCase(name, ".ini")) name.resize(name.size() - 4);
    return name;
}

void UpdateProfileState() {
    if (!A.profileState) return;
    const bool onProfile = !A.lastProfilePath.empty();
    const std::string& baseline = onProfile ? A.profileBlob : A.defaultsBlob;
    const bool changed = A.hdr && !baseline.empty() && SettingsBlob() != baseline;
    std::string m = onProfile ? "Current profile: <b>" + Escape(ProfileName(A.lastProfilePath)) + "</b>"
                              : std::string("Current profile: <b>defaults</b>");
    if (changed) m += "   <span foreground=\"#ffa348\">changed since it was loaded</span>";
    gtk_label_set_markup(GTK_LABEL(A.profileState), m.c_str());
}

void AfterSettingsReplaced() {
    ReloadAll();
    LoadPass(A.curPass);
    ReloadToggleKey();
    UpdateCompositionVisibility();
    A.lastSettingsBlob = SettingsBlob();
}

void ApplyDefaults() {
    if (!A.hdr) return;
    ShmResetSettings(A.hdr);  // settings only; the transport's sequence numbers and status stay
    AfterSettingsReplaced();
    A.profileBlob.clear();
    A.defaultsBlob = A.lastSettingsBlob;
    A.lastProfilePath.clear();
    UpdateProfileState();
    SaveConfig();
    Toast("Default settings loaded");
}

void RefreshProfileList();

void LoadProfile(const std::string& path) {
    if (!A.hdr) {
        Alert("Shared memory is not attached yet.");
        return;
    }
    bool ok = false;
    const auto entries = ReadIni(path, &ok);
    if (!ok) {
        Alert("Could not read the profile", path);
        return;
    }
    for (const auto& kv : entries) {
        bool found = false;
        for (const SettingEntry& e : kSettings) {
            if (kv.first != e.key) continue;
            (A.hdr->*e.field).store(SettingRaw(e, kv.second));
            found = true;
            break;
        }
        if (!found) ApplyPassSetting(A.hdr, kv.first, kv.second);
    }
    A.hdr->controlSeq.fetch_add(1);
    A.hdr->tuningSeq.fetch_add(1);
    AfterSettingsReplaced();
    A.lastProfilePath = path;
    A.profileBlob = A.lastSettingsBlob;
    gtk_editable_set_text(GTK_EDITABLE(A.profileEntry), ProfileName(path).c_str());
    UpdateProfileState();
    SaveConfig();
    RefreshProfileList();
    Toast("Loaded profile " + ProfileName(path));
}

void SaveProfile() {
    if (!A.hdr) {
        Alert("Shared memory is not attached yet.");
        return;
    }
    std::string name = Trim(gtk_editable_get_text(GTK_EDITABLE(A.profileEntry)));
    if (EndsWithNoCase(name, ".ini")) name.resize(name.size() - 4);
    if (name.empty()) {
        Alert("Type a name for the profile first.");
        return;
    }
    if (name.find('/') != std::string::npos) {
        Alert("A profile name cannot contain '/'.");
        return;
    }
    const std::string path = ProfilesDir() + "/" + name + ".ini";
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        Alert("Could not write the profile", path);
        return;
    }
    out << "# DLSS5-NR-VKLayer Enhanced settings\n# Generated by dlssnr_gui_gtk\n\n";
    WriteSettings(out);
    out.close();
    A.lastProfilePath = path;
    A.profileBlob = SettingsBlob();
    RefreshProfileList();
    UpdateProfileState();
    SaveConfig();
    Toast("Saved profile " + name);
}

std::string PathOf(GtkWidget* w) { return static_cast<const char*>(g_object_get_data(G_OBJECT(w), "path")); }

void OnProfileLoad(GtkButton* b, gpointer) { LoadProfile(PathOf(GTK_WIDGET(b))); }

void OnProfileDelete(GtkButton* b, gpointer) {
    const std::string p = PathOf(GTK_WIDGET(b));
    Confirm("Delete profile \"" + ProfileName(p) + "\"?", "The file is removed from " + Dirname(p) + ".", "Delete",
            [p] {
                if (g_remove(p.c_str()) != 0) {
                    Alert("Could not delete the profile", p);
                    return;
                }
                if (A.lastProfilePath == p) {
                    A.lastProfilePath.clear();
                    A.profileBlob.clear();
                    A.defaultsBlob = SettingsBlob();
                    SaveConfig();
                }
                RefreshProfileList();
                UpdateProfileState();
                Toast("Deleted profile " + ProfileName(p));
            });
}

void RefreshProfileList() {
    GtkWidget* child = nullptr;
    while ((child = gtk_widget_get_first_child(A.profileList)) != nullptr)
        gtk_list_box_remove(GTK_LIST_BOX(A.profileList), child);

    std::vector<std::string> files;
    const std::string dir = ProfilesDir();
    if (GDir* d = g_dir_open(dir.c_str(), 0, nullptr)) {
        while (const gchar* n = g_dir_read_name(d))
            if (EndsWithNoCase(n, ".ini")) files.push_back(dir + "/" + n);
        g_dir_close(d);
    }
    std::sort(files.begin(), files.end());

    Section s{A.profileList, "purple", nullptr};
    if (files.empty()) {
        ActionRow(s, "No saved profiles yet", "Type a name below and press Save.");
        return;
    }
    for (const std::string& path : files) {
        const bool current = path == A.lastProfilePath;
        GtkWidget* row = ActionRow(s, ProfileName(path).c_str(), current ? "Loaded" : nullptr);
        GtkWidget* load = Button("Load");
        GtkWidget* del = gtk_button_new_from_icon_name("user-trash-symbolic");
        gtk_widget_set_valign(del, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(del, "flat");
        gtk_widget_add_css_class(del, "error");
        gtk_widget_set_tooltip_text(del, "Delete this profile");
        g_object_set_data_full(G_OBJECT(load), "path", g_strdup(path.c_str()), g_free);
        g_object_set_data_full(G_OBJECT(del), "path", g_strdup(path.c_str()), g_free);
        g_signal_connect(load, "clicked", G_CALLBACK(OnProfileLoad), nullptr);
        g_signal_connect(del, "clicked", G_CALLBACK(OnProfileDelete), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), load);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), del);
    }
}

void OnSaveProfile(GtkWidget*, gpointer) { SaveProfile(); }

void OnLoadDefaults(GtkButton*, gpointer) {
    Confirm("Load the default settings?", "Every setting goes back to its default. The helper rebuilds the model.",
            "Load defaults", [] { ApplyDefaults(); });
}

// Part of the Tuning page (Composition, Passes and Profiles share one tab).
void BuildProfiles(GtkWidget* page) {
    A.profileState = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(A.profileState), 0.0f);
    gtk_widget_set_margin_start(A.profileState, 4);
    gtk_box_append(GTK_BOX(page), A.profileState);

    Section list = AddSection(page, "Saved profiles", "purple",
                              "Profiles live in ~/.config/dlssnr/profiles and are shared with the Qt window.");
    A.profileList = list.list;

    Section save = AddSection(page, "Save the current settings", "green");
    A.profileEntry = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(A.profileEntry), "Profile name");
    GtkWidget* saveBtn = Button("Save", "suggested-action");
    gtk_widget_set_tooltip_text(saveBtn, "Save every setting under this name. A profile with the same name is replaced.");
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(A.profileEntry), saveBtn);
    g_signal_connect(saveBtn, "clicked", G_CALLBACK(OnSaveProfile), nullptr);
    g_signal_connect(A.profileEntry, "entry-activated", G_CALLBACK(OnSaveProfile), nullptr);
    Append(save, A.profileEntry);
    if (!A.lastProfilePath.empty())
        gtk_editable_set_text(GTK_EDITABLE(A.profileEntry), ProfileName(A.lastProfilePath).c_str());

    Section defs = AddSection(page, "Defaults", "gray");
    GtkWidget* row = ActionRow(defs, "Default settings", "Every setting back to how a fresh install starts.");
    GtkWidget* reset = Button("Load defaults…");
    g_signal_connect(reset, "clicked", G_CALLBACK(OnLoadDefaults), nullptr);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), reset);

    // The baseline the "changed" note compares against.
    if (!A.lastProfilePath.empty() && Exists(A.lastProfilePath)) A.profileBlob = SettingsBlob();
    else {
        A.lastProfilePath.clear();
        A.defaultsBlob = SettingsBlob();
    }
    RefreshProfileList();
    UpdateProfileState();
}

// ── system tray, startup ────────────────────────────────────────────────────────────────────────
// The tray icon is a StatusNotifierItem with a com.canonical.dbusmenu menu, spoken over D-Bus with GIO
// alone -- ENV_MOD's approach, so it needs no extra library and works on KDE Plasma and any desktop with an
// SNI host. `available` is true only when a host really took the icon.
void StartHelper();
void StopHelper();
bool RunHelperCli(const char* verb);

constexpr const char* kAppId = "io.github.dlss5vklayer.gui";
constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";
constexpr const char* kWatcherPath = "/StatusNotifierWatcher";
constexpr const char* kItemPath = "/StatusNotifierItem";
constexpr const char* kMenuPath = "/StatusNotifierItem/Menu";
constexpr const char* kSniIface = "org.kde.StatusNotifierItem";
constexpr const char* kMenuIface = "com.canonical.dbusmenu";

const char* const kSniXml = R"xml(<node><interface name="org.kde.StatusNotifierItem">
  <property name="Category" type="s" access="read"/>
  <property name="Id" type="s" access="read"/>
  <property name="Title" type="s" access="read"/>
  <property name="Status" type="s" access="read"/>
  <property name="WindowId" type="u" access="read"/>
  <property name="IconThemePath" type="s" access="read"/>
  <property name="IconName" type="s" access="read"/>
  <property name="IconPixmap" type="a(iiay)" access="read"/>
  <property name="OverlayIconName" type="s" access="read"/>
  <property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
  <property name="AttentionIconName" type="s" access="read"/>
  <property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
  <property name="AttentionMovieName" type="s" access="read"/>
  <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
  <property name="ItemIsMenu" type="b" access="read"/>
  <property name="Menu" type="o" access="read"/>
  <method name="ContextMenu"><arg type="i" name="x" direction="in"/><arg type="i" name="y" direction="in"/></method>
  <method name="Activate"><arg type="i" name="x" direction="in"/><arg type="i" name="y" direction="in"/></method>
  <method name="SecondaryActivate"><arg type="i" name="x" direction="in"/><arg type="i" name="y" direction="in"/></method>
  <method name="Scroll"><arg type="i" name="delta" direction="in"/><arg type="s" name="orientation" direction="in"/></method>
  <signal name="NewTitle"/><signal name="NewIcon"/><signal name="NewToolTip"/>
  <signal name="NewStatus"><arg type="s" name="status"/></signal>
</interface></node>)xml";

const char* const kMenuXml = R"xml(<node><interface name="com.canonical.dbusmenu">
  <property name="Version" type="u" access="read"/>
  <property name="TextDirection" type="s" access="read"/>
  <property name="Status" type="s" access="read"/>
  <property name="IconThemePath" type="as" access="read"/>
  <method name="GetLayout">
    <arg type="i" name="parentId" direction="in"/><arg type="i" name="recursionDepth" direction="in"/>
    <arg type="as" name="propertyNames" direction="in"/>
    <arg type="u" name="revision" direction="out"/><arg type="(ia{sv}av)" name="layout" direction="out"/>
  </method>
  <method name="GetGroupProperties">
    <arg type="ai" name="ids" direction="in"/><arg type="as" name="propertyNames" direction="in"/>
    <arg type="a(ia{sv})" name="properties" direction="out"/>
  </method>
  <method name="GetProperty">
    <arg type="i" name="id" direction="in"/><arg type="s" name="name" direction="in"/>
    <arg type="v" name="value" direction="out"/>
  </method>
  <method name="Event">
    <arg type="i" name="id" direction="in"/><arg type="s" name="eventId" direction="in"/>
    <arg type="v" name="data" direction="in"/><arg type="u" name="timestamp" direction="in"/>
  </method>
  <method name="EventGroup">
    <arg type="a(isvu)" name="events" direction="in"/><arg type="ai" name="idErrors" direction="out"/>
  </method>
  <method name="AboutToShow">
    <arg type="i" name="id" direction="in"/><arg type="b" name="needUpdate" direction="out"/>
  </method>
  <method name="AboutToShowGroup">
    <arg type="ai" name="ids" direction="in"/>
    <arg type="ai" name="updatesNeeded" direction="out"/><arg type="ai" name="idErrors" direction="out"/>
  </method>
  <signal name="ItemsPropertiesUpdated">
    <arg type="a(ia{sv})" name="updatedProps"/><arg type="a(ias)" name="removedProps"/>
  </signal>
  <signal name="LayoutUpdated"><arg type="u" name="revision"/><arg type="i" name="parent"/></signal>
  <signal name="ItemActivationRequested"><arg type="i" name="id"/><arg type="u" name="timestamp"/></signal>
</interface></node>)xml";

struct Tray {
    GDBusConnection* conn = nullptr;
    GDBusNodeInfo* itemInfo = nullptr;
    GDBusNodeInfo* menuInfo = nullptr;
    guint regItem = 0, regMenu = 0, ownerId = 0, watchId = 0, subId = 0;
    bool acquired = false, watcherUp = false, available = false;
    std::string busName;
    uint32_t revision = 1;
    // What the icon and menu currently say; a change emits the matching signal.
    bool shownRunning = false, shownNr = false, shownOffered = false;
    bool blinkOn = true;   // a new build: the icon blinks between glowing and plain
    guint blinkId = 0;
    std::string tip;
};
Tray T;

bool g_startHidden = false;  // --minimized
bool g_held = false;         // the application is held while the window is hidden
bool g_quitting = false;

// ── the app icon ──
// Written into ~/.local/share/icons so the tray, the window and the menu entry all find it by name. Two
// states: green while the helper runs, grey when it does not.
#ifdef _WIN32
std::string IconRoot() { return WinDir() + "\\icons"; }
#else
std::string IconRoot() { return Env("XDG_DATA_HOME", Home() + "/.local/share") + "/icons"; }
#endif

// Generated from packaging/icons/ (tools: the art script); the same files local_install.sh installs.
std::string IconSvg(bool on) {
    static const char* const kOn = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#1e2721"/><stop offset="1" stop-color="#060907"/>
    </linearGradient>
    <radialGradient id="glow" cx="0.52" cy="0.5" r="0.58">
      <stop offset="0" stop-color="#76b900" stop-opacity="0.42"/><stop offset="1" stop-color="#76b900" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="fill" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#d6ff6b"/><stop offset="0.5" stop-color="#76b900"/><stop offset="1" stop-color="#3d7500"/>
    </linearGradient>
    <linearGradient id="rim" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff"/><stop offset="0.45" stop-color="#cfd4d1"/><stop offset="1" stop-color="#7d837f"/>
    </linearGradient>
    <linearGradient id="edge" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.38"/><stop offset="1" stop-color="#ffffff" stop-opacity="0.06"/>
    </linearGradient>
    <linearGradient id="shine" x1="0" y1="0" x2="0.9" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.16"/><stop offset="0.42" stop-color="#ffffff" stop-opacity="0"/>
    </linearGradient>
    <clipPath id="tile"><rect x="8" y="8" width="240" height="240" rx="56"/></clipPath>
  </defs>
  <rect x="8" y="8" width="240" height="240" rx="56" fill="url(#bg)"/>
  <g clip-path="url(#tile)">
    <rect x="8" y="8" width="240" height="240" fill="url(#glow)"/>
    <g fill="none" stroke="#76b900" stroke-opacity="0.55" stroke-width="5" stroke-linecap="round" stroke-linejoin="round">
      <path d="M 30 120 H 66"/>
      <path d="M 30 174 H 48 L 62 188"/>
      <path d="M 40 70 L 60 70 L 72 58"/>
      <path d="M 226 98 H 206 L 194 86"/>
      <path d="M 226 204 H 204 L 190 218"/>
      <path d="M 208 44 L 194 58"/>
    </g>
    <g fill="#a6e22e">
      <circle cx="30" cy="120" r="7"/><circle cx="30" cy="174" r="7"/><circle cx="40" cy="70" r="6"/>
      <circle cx="226" cy="98" r="7"/><circle cx="226" cy="204" r="7"/><circle cx="208" cy="44" r="6"/>
    </g>
    <g fill="#060907" stroke="#a6e22e" stroke-width="3">
      <circle cx="66" cy="120" r="4.5"/><circle cx="62" cy="188" r="4.5"/><circle cx="72" cy="58" r="4"/>
      <circle cx="194" cy="86" r="4.5"/><circle cx="190" cy="218" r="4.5"/><circle cx="194" cy="58" r="4"/>
    </g>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="#000000" fill-opacity="0.45" transform="translate(4 6)"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="url(#fill)" stroke="url(#rim)" stroke-width="7" stroke-linejoin="round" paint-order="stroke"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="none" stroke="#0b0f0c" stroke-opacity="0.55" stroke-width="1.5" stroke-linejoin="round"/>
    <rect x="8" y="8" width="240" height="240" fill="url(#shine)"/>
  </g>
  <rect x="9.5" y="9.5" width="237" height="237" rx="54.5" fill="none" stroke="url(#edge)" stroke-width="3"/>
</svg>
)svg";
    static const char* const kOff = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#1e2721"/><stop offset="1" stop-color="#060907"/>
    </linearGradient>
    <radialGradient id="glow" cx="0.52" cy="0.5" r="0.58">
      <stop offset="0" stop-color="#9a9996" stop-opacity="0.18"/><stop offset="1" stop-color="#9a9996" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="fill" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#f0f0ee"/><stop offset="0.5" stop-color="#a5a5a2"/><stop offset="1" stop-color="#5e5e5b"/>
    </linearGradient>
    <linearGradient id="rim" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff"/><stop offset="0.45" stop-color="#cfd4d1"/><stop offset="1" stop-color="#7d837f"/>
    </linearGradient>
    <linearGradient id="edge" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.38"/><stop offset="1" stop-color="#ffffff" stop-opacity="0.06"/>
    </linearGradient>
    <linearGradient id="shine" x1="0" y1="0" x2="0.9" y2="1">
      <stop offset="0" stop-color="#ffffff" stop-opacity="0.16"/><stop offset="0.42" stop-color="#ffffff" stop-opacity="0"/>
    </linearGradient>
    <clipPath id="tile"><rect x="8" y="8" width="240" height="240" rx="56"/></clipPath>
  </defs>
  <rect x="8" y="8" width="240" height="240" rx="56" fill="url(#bg)"/>
  <g clip-path="url(#tile)">
    <rect x="8" y="8" width="240" height="240" fill="url(#glow)"/>
    <g fill="none" stroke="#9a9996" stroke-opacity="0.40" stroke-width="5" stroke-linecap="round" stroke-linejoin="round">
      <path d="M 30 120 H 66"/>
      <path d="M 30 174 H 48 L 62 188"/>
      <path d="M 40 70 L 60 70 L 72 58"/>
      <path d="M 226 98 H 206 L 194 86"/>
      <path d="M 226 204 H 204 L 190 218"/>
      <path d="M 208 44 L 194 58"/>
    </g>
    <g fill="#c0bfbc">
      <circle cx="30" cy="120" r="7"/><circle cx="30" cy="174" r="7"/><circle cx="40" cy="70" r="6"/>
      <circle cx="226" cy="98" r="7"/><circle cx="226" cy="204" r="7"/><circle cx="208" cy="44" r="6"/>
    </g>
    <g fill="#060907" stroke="#c0bfbc" stroke-width="3">
      <circle cx="66" cy="120" r="4.5"/><circle cx="62" cy="188" r="4.5"/><circle cx="72" cy="58" r="4"/>
      <circle cx="194" cy="86" r="4.5"/><circle cx="190" cy="218" r="4.5"/><circle cx="194" cy="58" r="4"/>
    </g>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="#000000" fill-opacity="0.45" transform="translate(4 6)"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="url(#fill)" stroke="url(#rim)" stroke-width="7" stroke-linejoin="round" paint-order="stroke"/>
    <path d="M 88 54 H 174 V 88 H 120 L 116.5 110 C 122 108.6 128.5 108 135 108 C 168 108 190 130 190 160.5 C 190 193 165 212 130 212 C 105 212 86 203 73 189 L 93 162 C 103 172.5 115.5 178 128 178 C 145 178 155 170 155 158.5 C 155 146 145 139 129 139 C 117 139 106 142.5 97 149 L 80 139 Z" fill="none" stroke="#0b0f0c" stroke-opacity="0.55" stroke-width="1.5" stroke-linejoin="round"/>
    <rect x="8" y="8" width="240" height="240" fill="url(#shine)"/>
  </g>
  <rect x="9.5" y="9.5" width="237" height="237" rx="54.5" fill="none" stroke="url(#edge)" stroke-width="3"/>
</svg>
)svg";
    return on ? kOn : kOff;
}

void EnsureIcons() {
    const std::string dir = IconRoot() + "/hicolor/scalable/apps";
    MakeDirs(dir);
    const struct { const char* suffix; bool on; } icons[] = {{"", true}, {"-off", false}};
    for (const auto& ic : icons) {
        const std::string path = dir + "/" + kAppId + ic.suffix + ".svg";
        const std::string want = IconSvg(ic.on);
        std::ifstream in(path);
        const std::string have((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (have == want) continue;
        std::ofstream out(path, std::ios::trunc);
        out << want;
    }
}

// ── autostart ──
#ifdef _WIN32
// Windows: a value under HKCU\\...\\Run, the per-user startup list (Task Manager -> Startup apps).
const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* const kRunValue = L"DLSS5-NR-VKLayer Enhanced";
std::string SelfExe() { return dlssnr::plat::ProgramPath(); }

bool AutostartEnabled() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) ==
           ERROR_SUCCESS;
}

bool SetAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return false;
    LSTATUS r;
    if (on) {
        const std::wstring cmd = L"\"" + dlssnr::plat::Wide(SelfExe()) + L"\" --minimized";
        r = RegSetValueExW(k, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                           DWORD((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, kRunValue);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}
#else
std::string AutostartPath() {
    return Env("XDG_CONFIG_HOME", Home() + "/.config") + "/autostart/" + kAppId + ".desktop";
}

bool AutostartEnabled() { return Exists(AutostartPath()); }

// One argument quoted for a Desktop Entry Exec= line.
std::string DesktopQuote(const std::string& arg) {
    std::string out = "\"";
    for (char ch : arg) {
        if (ch == '\\') out += "\\\\\\\\";
        else if (ch == '"' || ch == '`' || ch == '$') out += std::string("\\\\") + ch;
        else if (ch == '%') out += "%%";
        else out += ch;
    }
    return out + "\"";
}

std::string SelfExe() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "dlssnr-gui-gtk";
    buf[n] = '\0';
    return buf;
}

bool SetAutostart(bool on) {
    const std::string path = AutostartPath();
    if (!on) {
        g_remove(path.c_str());
        return true;
    }
    MakeDirs(Dirname(path));
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << "[Desktop Entry]\nType=Application\nVersion=1.5\nName=DLSS5-NR-VKLayer Enhanced\n"
               "Comment=Start DLSS5-NR-VKLayer Enhanced minimized in the system tray\n"
            << "Exec=" << DesktopQuote(SelfExe()) << " --minimized\n"
            << "Icon=" << kAppId << "\nTerminal=false\nStartupNotify=false\n"
               "X-GNOME-Autostart-enabled=true\nX-GNOME-Autostart-Delay=5\nX-KDE-autostart-after=panel\n";
    }
    return g_rename(tmp.c_str(), path.c_str()) == 0;
}
#endif

// ── showing and hiding the window ──
bool WindowShown() { return A.win && gtk_widget_get_visible(A.win); }

void HideToTray() {
    if (!A.win) return;
    if (!g_held) {
        g_application_hold(G_APPLICATION(A.app));  // a hidden window alone would let the app exit
        g_held = true;
    }
    SaveGtkIni();
    gtk_widget_set_visible(A.win, FALSE);
}

void ShowFromTray() {
    if (!A.win) return;
    gtk_widget_set_visible(A.win, TRUE);
    gtk_window_present(GTK_WINDOW(A.win));
    if (g_held) {
        g_application_release(G_APPLICATION(A.app));
        g_held = false;
    }
}

void ToggleFromTray() {
    if (WindowShown() && gtk_window_is_active(GTK_WINDOW(A.win)) && T.available) HideToTray();
    else ShowFromTray();
}

// Quit for real: what closing the window did before the tray existed (the helper stops with it).
void QuitApp() {
    g_quitting = true;
    if (A.hdr) A.hdr->quit.store(1);
    SaveConfig();
    SaveGtkIni();
    RunHelperCli("stop");
    if (g_held) {
        g_application_release(G_APPLICATION(A.app));
        g_held = false;
    }
    A.win = nullptr;
    g_application_quit(G_APPLICATION(A.app));
}

// ── the menu ──
struct MenuEntry {
    int id;
    std::string label;  // empty: a separator
    bool enabled;
};

std::vector<MenuEntry> MenuEntries() {
    const bool nr = A.hdr && A.hdr->enabled.load() != 0;
    return {
        {1, "Open DLSS5-NR-VKLayer Enhanced", true},
        {2, A.helperRunning ? "Stop helper" : "Start helper", true},
        {3, nr ? "Turn neural rendering off" : "Turn neural rendering on", A.hdr != nullptr},
        {4, "", true},
        {5, "Quit", true},
    };
}

GVariant* MenuProps(const MenuEntry& e) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    if (e.label.empty()) {
        g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(e.label.c_str()));
        g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(e.enabled));
        g_variant_builder_add(&b, "{sv}", "visible", g_variant_new_boolean(TRUE));
    }
    return g_variant_builder_end(&b);
}

gboolean RunMenuItem(gpointer data) {
    switch (GPOINTER_TO_INT(data)) {
        case 1: ShowFromTray(); break;
        case 2:
            if (A.helperRunning) StopHelper();
            else StartHelper();
            break;
        case 3:
            if (A.hdr) {
                const bool on = A.hdr->enabled.load() != 0;
                A.hdr->enabled.store(on ? 0u : 1u);
                A.hdr->controlSeq.fetch_add(1);
                ReloadAll();
            }
            break;
        case 5: QuitApp(); break;
        default: break;
    }
    return G_SOURCE_REMOVE;
}

void MenuClick(int id) { g_idle_add(RunMenuItem, GINT_TO_POINTER(id)); }

void MenuMethod(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method, GVariant* params,
                GDBusMethodInvocation* inv, gpointer) {
    const std::vector<MenuEntry> entries = MenuEntries();
    if (g_strcmp0(method, "GetLayout") == 0) {
        GVariantBuilder kids;
        g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
        for (const MenuEntry& e : entries) {
            GVariant* child = g_variant_new("(i@a{sv}@av)", e.id, MenuProps(e), g_variant_new_array(G_VARIANT_TYPE_VARIANT, nullptr, 0));
            g_variant_builder_add(&kids, "v", child);
        }
        GVariantBuilder rootProps;
        g_variant_builder_init(&rootProps, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&rootProps, "{sv}", "children-display", g_variant_new_string("submenu"));
        GVariant* root = g_variant_new("(i@a{sv}@av)", 0, g_variant_builder_end(&rootProps), g_variant_builder_end(&kids));
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", T.revision, root));
    } else if (g_strcmp0(method, "GetGroupProperties") == 0) {
        GVariant* ids = nullptr;
        GVariant* names = nullptr;
        g_variant_get(params, "(@ai@as)", &ids, &names);
        gsize n = 0;
        const gint32* want = static_cast<const gint32*>(g_variant_get_fixed_array(ids, &n, sizeof(gint32)));
        GVariantBuilder rows;
        g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ia{sv})"));
        for (const MenuEntry& e : entries) {
            bool wanted = n == 0;
            for (gsize i = 0; i < n && !wanted; ++i) wanted = want[i] == e.id;
            if (wanted) g_variant_builder_add(&rows, "(i@a{sv})", e.id, MenuProps(e));
        }
        g_variant_unref(ids);
        g_variant_unref(names);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&rows)));
    } else if (g_strcmp0(method, "GetProperty") == 0) {
        gint32 id = 0;
        const gchar* name = nullptr;
        g_variant_get(params, "(i&s)", &id, &name);
        GVariant* value = nullptr;
        for (const MenuEntry& e : entries) {
            if (e.id != id) continue;
            GVariant* props = MenuProps(e);
            value = g_variant_lookup_value(props, name, nullptr);
            g_variant_unref(g_variant_ref_sink(props));
        }
        if (!value) value = g_variant_new_string("");
        g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", value));
    } else if (g_strcmp0(method, "Event") == 0) {
        gint32 id = 0;
        const gchar* event = nullptr;
        GVariant* data = nullptr;
        guint32 ts = 0;
        g_variant_get(params, "(i&svu)", &id, &event, &data, &ts);
        if (g_strcmp0(event, "clicked") == 0) MenuClick(id);
        if (data) g_variant_unref(data);
        g_dbus_method_invocation_return_value(inv, nullptr);
    } else if (g_strcmp0(method, "EventGroup") == 0) {
        GVariantIter* it = nullptr;
        g_variant_get(params, "(a(isvu))", &it);
        gint32 id = 0;
        const gchar* event = nullptr;
        GVariant* data = nullptr;
        guint32 ts = 0;
        while (g_variant_iter_loop(it, "(i&svu)", &id, &event, &data, &ts))
            if (g_strcmp0(event, "clicked") == 0) MenuClick(id);
        g_variant_iter_free(it);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0)));
    } else if (g_strcmp0(method, "AboutToShow") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
    } else if (g_strcmp0(method, "AboutToShowGroup") == 0) {
        g_dbus_method_invocation_return_value(
            inv, g_variant_new("(@ai@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0),
                               g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0)));
    } else {
        g_dbus_method_invocation_return_value(inv, nullptr);
    }
}

GVariant* MenuGet(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name, GError**, gpointer) {
    if (g_strcmp0(name, "Version") == 0) return g_variant_new_uint32(3);
    if (g_strcmp0(name, "TextDirection") == 0) return g_variant_new_string("ltr");
    if (g_strcmp0(name, "Status") == 0) return g_variant_new_string("normal");
    return g_variant_new_strv(nullptr, 0);  // IconThemePath
}

// ── the icon ──
// "-new": the same icon in a yellow glow with a badge, while dlssnr-update offers a new build.
std::string TrayIconName() {
    return std::string(kAppId) + (A.helperRunning ? "" : "-off") + (update::g_offered && T.blinkOn ? "-new" : "");
}

GVariant* EmptyPixmaps() { return g_variant_new_array(G_VARIANT_TYPE("(iiay)"), nullptr, 0); }

GVariant* ItemGet(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name, GError**, gpointer) {
    const std::string n = name;
    if (n == "Category") return g_variant_new_string("ApplicationStatus");
    if (n == "Id") return g_variant_new_string(kAppId);
    if (n == "Title") return g_variant_new_string("DLSS5-NR-VKLayer Enhanced");
    // NeedsAttention: Plasma keeps the item out of the hidden ones and shows the attention icon.
    if (n == "Status") return g_variant_new_string(update::g_offered ? "NeedsAttention" : "Active");
    if (n == "AttentionIconName") return g_variant_new_string(update::g_offered ? TrayIconName().c_str() : "");
    if (n == "WindowId") return g_variant_new_uint32(0);
    if (n == "IconThemePath") return g_variant_new_string(IconRoot().c_str());
    if (n == "IconName") return g_variant_new_string(TrayIconName().c_str());
    if (n == "ToolTip")
        return g_variant_new("(s@a(iiay)ss)", TrayIconName().c_str(), EmptyPixmaps(), "DLSS5-NR-VKLayer Enhanced", T.tip.c_str());
    if (n == "ItemIsMenu") return g_variant_new_boolean(FALSE);
    if (n == "Menu") return g_variant_new_object_path(kMenuPath);
    if (n == "IconPixmap" || n == "OverlayIconPixmap" || n == "AttentionIconPixmap") return EmptyPixmaps();
    return g_variant_new_string("");  // OverlayIconName, AttentionIconName, AttentionMovieName
}

gboolean ToggleIdle(gpointer) {
    ToggleFromTray();
    return G_SOURCE_REMOVE;
}

void ItemMethod(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method, GVariant*,
                GDBusMethodInvocation* inv, gpointer) {
    if (g_strcmp0(method, "Activate") == 0 || g_strcmp0(method, "SecondaryActivate") == 0) g_idle_add(ToggleIdle, nullptr);
    g_dbus_method_invocation_return_value(inv, nullptr);
}

const GDBusInterfaceVTable kItemVTable = {ItemMethod, ItemGet, nullptr, {nullptr}};
const GDBusInterfaceVTable kMenuVTable = {MenuMethod, MenuGet, nullptr, {nullptr}};

// ── talking to the tray host ──
void UpdateTrayRow();

void SetTrayAvailable(bool on) {
    if (on == T.available) return;
    T.available = on;
    UpdateTrayRow();
    // No tray any more: a hidden window would be unreachable.
    if (!on && A.win && !WindowShown() && !g_quitting) ShowFromTray();
}

void HostChecked(GObject* src, GAsyncResult* res, gpointer) {
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    bool ok = false;
    if (r) {
        GVariant* inner = nullptr;
        g_variant_get(r, "(v)", &inner);
        if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_BOOLEAN)) ok = g_variant_get_boolean(inner);
        if (inner) g_variant_unref(inner);
        g_variant_unref(r);
    }
    if (err) g_error_free(err);
    SetTrayAvailable(ok);
}

void Registered(GObject* src, GAsyncResult* res, gpointer) {
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!r) {
        if (err) g_error_free(err);
        SetTrayAvailable(false);
        return;
    }
    g_variant_unref(r);
    if (!T.conn) return;
    g_dbus_connection_call(T.conn, kWatcher, kWatcherPath, "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", kWatcher, "IsStatusNotifierHostRegistered"), G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, HostChecked, nullptr);
}

void TryRegister() {
    if (!T.conn || !T.acquired || !T.watcherUp) return;
    g_dbus_connection_call(T.conn, kWatcher, kWatcherPath, kWatcher, "RegisterStatusNotifierItem",
                           g_variant_new("(s)", T.busName.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr,
                           Registered, nullptr);
}

void NameAcquired(GDBusConnection*, const gchar*, gpointer) {
    T.acquired = true;
    TryRegister();
}

void WatcherAppeared(GDBusConnection*, const gchar*, const gchar*, gpointer) {
    T.watcherUp = true;
    TryRegister();
}

void WatcherVanished(GDBusConnection*, const gchar*, gpointer) {
    T.watcherUp = false;
    SetTrayAvailable(false);
}

void HostRegistered(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer) {
    TryRegister();
}

void TrayStop() {
    if (!T.conn) return;
    if (T.regItem) g_dbus_connection_unregister_object(T.conn, T.regItem);
    if (T.regMenu) g_dbus_connection_unregister_object(T.conn, T.regMenu);
    if (T.subId) g_dbus_connection_signal_unsubscribe(T.conn, T.subId);
    if (T.watchId) g_bus_unwatch_name(T.watchId);
    if (T.ownerId) g_bus_unown_name(T.ownerId);
    T.regItem = T.regMenu = T.subId = T.watchId = T.ownerId = 0;
    T.acquired = T.watcherUp = false;
    g_object_unref(T.conn);
    T.conn = nullptr;
    SetTrayAvailable(false);
}

void TrayStart() {
    if (T.conn) return;
    GError* err = nullptr;
    T.conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!T.conn) {
        if (err) g_error_free(err);
        return;
    }
    if (!T.itemInfo) T.itemInfo = g_dbus_node_info_new_for_xml(kSniXml, nullptr);
    if (!T.menuInfo) T.menuInfo = g_dbus_node_info_new_for_xml(kMenuXml, nullptr);
    if (!T.itemInfo || !T.menuInfo) {
        g_object_unref(T.conn);
        T.conn = nullptr;
        return;
    }
    T.regItem = g_dbus_connection_register_object(T.conn, kItemPath, T.itemInfo->interfaces[0], &kItemVTable,
                                                  nullptr, nullptr, nullptr);
    T.regMenu = g_dbus_connection_register_object(T.conn, kMenuPath, T.menuInfo->interfaces[0], &kMenuVTable,
                                                  nullptr, nullptr, nullptr);
    T.busName = Fmt("org.kde.StatusNotifierItem-%d-1", int(getpid()));
    T.shownRunning = A.helperRunning;
    T.shownNr = A.hdr && A.hdr->enabled.load() != 0;
    T.ownerId = g_bus_own_name_on_connection(T.conn, T.busName.c_str(), G_BUS_NAME_OWNER_FLAGS_NONE, NameAcquired,
                                             nullptr, nullptr, nullptr);
    T.watchId = g_bus_watch_name_on_connection(T.conn, kWatcher, G_BUS_NAME_WATCHER_FLAGS_NONE, WatcherAppeared,
                                               WatcherVanished, nullptr, nullptr);
    T.subId = g_dbus_connection_signal_subscribe(T.conn, kWatcher, kWatcher, "StatusNotifierHostRegistered",
                                                 kWatcherPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, HostRegistered,
                                                 nullptr, nullptr);
}

void SyncTray() {
    if (kNativeWindows) return;  // StatusNotifierItem is a D-Bus (Linux desktop) protocol
    if (A.trayOn) TrayStart();
    else TrayStop();
}

// While a new build is offered: the icon switches between its glowing and its plain look.
gboolean BlinkTick(gpointer) {
    const bool on = update::g_offered && T.conn && T.regItem;
    T.blinkOn = on ? !T.blinkOn : true;
    if (T.conn && T.regItem) {
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewIcon", nullptr, nullptr);
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewAttentionIcon", nullptr, nullptr);
    }
    if (on) return G_SOURCE_CONTINUE;
    T.blinkId = 0;
    return G_SOURCE_REMOVE;
}

// Called from the poll: keeps the icon, the tooltip and the menu's labels current.
void TrayRefresh(const std::string& tip) {
    if (!T.conn || !T.regItem) return;
    const bool nr = A.hdr && A.hdr->enabled.load() != 0;
    if (A.helperRunning != T.shownRunning || update::g_offered != T.shownOffered) {
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewIcon", nullptr, nullptr);
    }
    if (update::g_offered && !T.blinkId) T.blinkId = g_timeout_add(700, BlinkTick, nullptr);
    if (update::g_offered != T.shownOffered) {
        T.shownOffered = update::g_offered;
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewAttentionIcon", nullptr, nullptr);
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewStatus",
                                      g_variant_new("(s)", update::g_offered ? "NeedsAttention" : "Active"), nullptr);
    }
    if (A.helperRunning != T.shownRunning || nr != T.shownNr) {
        T.shownRunning = A.helperRunning;
        T.shownNr = nr;
        ++T.revision;
        g_dbus_connection_emit_signal(T.conn, nullptr, kMenuPath, kMenuIface, "LayoutUpdated",
                                      g_variant_new("(ui)", T.revision, 0), nullptr);
    }
    if (tip != T.tip) {
        T.tip = tip;
        g_dbus_connection_emit_signal(T.conn, nullptr, kItemPath, kSniIface, "NewToolTip", nullptr, nullptr);
    }
}

// Started with --minimized and no tray turned up: show the window after all, rather than run unseen.
gboolean TrayWaitDone(gpointer) {
    if (A.win && !WindowShown() && !T.available && !g_quitting) ShowFromTray();
    return G_SOURCE_REMOVE;
}

// ── Settings ────────────────────────────────────────────────────────────────────────────────────
void PopulateRunners() {
    A.runners.clear();
    std::vector<std::string> names;
    for (const auto& r : dlssnr::discoverCustomRunners()) {
        A.runners.emplace_back("proton", r.path);
        names.push_back(dlssnr::runnerDisplayName(r));
    }
    if (gchar* wine = g_find_program_in_path("wine")) {
        A.runners.emplace_back("wine", wine);
        names.push_back("System Wine");
        g_free(wine);
    }
    int selected = -1;
    for (size_t i = 0; i < A.runners.size(); ++i)
        if (A.runners[i].second == A.runnerPath) selected = int(i);
    if (selected < 0 && !A.runnerPath.empty()) {
        A.runners.emplace_back(ContainsNoCase(A.runnerPath, "proton") ? "proton" : "wine", A.runnerPath);
        names.push_back("Custom: " + A.runnerPath);
        selected = int(A.runners.size()) - 1;
    }
    GtkStringList* sl = gtk_string_list_new(nullptr);
    for (const std::string& n : names) gtk_string_list_append(sl, n.c_str());
    A.reloading = true;
    adw_combo_row_set_model(ADW_COMBO_ROW(A.runnerRow), G_LIST_MODEL(sl));
    g_object_unref(sl);
    if (selected < 0 && !A.runners.empty()) {
        // Nothing chosen yet: take the first one found.
        selected = 0;
        A.runnerType = A.runners[0].first;
        A.runnerPath = A.runners[0].second;
        SaveConfig();
    }
    if (selected >= 0) adw_combo_row_set_selected(ADW_COMBO_ROW(A.runnerRow), guint(selected));
    gtk_editable_set_text(GTK_EDITABLE(A.runnerEntry), A.runnerPath.c_str());
    A.reloading = false;
}

void SetRunnerPath(const std::string& path) {
    if (path.empty()) return;
    A.runnerPath = path;
    A.runnerType = ContainsNoCase(path, "proton") ? "proton" : "wine";
    SaveConfig();
    PopulateRunners();
    Toast("Runner set");
}

void OnRunnerSelected(GObject* o, GParamSpec*, gpointer) {
    if (A.reloading) return;
    const guint s = adw_combo_row_get_selected(ADW_COMBO_ROW(o));
    if (s == GTK_INVALID_LIST_POSITION || s >= A.runners.size()) return;
    A.runnerType = A.runners[s].first;
    A.runnerPath = A.runners[s].second;
    A.reloading = true;
    gtk_editable_set_text(GTK_EDITABLE(A.runnerEntry), A.runnerPath.c_str());
    A.reloading = false;
    SaveConfig();
}

void OnRunnerApply(GtkWidget*, gpointer) { SetRunnerPath(Trim(gtk_editable_get_text(GTK_EDITABLE(A.runnerEntry)))); }

void OnRunnerBrowse(GtkButton*, gpointer) {
    PickPath(false, "Select runner", Home(), [](const std::string& p) { SetRunnerPath(p); });
}

void ImportBinaries() {
    const std::string current = EffectiveBinariesDir();
    PickPath(true, "Select the folder holding the NVIDIA NGX DLLs", Exists(current) ? current : Home(),
             [](const std::string& src) {
                 const std::string dest = DefaultBinariesDir();
                 MakeDirs(dest);
                 // The same set the CLI copies. nvngx_dlssnr.dll is the only one the helper insists on.
                 static const char* const patterns[] = {"nvngx_dlssnr.dll", "nvngx.dll", "nvapi64.dll", "sl.*.dll",
                                                        "*.license.txt"};
                 std::vector<std::string> copied, failed;
                 if (GDir* d = g_dir_open(src.c_str(), 0, nullptr)) {
                     while (const gchar* n = g_dir_read_name(d)) {
                         bool match = false;
                         for (const char* p : patterns) match = match || g_pattern_match_simple(p, n);
                         if (!match) continue;
                         GFile* from = g_file_new_for_path((src + "/" + n).c_str());
                         GFile* to = g_file_new_for_path((dest + "/" + n).c_str());
                         GError* err = nullptr;
                         if (g_file_copy(from, to, G_FILE_COPY_OVERWRITE, nullptr, nullptr, nullptr, &err))
                             copied.push_back(n);
                         else
                             failed.push_back(n);
                         if (err) g_error_free(err);
                         g_object_unref(from);
                         g_object_unref(to);
                     }
                     g_dir_close(d);
                 }
                 if (copied.empty()) {
                     Alert("No NVIDIA NGX DLLs were found",
                           "Nothing to import in " + src + ".\nPick the folder that contains nvngx_dlssnr.dll.");
                     return;
                 }
                 A.binariesPath = dest;
                 if (A.binariesRow) adw_action_row_set_subtitle(ADW_ACTION_ROW(A.binariesRow), dest.c_str());
                 SaveConfig();
                 std::string detail = "Imported into " + dest + ":\n";
                 for (const std::string& c : copied) detail += "  " + c + "\n";
                 if (!failed.empty()) {
                     detail += "\nCould not copy:\n";
                     for (const std::string& c : failed) detail += "  " + c + "\n";
                 }
                 if (!Exists(dest + "/nvngx_dlssnr.dll"))
                     detail += "\nnvngx_dlssnr.dll was not among them, so neural processing stays off.";
                 else if (A.helperRunning)
                     detail += "\nThe helper is running: restart it to load the new files.";
                 else
                     detail += "\nStart the helper to use them.";
                 Alert("NGX binaries imported", detail);
             });
}

void OpenBinariesFolder() {
    MakeDirs(EffectiveBinariesDir());
    OpenPath(EffectiveBinariesDir());
}

void OnImport(GtkButton*, gpointer) { ImportBinaries(); }
void OnOpenBinaries(GtkButton*, gpointer) { OpenBinariesFolder(); }
void OnOpenLog(GtkButton*, gpointer) { OpenPath(A.logPath); }

void OnResetAll(GtkButton*, gpointer) {
    Confirm("Reset every setting to its default?", "The helper rebuilds its features from the defaults.", "Reset",
            [] { ApplyDefaults(); });
}

void OnOpacity(GtkRange* r, gpointer) {
    const double v = gtk_range_get_value(r);
    A.opacity = v / 100.0;
    gtk_label_set_text(GTK_LABEL(A.opacityLabel), Fmt("%.0f%%", v).c_str());
    ApplyOpacity(A.opacity);
    SaveGtkIni();
}

void OnSolid(GtkButton*, gpointer) { gtk_range_set_value(GTK_RANGE(A.opacityScale), 100); }

void OnScheme(GObject* o, GParamSpec*, gpointer) {
    const guint s = adw_combo_row_get_selected(ADW_COMBO_ROW(o));
    if (s > 2) return;
    A.colorScheme = int(s);
    ApplyColorScheme();
    SaveGtkIni();
}

void UpdateTrayRow() {
    if (!A.trayStatusRow) return;
    const char* text = !A.trayOn ? "The tray icon is off."
                       : T.available ? "Connected: the icon is in your system tray."
                                     : "No system tray found yet. Until one is available, closing the window quits.";
    adw_action_row_set_subtitle(ADW_ACTION_ROW(A.trayStatusRow), text);
    if (A.closeToTrayRow) gtk_widget_set_sensitive(A.closeToTrayRow, A.trayOn);
}

void OnTraySwitch(GObject* o, GParamSpec*, gpointer) {
    A.trayOn = adw_switch_row_get_active(ADW_SWITCH_ROW(o));
    SaveGtkIni();
    SyncTray();
    UpdateTrayRow();
}

void OnCloseToTraySwitch(GObject* o, GParamSpec*, gpointer) {
    A.closeToTray = adw_switch_row_get_active(ADW_SWITCH_ROW(o));
    SaveGtkIni();
}

void OnStartHelperSwitch(GObject* o, GParamSpec*, gpointer) {
    A.startHelperOnOpen = adw_switch_row_get_active(ADW_SWITCH_ROW(o));
    SaveGtkIni();
}

void OnAutostartSwitch(GObject* o, GParamSpec*, gpointer) {
    if (A.reloading) return;
    const bool on = adw_switch_row_get_active(ADW_SWITCH_ROW(o));
    if (!SetAutostart(on)) {
        Toast("Could not write the autostart entry");
        A.reloading = true;
        adw_switch_row_set_active(ADW_SWITCH_ROW(o), AutostartEnabled());
        A.reloading = false;
        return;
    }
    Toast(on ? "DLSS5-NR-VKLayer Enhanced starts at login" : "Autostart removed");
}

void BuildTraySection(GtkWidget* page) {
    Section s = AddSection(page, "System tray and startup", "brown",
                           "Keep DLSS5-NR-VKLayer Enhanced one click away in the system tray. Left-click the icon to show or hide "
                           "the window; right-click for the helper and neural rendering.");
    GtkWidget* tray = Append(s, Titled(adw_switch_row_new(), "Show a tray icon",
                                       "Green while the helper runs, grey when it does not."));
    adw_switch_row_set_active(ADW_SWITCH_ROW(tray), A.trayOn);
    g_signal_connect(tray, "notify::active", G_CALLBACK(OnTraySwitch), nullptr);
    LinuxOnlyRow(tray);

    A.closeToTrayRow = Append(s, Titled(adw_switch_row_new(), "Closing the window keeps it in the tray",
                                        "The helper keeps running. Quit from the tray menu to stop everything."));
    adw_switch_row_set_active(ADW_SWITCH_ROW(A.closeToTrayRow), A.closeToTray);
    g_signal_connect(A.closeToTrayRow, "notify::active", G_CALLBACK(OnCloseToTraySwitch), nullptr);
    LinuxOnlyRow(A.closeToTrayRow);

    GtkWidget* login = Append(s, Titled(adw_switch_row_new(),
                                        kNativeWindows ? "Start at login" : "Start at login, minimized to the tray",
                                        kNativeWindows ? "Adds this window to Windows' startup apps."
                                                       : "Adds an autostart entry. With the tray icon on, the window "
                                                         "stays hidden until you open it."));
    adw_switch_row_set_active(ADW_SWITCH_ROW(login), AutostartEnabled());
    g_signal_connect(login, "notify::active", G_CALLBACK(OnAutostartSwitch), nullptr);

    GtkWidget* helper = Append(s, Titled(adw_switch_row_new(), "Start the helper when the app starts",
                                         "With autostart on, the helper is ready before you launch a game."));
    adw_switch_row_set_active(ADW_SWITCH_ROW(helper), A.startHelperOnOpen);
    g_signal_connect(helper, "notify::active", G_CALLBACK(OnStartHelperSwitch), nullptr);

    // The Inspect tab's Auto-inject switch, here too: both show the same setting.
    A.autoInjectSettingsRow = Append(s, Titled(adw_switch_row_new(), "Auto-inject",
                                               "Loads the layer, asleep, into every Vulkan game started from now on. "
                                               "Wake it with Inject or the inject key."));
    adw_switch_row_set_active(ADW_SWITCH_ROW(A.autoInjectSettingsRow), autoinject::On());
    g_signal_connect(A.autoInjectSettingsRow, "notify::active", G_CALLBACK(OnAutoInjectSwitch), nullptr);

    A.trayStatusRow = ActionRow(s, "Tray status");
    UpdateTrayRow();
    LinuxOnlyRow(A.trayStatusRow);
}

// ── streaming window: a KWin rule that keeps chiaki-ng at one size ──
//
// chiaki-ng's menu window is 1920x1172 and its stream 1920x1080, so every connect and disconnect is a
// size change for the helper. A KWin window rule pins the window to one size. It is written with KDE's
// own kreadconfig6/kwriteconfig6 (so kwinrulesrc keeps KDE's format) under a group this app owns, and
// KWin is asked to reload. The rule also drops the title bar, so the size is the picture, not the frame.
namespace kwinrule {

const char* kGroup = "dlssnr-chiaki-ng-size";
const char* kKeys[] = {"Description", "wmclass", "wmclassmatch", "wmclasscomplete", "types", "size", "sizerule",
                       "noborder", "noborderrule", "decorationpolicy", "decorationpolicyrule", "position", "positionrule"};

bool OnKde() {
    const std::string d = Env("XDG_CURRENT_DESKTOP");
    return d.find("KDE") != std::string::npos;
}

std::string Tool(const char* base) {
    for (const char* v : {"6", "5"}) {
        char* p = g_find_program_in_path((std::string(base) + v).c_str());
        if (p) {
            std::string r = p;
            g_free(p);
            return r;
        }
    }
    return std::string();
}

bool Run(const std::vector<std::string>& args, std::string* out = nullptr) {
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    gchar* so = nullptr;
    gint status = 0;
    const gboolean ok = g_spawn_sync(nullptr, argv.data(), nullptr, G_SPAWN_STDERR_TO_DEV_NULL, nullptr, nullptr,
                                     &so, nullptr, &status, nullptr);
    if (out) *out = so ? Trim(so) : std::string();
    g_free(so);
    return ok && g_spawn_check_wait_status(status, nullptr);
}

std::string Read(const char* group, const char* key) {
    const std::string tool = Tool("kreadconfig");
    std::string v;
    if (tool.empty() || !Run({tool, "--file", "kwinrulesrc", "--group", group, "--key", key}, &v)) return {};
    return v;
}

bool Write(const char* group, const char* key, const std::string& value) {
    const std::string tool = Tool("kwriteconfig");
    return !tool.empty() && Run({tool, "--file", "kwinrulesrc", "--group", group, "--key", key, value});
}

bool Delete(const char* group, const char* key) {
    const std::string tool = Tool("kwriteconfig");
    return !tool.empty() && Run({tool, "--file", "kwinrulesrc", "--group", group, "--key", key, "--delete"});
}

// Plasma keeps the list of rules in [General] as rules= plus count= (older) or Order= (newer; KWin
// rewrites the file to it on load). Whichever the file has is the one read and written.
// An empty Order falls back to rules=/count=, which KWin converts again on its next load.
bool NewFormat() { return !Read("General", "Order").empty(); }

std::vector<std::string> RuleList() {
    std::vector<std::string> out;
    const std::string v = Read("General", NewFormat() ? "Order" : "rules");
    size_t start = 0;
    while (start <= v.size()) {
        const size_t comma = v.find(',', start);
        const std::string item = Trim(v.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

bool SaveRuleList(const std::vector<std::string>& rules) {
    std::string joined;
    for (const auto& r : rules) joined += (joined.empty() ? "" : ",") + r;
    if (NewFormat()) return Write("General", "Order", joined);
    return Write("General", "rules", joined) && Write("General", "count", std::to_string(rules.size()));
}

bool Enabled() {
    const auto rules = RuleList();
    return std::find(rules.begin(), rules.end(), kGroup) != rules.end();
}

// "1920x1080" from the rule, or the default.
std::string CurrentSize() {
    std::string v = Read(kGroup, "size");
    std::replace(v.begin(), v.end(), ',', 'x');
    return v.empty() ? std::string("1920x1080") : v;
}

void ReloadKwin() {
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return;
    g_dbus_connection_call(bus, "org.kde.KWin", "/KWin", "org.kde.KWin", "reconfigure", nullptr, nullptr,
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, nullptr, nullptr, nullptr);
    g_object_unref(bus);
}

bool ParseSize(const std::string& text, unsigned* w, unsigned* h) {
    return sscanf(text.c_str(), "%u%*[x, ]%u", w, h) == 2 && *w >= 320 && *h >= 200 && *w <= 16384 && *h <= 16384;
}

bool Set(bool on, unsigned w, unsigned h) {
    if (Tool("kwriteconfig").empty()) return false;
    auto rules = RuleList();
    rules.erase(std::remove(rules.begin(), rules.end(), std::string(kGroup)), rules.end());
    bool ok = true;
    if (on) {
        ok = Write(kGroup, "Description", Fmt("DLSS5-NR-VKLayer Enhanced: chiaki-ng at %ux%u", w, h)) &&
             Write(kGroup, "wmclass", "chiaki") && Write(kGroup, "wmclassmatch", "2") &&  // 2 = substring
             Write(kGroup, "wmclasscomplete", "false") && Write(kGroup, "types", "1") &&  // normal windows
             Write(kGroup, "size", Fmt("%u,%u", w, h)) && Write(kGroup, "sizerule", "2") &&  // 2 = force
             // No title bar, said both ways: newer KWin reads decorationpolicy, older noborder.
             Write(kGroup, "noborder", "true") && Write(kGroup, "noborderrule", "2") &&
             Write(kGroup, "decorationpolicy", "none") && Write(kGroup, "decorationpolicyrule", "2") &&
             // With no title bar it is moved with Super + drag; KWin remembers where it was left.
             Write(kGroup, "positionrule", "4");  // 4 = remember
        rules.push_back(kGroup);
    } else {
        for (const char* k : kKeys) Delete(kGroup, k);
    }
    ok = SaveRuleList(rules) && ok;
    ReloadKwin();
    return ok;
}

GtkWidget* g_switch = nullptr;
GtkWidget* g_size = nullptr;

}  // namespace kwinrule

void OnKwinRuleApply(bool on) {
    unsigned w = 1920, h = 1080;
    const std::string text = gtk_editable_get_text(GTK_EDITABLE(kwinrule::g_size));
    if (!kwinrule::ParseSize(text, &w, &h)) {
        Toast("Size should look like 1920x1080");
        // Back to the size in use, so a bad entry never sticks.
        gtk_editable_set_text(GTK_EDITABLE(kwinrule::g_size), kwinrule::CurrentSize().c_str());
        if (on && !kwinrule::Enabled()) {
            A.reloading = true;
            adw_switch_row_set_active(ADW_SWITCH_ROW(kwinrule::g_switch), FALSE);
            A.reloading = false;
        }
        return;
    }
    if (!kwinrule::Set(on, w, h)) {
        Toast("Could not write the KWin rule (is kwriteconfig6 installed?)");
        A.reloading = true;
        adw_switch_row_set_active(ADW_SWITCH_ROW(kwinrule::g_switch), kwinrule::Enabled());
        A.reloading = false;
        return;
    }
    Toast(on ? Fmt("chiaki-ng is kept at %ux%u", w, h) : std::string("chiaki-ng window rule removed"));
}

void OnKwinRuleSwitch(GObject* o, GParamSpec*, gpointer) {
    if (A.reloading) return;
    OnKwinRuleApply(adw_switch_row_get_active(ADW_SWITCH_ROW(o)));
}

void OnKwinRuleSize(AdwEntryRow*, gpointer) {
    if (adw_switch_row_get_active(ADW_SWITCH_ROW(kwinrule::g_switch))) OnKwinRuleApply(true);
}

void BuildStreamSection(GtkWidget* page) {
    Section s = AddSection(page, "Streaming window", "yellow",
                           "chiaki-ng's menu is 1920x1172 and its stream 1920x1080, so every connect is a resize. "
                           "This adds a KDE window rule that keeps every chiaki-ng window at one size, without a "
                           "title bar, where you last left it. Move it with Super + drag. Remove it here at any time.");
    LinuxOnly(s);
    const bool kde = kwinrule::OnKde() && !kwinrule::Tool("kwriteconfig").empty();
    kwinrule::g_switch = Append(s, Titled(adw_switch_row_new(), "Keep chiaki-ng at a fixed size",
                                          kde ? "KWin window rule \"DLSS5-NR-VKLayer Enhanced: chiaki-ng\"."
                                              : "Needs KDE Plasma (KWin and kwriteconfig6)."));
    kwinrule::g_size = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(kwinrule::g_size), "Size (press Enter to apply)");
    gtk_editable_set_text(GTK_EDITABLE(kwinrule::g_size), kde ? kwinrule::CurrentSize().c_str() : "1920x1080");
    GtkWidget* def = gtk_button_new_from_icon_name("edit-undo-symbolic");
    gtk_widget_add_css_class(def, "flat");
    gtk_widget_set_valign(def, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(def, "Back to 1920x1080, the size of chiaki-ng's stream");
    g_signal_connect(def, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
                         gtk_editable_set_text(GTK_EDITABLE(kwinrule::g_size), "1920x1080");
                         if (adw_switch_row_get_active(ADW_SWITCH_ROW(kwinrule::g_switch))) OnKwinRuleApply(true);
                     }), nullptr);
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(kwinrule::g_size), def);
    Append(s, kwinrule::g_size);
    if (!kde) {
        gtk_widget_set_sensitive(kwinrule::g_switch, FALSE);
        gtk_widget_set_sensitive(kwinrule::g_size, FALSE);
        return;
    }
    A.reloading = true;
    adw_switch_row_set_active(ADW_SWITCH_ROW(kwinrule::g_switch), kwinrule::Enabled());
    A.reloading = false;
    g_signal_connect(kwinrule::g_switch, "notify::active", G_CALLBACK(OnKwinRuleSwitch), nullptr);
    g_signal_connect(kwinrule::g_size, "entry-activated", G_CALLBACK(OnKwinRuleSize), nullptr);
}

void BuildSettings(GtkWidget* stack) {
    GtkWidget* page = AddPage(stack, "settings", "Settings", "emblem-system-symbolic");
    {
        Section s = AddSection(page, "Runner", "blue",
                               "Proton or Wine for the helper, which is a Windows program because the model is a "
                               "Windows DLL. Not what the game runs under: native Linux games work with this set too.");
        LinuxOnly(s);  // on Windows the helper runs natively, with no Proton or Wine
        A.runnerRow = Append(s, Titled(adw_combo_row_new(), "Runner", "Found Proton builds and system Wine."));
        A.runnerEntry = adw_entry_row_new();
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(A.runnerEntry), "Path (press Enter to use a typed path)");
        GtkWidget* browse = Button("Browse…");
        gtk_widget_add_css_class(browse, "flat");
        adw_entry_row_add_suffix(ADW_ENTRY_ROW(A.runnerEntry), browse);
        Append(s, A.runnerEntry);
        PopulateRunners();
        g_signal_connect(A.runnerRow, "notify::selected", G_CALLBACK(OnRunnerSelected), nullptr);
        g_signal_connect(A.runnerEntry, "entry-activated", G_CALLBACK(OnRunnerApply), nullptr);
        g_signal_connect(browse, "clicked", G_CALLBACK(OnRunnerBrowse), nullptr);
    }
    {
        Section s = AddSection(page, "NVIDIA NGX binaries", "green",
                               "NVIDIA's files are not shipped with this package: import your own copy. Restart the "
                               "helper afterwards.");
        A.binariesRow = ActionRow(s, "Folder", EffectiveBinariesDir().c_str());
        GtkWidget* open = Button("Open");
        gtk_widget_add_css_class(open, "flat");
        g_signal_connect(open, "clicked", G_CALLBACK(OnOpenBinaries), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(A.binariesRow), open);
        GtkWidget* row = ActionRow(s, "Import binaries",
                                   "Copies nvngx_dlssnr.dll, and nvngx.dll, nvapi64.dll and sl.*.dll if present.");
        GtkWidget* imp = Button("Import…");
        g_signal_connect(imp, "clicked", G_CALLBACK(OnImport), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), imp);
    }
    {
        Section s = AddSection(page, "Behaviour", "orange");
        AddInt(s, "Rebuild spacing (ms)", &ShmHeader::rebuildSettleMs, 0, 5000,
               "How long the helper waits after a model setting changes before it rebuilds.\n"
               "Also the gap between one rebuild and the next. Raise it if the model ever stops answering after a "
               "settings change.");
    }
    {
        Section s = AddSection(page, "Appearance", "purple",
                               kNativeWindows
                                   ? "Lower opacity lets your desktop show through, for an acrylic look. Windows "
                                     "blurs what is behind the window."
                                   : "Lower opacity lets your desktop show through, for an acrylic look. The blur behind "
                                     "the window is done by your compositor: on KDE, turn on the Blur effect (or Better "
                                     "Blur's \"force blur\" for io.github.dlss5vklayer.gui).");
        GtkWidget* scheme = Append(s, Titled(ComboRow({"Follow the system", "Light", "Dark"}), "Style",
                                             "Light or dark, or whatever the desktop uses."));
        adw_combo_row_set_selected(ADW_COMBO_ROW(scheme), guint(A.colorScheme));
        g_signal_connect(scheme, "notify::selected", G_CALLBACK(OnScheme), nullptr);

        GtkWidget* title = ActionRow(s, "Background opacity");
        A.opacityLabel = gtk_label_new(nullptr);
        gtk_widget_add_css_class(A.opacityLabel, "numeric");
        adw_action_row_add_suffix(ADW_ACTION_ROW(title), A.opacityLabel);
        A.opacityScale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, kMinOpacity * 100.0, 100.0, 1.0);
        gtk_scale_set_draw_value(GTK_SCALE(A.opacityScale), FALSE);
        gtk_widget_set_hexpand(A.opacityScale, TRUE);
        gtk_range_set_value(GTK_RANGE(A.opacityScale), std::round(A.opacity * 100.0));
        gtk_label_set_text(GTK_LABEL(A.opacityLabel), Fmt("%.0f%%", std::round(A.opacity * 100.0)).c_str());
        GtkWidget* holder = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_margin_start(holder, 14);
        gtk_widget_set_margin_end(holder, 14);
        gtk_widget_set_margin_top(holder, 6);
        gtk_widget_set_margin_bottom(holder, 10);
        gtk_box_append(GTK_BOX(holder), A.opacityScale);
        GtkWidget* scaleRow = gtk_list_box_row_new();
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(scaleRow), FALSE);
        gtk_widget_set_focusable(scaleRow, FALSE);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(scaleRow), holder);
        Append(s, scaleRow);
        g_signal_connect(A.opacityScale, "value-changed", G_CALLBACK(OnOpacity), nullptr);

        GtkWidget* solid = ActionRow(s, "Solid window", "Back to the normal opaque look.");
        GtkWidget* reset = Button("Reset");
        g_signal_connect(reset, "clicked", G_CALLBACK(OnSolid), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(solid), reset);
    }
    {
        // The Wayland app ID, which KDE Window Rules and blur effects match the window by.
        Section s = AddSection(page, "Window Identity", "purple",
                               "Use this in KDE Window Rules or in a blur effect's window class list.");
        LinuxOnly(s);
        GtkWidget* row = ActionRow(s, "Window Class (Wayland app ID)", kAppId);
        gtk_widget_add_css_class(row, "property");
        adw_action_row_set_subtitle_selectable(ADW_ACTION_ROW(row), TRUE);
        GtkWidget* copy = gtk_button_new_from_icon_name("edit-copy-symbolic");
        gtk_widget_add_css_class(copy, "flat");
        gtk_widget_set_valign(copy, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(copy, "Copy to the clipboard");
        g_signal_connect(copy, "clicked", G_CALLBACK(+[](GtkButton* b, gpointer) {
                             gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(b)), kAppId);
                             gtk_button_set_icon_name(b, "object-select-symbolic");
                             gtk_widget_set_tooltip_text(GTK_WIDGET(b), "Copied");
                             g_object_ref(b);  // kept alive until the icon is back
                             g_timeout_add_once(1500, [](gpointer p) {
                                 gtk_button_set_icon_name(GTK_BUTTON(p), "edit-copy-symbolic");
                                 gtk_widget_set_tooltip_text(GTK_WIDGET(p), "Copy to the clipboard");
                                 g_object_unref(p);
                             }, b);
                         }), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), copy);
    }
    {
        BuildTraySection(page);
    }
    {
        BuildStreamSection(page);
    }
    {
        update::BuildSection(page);
    }
    {
        Section s = AddSection(page, "Maintenance", "red");
        GtkWidget* log = ActionRow(s, "Helper log", A.logPath.c_str());
        GtkWidget* open = Button("Open");
        g_signal_connect(open, "clicked", G_CALLBACK(OnOpenLog), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(log), open);
        const std::string stateDir = Dirname(DefaultLogPath());
        static const char* const kLogs[][3] = {
            {"Window log", "gui.log", "This window's warnings, and a backtrace if it crashes. The last run's is gui.log.old."},
            {"Layer log", "layer.log", "Every program the layer runs in, one line each, with its pid and name."},
        };
        {
            // What changed in each version: CHANGELOG.md beside the logo in the documentation folder.
            const std::string changelog =
                kNativeWindows ? Dirname(SelfExe()) + "/CHANGELOG.md"
                               : Env("XDG_DATA_HOME", Home() + "/.local/share") + "/doc/dlssnr/CHANGELOG.md";
            GtkWidget* row = ActionRow(s, "Changelog", "What changed in each version.");
            adw_action_row_set_subtitle(ADW_ACTION_ROW(row), (std::string("Version ") + DLSSNR_VERSION + "  -  NEW BUILD " __DATE__ " " __TIME__ " UTC").c_str());
            GtkWidget* b = Button("Open");
            g_object_set_data_full(G_OBJECT(b), "dlssnr-path", g_strdup(changelog.c_str()), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer) {
                                 // The user's install first, then a system-wide one.
                                 std::string path = static_cast<const char*>(g_object_get_data(G_OBJECT(btn), "dlssnr-path"));
                                 if (!Exists(path)) path = "/usr/share/doc/dlssnr/CHANGELOG.md";
                                 OpenPath(path);
                             }), nullptr);
            adw_action_row_add_suffix(ADW_ACTION_ROW(row), b);
        }
        for (const auto& item : kLogs) {
            const std::string path = stateDir + "/" + item[1];
            GtkWidget* row = ActionRow(s, item[0], item[2]);
            adw_action_row_set_subtitle(ADW_ACTION_ROW(row), path.c_str());
            gtk_widget_set_tooltip_text(row, item[2]);
            GtkWidget* b = Button("Open");
            g_object_set_data_full(G_OBJECT(b), "dlssnr-path", g_strdup(path.c_str()), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton* btn, gpointer) {
                                 OpenPath(static_cast<const char*>(g_object_get_data(G_OBJECT(btn), "dlssnr-path")));
                             }), nullptr);
            adw_action_row_add_suffix(ADW_ACTION_ROW(row), b);
        }
        GtkWidget* reset = ActionRow(s, "Reset all settings", "Every setting back to its default.");
        GtkWidget* btn = Button("Reset…", "destructive-action");
        g_signal_connect(btn, "clicked", G_CALLBACK(OnResetAll), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(reset), btn);
    }
}

// ── helper process ──────────────────────────────────────────────────────────────────────────────
bool RunHelperCli(const char* verb) {
    if (A.helperCli.empty()) A.helperCli = FindHelperCli();
    if (A.helperCli.empty()) return false;
#ifdef _WIN32
    // Stop is the quit flag alone; the helper sees it within a frame. Start runs the exe itself, with
    // no console window, from its own folder, told where the shared file and its log are.
    if (strcmp(verb, "start") != 0) return true;
    g_setenv("DLSSNR_SHM", A.shmPath.c_str(), TRUE);
    g_setenv("DLSSNR_LOG", A.logPath.c_str(), TRUE);
    std::wstring exe = dlssnr::plat::Wide(A.helperCli);
    std::wstring cmd = L"\"" + exe + L"\"";
    const std::wstring dir = dlssnr::plat::Wide(Dirname(A.helperCli));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(),
                        &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#endif
    gchar* argv[] = {const_cast<gchar*>(A.helperCli.c_str()), const_cast<gchar*>(verb), nullptr};
    GError* err = nullptr;
    const bool ok = g_spawn_async(nullptr, argv, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, &err);
    if (err) g_error_free(err);
    return ok;
}

void StartHelper() {
    if (!EnsureShm()) {
        Alert("Could not open the shared memory file", A.shmPath);
        return;
    }
    if (A.hdr) A.hdr->quit.store(0);
    SaveConfig();
    if (!RunHelperCli("start")) {
        Alert(kNativeWindows ? "dlssnr_helper.exe was not found" : "dlssnr-helper was not found",
              kNativeWindows ? "Run install.ps1, or put dlssnr_helper.exe beside this program."
                             : "Run ./local_install.sh, or set DLSSNR_HELPER_CLI.");
        return;
    }
    gtk_widget_set_sensitive(A.helperBtn, FALSE);
    Toast("Starting the helper…");
}

void StopHelper() {
    if (A.hdr) A.hdr->quit.store(1);
    RunHelperCli("stop");
    gtk_widget_set_sensitive(A.helperBtn, FALSE);
    Toast("Stopping the helper…");
}

void OnHelperBtn(GtkButton*, gpointer) {
    if (A.helperRunning) StopHelper();
    else StartHelper();
}

void UpdateHelperBtn() {
    if (A.headerIcon)
        gtk_image_set_from_icon_name(GTK_IMAGE(A.headerIcon),
                                     (std::string(kAppId) + (A.helperRunning ? "" : "-off")).c_str());
    gtk_widget_set_sensitive(A.helperBtn, TRUE);
    gtk_button_set_label(GTK_BUTTON(A.helperBtn), A.helperRunning ? "Stop helper" : "Start helper");
    if (A.helperRunning) {
        gtk_widget_remove_css_class(A.helperBtn, "suggested-action");
        gtk_widget_add_css_class(A.helperBtn, "destructive-action");
    } else {
        gtk_widget_remove_css_class(A.helperBtn, "destructive-action");
        gtk_widget_add_css_class(A.helperBtn, "suggested-action");
    }
}

void MaybePromptImport() {
    if (!BinariesMissing()) return;
    Choose("NVIDIA NGX binaries not found",
           "The model's DLL (nvngx_dlssnr.dll) is not in " + EffectiveBinariesDir() +
               ", so neural processing stays off and games present their own frames.\n\n"
               "Import it from a folder you own, or open the folder to place the files yourself. These are NVIDIA's "
               "files and are not shipped with this package.",
           {"Later", "Open folder", "Import…"}, 0, 2, [](int which) {
               if (which == 1) OpenBinariesFolder();
               else if (which == 2) ImportBinaries();
           });
}

// ── the poll ────────────────────────────────────────────────────────────────────────────────────
void UpdateStatus() {
    ReloadAll();
    ReloadToggleKey();
    UpdateCompositionVisibility();

    const bool wasRunning = A.helperRunning;
    A.helperRunning = HelperRunningNow();
    if (wasRunning != A.helperRunning || !gtk_widget_get_sensitive(A.helperBtn) || A.firstPoll) UpdateHelperBtn();
    UpdateInjectUi();

    ShmHeader* h = A.hdr;
    const bool mismatch = h && (h->magic.load() != kShmMagic || h->version.load() != kShmVersion);

    std::string state = "shared memory not attached";
    bool active = false, idle = false, layerAlive = false;
    double fps = 0.0, answers = 0.0;
    const gint64 now = g_get_monotonic_time();
    const double dt = A.lastPollUs ? double(now - A.lastPollUs) / 1e6 : 0.0;
    A.lastPollUs = now;
    if (h && !mismatch) {
        static const char* const kStates[] = {"starting", "no Vulkan device", "no NGX binaries",
                                              "the model would not start", "running", "stopped"};
        const uint32_t hs = h->helperState.load();
        state = hs < 6 ? kStates[hs] : "unknown";
        if (!A.helperRunning) state = "not running";
        const std::string why = ShmLoadString(h->helperReasonSeq, h->helperReason, kReasonBytes);
        if (!why.empty() && A.helperRunning) state += " — " + why;

        // Active: frames moving right now. Idle: a live layer with its composition up but no new frames
        // (paused, occluded, alt-tabbed). The pid is checked: nothing clears it when a game crashes.
        const uint64_t frames = ShmLoad64(h->layerFramesLo, h->layerFramesHi);
        const uint64_t helperFrames = ShmLoad64(h->helperFramesLo, h->helperFramesHi);
        const uint32_t pid = h->layerPid.load();
        layerAlive = pid != 0 && PidAlive(pid);
        idle = layerAlive && h->layerCompositionUp.load();
        active = !A.firstPoll && idle && frames != A.lastLayerFrames;
        if (!A.firstPoll && dt > 0.0) {
            if (frames >= A.lastLayerFrames) fps = double(frames - A.lastLayerFrames) / dt;
            if (helperFrames >= A.lastHelperFrames) answers = double(helperFrames - A.lastHelperFrames) / dt;
        }
        {
            const uint32_t gen = h->layerGenFrames.load();
            A.genPerSec = (!A.firstPoll && dt > 0.0 && gen >= A.lastGenFrames) ? double(gen - A.lastGenFrames) / dt
                                                                                : 0.0;
            A.lastGenFrames = gen;
        }
        A.lastLayerFrames = frames;
        A.lastHelperFrames = helperFrames;
    }
    A.firstPoll = false;

    UpdateInfo(mismatch, layerAlive, idle, active, state, fps, answers);
    {
        std::string tip = mismatch ? std::string("Version mismatch") : active ? std::string("Active") : idle ? std::string("Idle") : std::string("Inactive");
        if (active && A.perf.live) tip += Fmt(" · %.0f FPS", A.perf.fps);
        tip += A.helperRunning ? " · helper running" : " · helper stopped";
        if (h && !mismatch) tip += h->enabled.load() ? " · NR on" : " · NR off";
        TrayRefresh(tip);
    }
    if (mismatch) return;  // never save into a mapping the other side keeps resetting

    // Persist a change made by anything (this window, shmctl, a script) without waiting for the close.
    if (ShmHeaderValid(h)) {
        const std::string b = SettingsBlob();
        if (b != A.lastSettingsBlob) {
            A.lastSettingsBlob = b;
            SaveConfig();
        }
    }
    UpdateProfileState();
}

// The helper builds frame generation for one mode and keeps it for its run. When another mode is chosen (the
// window, ENV_MOD, dlssnr-shmctl) and stays chosen for 1.5 s, the helper is restarted so it builds that one; F8
// switching it off and on keeps the mode and restarts nothing. Only once a helper has built it (fgBuilt).
// The monitors' highest refresh rate, in mHz, for the layer's limit in streaming apps (displayHz).
uint32_t HighestRefreshMhz() {
    GdkDisplay* display = gdk_display_get_default();
    GListModel* monitors = display ? gdk_display_get_monitors(display) : nullptr;
    uint32_t best = 0;
    const guint n = monitors ? g_list_model_get_n_items(monitors) : 0;
    for (guint i = 0; i < n; ++i) {
        GdkMonitor* m = GDK_MONITOR(g_list_model_get_item(monitors, i));
        if (!m) continue;
        const int r = gdk_monitor_get_refresh_rate(m);
        if (r > 0 && uint32_t(r) > best) best = uint32_t(r);
        g_object_unref(m);
    }
    return best;
}

void FgModeCheck() {
    ShmHeader* h = A.hdr;
    if (!h || h->magic.load() != kShmMagic || h->version.load() != kShmVersion) return;
    {
        const uint32_t hz = HighestRefreshMhz();
        if (hz && h->displayHz.load() != hz) h->displayHz.store(hz);
    }
    if (A.fgRestartPending) {
        // Stopped: start it again.
        if (!A.helperRunning && h->helperState.load() != kHelperRunning) {
            A.fgRestartPending = false;
            StartHelper();
        }
        return;
    }
    const uint32_t built = h->fgBuilt.load();
    uint32_t want = h->fgMode.load();
    if (want == 0) want = h->fgLastOn.load();
    // A streaming app: the layer's limit (what the monitor shows).
    const uint32_t cap = h->fgCap.load();
    if (cap >= 1 && want > cap) want = cap;
    if (!A.helperRunning || built == 0 || want == 0 || want > 5 || want == built) {
        A.fgMismatchSinceUs = 0;
        return;
    }
    const gint64 now = g_get_monotonic_time();
    if (!A.fgMismatchSinceUs) {
        A.fgMismatchSinceUs = now;
        return;
    }
    if (now - A.fgMismatchSinceUs < 1500000) return;
    A.fgMismatchSinceUs = 0;
    A.fgRestartPending = true;
    StopHelper();
    Toast(Fmt("Frame generation %ux: restarting the helper", want + 1));
}

gboolean OnTick(gpointer) {
    if (!A.win) return G_SOURCE_REMOVE;
    UpdateStatus();
    FgModeCheck();
    update::Refresh();
    return G_SOURCE_CONTINUE;
}

gboolean OnFirstIdle(gpointer) {
    if (WindowShown()) MaybePromptImport();
    return G_SOURCE_REMOVE;
}

// ── the window ──────────────────────────────────────────────────────────────────────────────────
std::string BuildCss() {
    // ENV_MOD's palette: libadwaita's named colours.
    static const char* const palette[][2] = {
        {"blue", "@blue_3"},     {"green", "@green_4"}, {"orange", "@orange_3"},  {"purple", "@purple_3"},
        {"red", "@red_3"},       {"yellow", "@yellow_4"}, {"brown", "@brown_3"}, {"gray", "alpha(currentColor, .5)"},
    };
    std::string css =
        ".catdot { border-radius: 7px; min-width: 14px; min-height: 14px; }\n"
        ".bigdot { border-radius: 11px; min-width: 22px; min-height: 22px; background-color: alpha(currentColor, .4); }\n"
        ".bigdot.st-active { background-color: @green_4; box-shadow: 0 0 12px alpha(@green_4, .7); }\n"
        ".bigdot.st-idle { background-color: @orange_3; }\n"
        ".bigdot.st-bad { background-color: @red_3; }\n"
        ".info-value { font-family: monospace; }\n"
        ".secicon { opacity: .75; }\n"
        // The logo banner on Info: a rounded card behind the logo. The logo sits centred, its tile about
        // 206 px left of the middle: a green glow behind the tile, a softer one under the words, a faint
        // circuit grid, a dark-green base and a thin glowing green edge. The light theme gets the same in
        // pale tones, so its dark lettering stays readable.
        ".logo-banner { border-radius: 18px; padding: 10px 12px; }\n"
        ".logo-banner.on-dark { background-color: #0c110e; background-image: "
        "radial-gradient(ellipse 190px 110px at calc(50% - 206px) 50%, alpha(#76b900, .42), transparent), "
        "radial-gradient(ellipse 420px 90px at calc(50% + 60px) 62%, alpha(#76b900, .14), transparent), "
        "radial-gradient(ellipse 700px 160px at 50% 130%, alpha(#a6e22e, .10), transparent), "
        "repeating-linear-gradient(90deg, alpha(#76b900, .05) 0px, alpha(#76b900, .05) 1px, transparent 1px, "
        "transparent 26px), "
        "repeating-linear-gradient(0deg, alpha(#76b900, .05) 0px, alpha(#76b900, .05) 1px, transparent 1px, "
        "transparent 26px), "
        "linear-gradient(135deg, #1a241d, #0a0f0b 55%, #111a13); "
        "box-shadow: inset 0 0 0 1px alpha(#76b900, .40), inset 0 -2px alpha(#76b900, .55), "
        "0 0 22px alpha(#76b900, .22), 0 6px 18px alpha(black, .35); }\n"
        ".logo-banner.on-light { background-color: #f3f8ec; background-image: "
        "radial-gradient(ellipse 190px 110px at calc(50% - 206px) 50%, alpha(#76b900, .30), transparent), "
        "radial-gradient(ellipse 420px 90px at calc(50% + 60px) 62%, alpha(#76b900, .10), transparent), "
        "repeating-linear-gradient(90deg, alpha(#3f7a00, .06) 0px, alpha(#3f7a00, .06) 1px, transparent 1px, "
        "transparent 26px), "
        "repeating-linear-gradient(0deg, alpha(#3f7a00, .06) 0px, alpha(#3f7a00, .06) 1px, transparent 1px, "
        "transparent 26px), "
        "linear-gradient(135deg, #ffffff, #eef5e4 60%, #f7fbf1); "
        "box-shadow: inset 0 0 0 1px alpha(#5a9a00, .35), inset 0 -2px alpha(#76b900, .50), "
        "0 0 16px alpha(#76b900, .15); }\n"
        // The title bar: a green glow behind the app icon (left), a faint green sheen fading across, and a
        // thin glowing green line along the bottom; a warm glow behind NEW BUILD while one is offered.
        "headerbar.dlss-header { background-image: "
        "radial-gradient(ellipse 150px 60px at 34px 50%, alpha(#76b900, .38), transparent), "
        "linear-gradient(90deg, alpha(#76b900, .16), alpha(#76b900, .05) 30%, transparent 55%, "
        "alpha(#76b900, .04) 85%, alpha(#76b900, .10)); "
        "box-shadow: inset 0 -1px alpha(#76b900, .55), 0 1px 6px alpha(#76b900, .25); }\n"
        "headerbar.dlss-header.update-offered { background-image: "
        "radial-gradient(ellipse 150px 60px at 34px 50%, alpha(#76b900, .38), transparent), "
        "radial-gradient(ellipse 130px 50px at 150px 50%, alpha(#ffd60a, .22), transparent), "
        "linear-gradient(90deg, alpha(#76b900, .16), alpha(#76b900, .05) 30%, transparent 55%, "
        "alpha(#76b900, .04) 85%, alpha(#76b900, .10)); }\n"
        R"FROST(
@keyframes frost-dlss {
  from { background-position: 0% 50%, 100% 50%, -40% 50%, 8% 100%, center, center; }
  to { background-position: 100% 50%, 0% 50%, 140% 50%, 92% 100%, center, center; }
}
headerbar.dlss-header {
  background-image: radial-gradient(ellipse 50% 100% at 50% 100%, alpha(#afff42, .31), transparent),
    radial-gradient(ellipse 50% 95% at 50% 0%, alpha(#50df93, .24), transparent),
    linear-gradient(64deg, transparent 26%, alpha(#afff42, .08) 47%, alpha(#afff42, .26) 49%, transparent 50%, alpha(#50df93, .11) 55%, transparent 72%),
    radial-gradient(ellipse 50% 100% at 50% 100%, alpha(#afff42, .95), transparent),
    none, linear-gradient(98deg, alpha(#50df93, .17), transparent 49%, alpha(#afff42, .10));
  background-repeat: no-repeat;
  background-size: 58% 100%, 48% 100%, 35% 100%, 24% 2px, 100% 100%, 100% 100%;
  background-position: 0% 50%, 100% 50%, -40% 50%, 8% 100%, center, center;
  animation: frost-dlss 8s ease-in-out infinite alternate;
}
headerbar.dlss-header:backdrop { animation-play-state: paused; }
headerbar.dlss-header.update-offered { background-image: radial-gradient(ellipse 50% 100% at 50% 100%, alpha(#afff42, .31), transparent),
    radial-gradient(ellipse 50% 95% at 50% 0%, alpha(#50df93, .24), transparent),
    linear-gradient(64deg, transparent 26%, alpha(#afff42, .08) 47%, alpha(#afff42, .26) 49%, transparent 50%, alpha(#50df93, .11) 55%, transparent 72%),
    radial-gradient(ellipse 50% 100% at 50% 100%, alpha(#afff42, .95), transparent),
    radial-gradient(ellipse 130px 50px at 150px 50%, alpha(#ffd60a, .22), transparent), linear-gradient(98deg, alpha(#50df93, .17), transparent 49%, alpha(#afff42, .10)); }
)FROST"
        // The NEW BUILD mark: yellow, glowing softly.
        "@keyframes new-build-glow { from { text-shadow: 0 0 4px alpha(#ffd60a, .55); } "
        "to { text-shadow: 0 0 10px alpha(#ffd60a, .95), 0 0 18px alpha(#ffb000, .55); } }\n"
        ".new-build { color: #ffd60a; animation: new-build-glow 1.6s ease-in-out infinite alternate; }\n"
        ".perf-big { font-family: monospace; font-size: 22pt; font-weight: 800; color: @green_4; }\n"
        ".perf-mid { font-family: monospace; font-size: 13pt; font-weight: 700; }\n"
        ".perf-fg { font-family: monospace; font-size: 9pt; font-weight: 800; color: @blue_3; }\n"
        ".perf-big.perf-idle, .perf-mid.perf-idle { color: alpha(currentColor, .45); font-size: 11pt; font-weight: 600; }\n"
        "row.secrow .title { font-weight: 600; }\n"
        // Two rows on one line (the layout editor): the holder is the list's row, the two inside it are
        // plain halves with a divider between them.
        ".pairrow { padding: 0; }\n"
        ".pairrow row.secrow { background: none; box-shadow: none; }\n"
        "list.pairlist { background: none; }\n"
        "list.pairlist row.secrow { border-left: none; }\n"
        "paned.pairpane > separator { min-width: 1px; background: none; }\n"
        ".layout-editing paned.pairpane > separator { min-width: 8px; background: alpha(@accent_bg_color, .55); }\n"
        ".layout-editing paned.pairpane > separator:hover { background: @accent_bg_color; }\n"
        // Rearrange mode.
        ".layout-editing row.secrow { outline: 1px dashed alpha(currentColor, .35); outline-offset: -3px; }\n"
        ".layout-editing row.secrow.dragging { opacity: .35; }\n"
        // The jiggle: every movable row wobbles while Rearrange mode is on, neighbours out of step so it
        // looks alive rather than mechanical. The row under the pointer holds still, so it is easy to grab
        // and to aim at. The desktop's "reduce animations" setting turns all of it off.
        "@keyframes dlssnr-jiggle-a { 0% { transform: rotate(-0.35deg) translateY(0px); } "
        "50% { transform: rotate(0.25deg) translateY(-0.5px); } 100% { transform: rotate(0.35deg) translateY(0px); } }\n"
        "@keyframes dlssnr-jiggle-b { 0% { transform: rotate(0.3deg) translateX(0.5px); } "
        "50% { transform: rotate(-0.2deg) translateX(0px); } 100% { transform: rotate(-0.35deg) translateX(-0.5px); } }\n"
        "@keyframes dlssnr-pulse { from { background-color: alpha(@accent_bg_color, .35); } "
        "to { background-color: alpha(@accent_bg_color, .85); } }\n"
        ".layout-editing row.secrow { animation: dlssnr-jiggle-a 260ms ease-in-out infinite alternate; }\n"
        ".layout-editing row.secrow:nth-child(even) { animation: dlssnr-jiggle-b 300ms ease-in-out infinite alternate; }\n"
        ".layout-editing row.secrow:nth-child(3n) { animation-duration: 230ms; animation-delay: 90ms; }\n"
        ".layout-editing row.secrow.pair-right { animation: dlssnr-jiggle-b 280ms ease-in-out 60ms infinite alternate; }\n"
        ".layout-editing row.secrow:hover, .layout-editing row.secrow.dragging { animation: none; }\n"
        ".layout-editing paned.pairpane > separator { animation: dlssnr-pulse 700ms ease-in-out infinite alternate; }\n"
        ".layout-editing paned.pairpane > separator:hover { animation: none; }\n"
        // Still while a row is in the air, so the target can be aimed at.
        ".layout-editing.layout-dragging row.secrow:nth-child(n), .layout-editing.layout-dragging paned.pairpane > separator { animation: none; }\n"
        // Where a dragged row will land: that part of the target lights up, with a firm edge.
        "row.secrow.drop-before { box-shadow: inset 0 3px @accent_bg_color; background-image: linear-gradient(to bottom, alpha(@accent_bg_color, .30) 0%, alpha(@accent_bg_color, .30) 50%, transparent 50%); }\n"
        "row.secrow.drop-after { box-shadow: inset 0 -3px @accent_bg_color; background-image: linear-gradient(to top, alpha(@accent_bg_color, .30) 0%, alpha(@accent_bg_color, .30) 50%, transparent 50%); }\n"
        "row.secrow.drop-left { box-shadow: inset 4px 0 @accent_bg_color; background-image: linear-gradient(to right, alpha(@accent_bg_color, .30) 0%, alpha(@accent_bg_color, .30) 50%, transparent 50%); }\n"
        "row.secrow.drop-right { box-shadow: inset -4px 0 @accent_bg_color; background-image: linear-gradient(to left, alpha(@accent_bg_color, .30) 0%, alpha(@accent_bg_color, .30) 50%, transparent 50%); }\n"
        ".drop-section { background-color: alpha(@accent_bg_color, .25); border-radius: 8px; }\n"
        ".layout-editing .section-empty > list { min-height: 44px; border: 2px dashed alpha(currentColor, .25); border-radius: 12px; background: none; }\n";
    for (const auto& p : palette) {
        css += std::string(".catdot.cat-") + p[0] + " { background-color: " + p[1] + "; }\n";
        css += std::string("row.secrow.cat-") + p[0] + " { border-left: 4px solid " + p[1] + "; }\n";
        css += std::string("list.pairlist.cat-") + p[0] + " { border-left: 4px solid " + p[1] + "; }\n";
    }
    return css;
}

gboolean OnClose(GtkWindow*, gpointer) {
    if (!g_quitting && A.trayOn && A.closeToTray && T.available) {
        HideToTray();  // the helper keeps running; Quit in the tray menu stops it
        return TRUE;
    }
    g_quitting = true;
    TrayStop();
    if (A.hdr) A.hdr->quit.store(1);
    SaveConfig();
    SaveGtkIni();
    RunHelperCli("stop");  // closing the window stops the helper, as the Qt window does
    A.win = nullptr;       // the poll stops itself from here on
    return FALSE;
}

// ── the window's own log, its crash report, and a safe start ────────────────────────────────────
// gui.log beside the helper's log: every GTK / libadwaita warning and critical (the early signs of the
// layout crash were exactly those, and they only reached the system journal), and on a crash the
// signal and a backtrace. The previous run's log is kept as gui.log.old. A crash leaves a marker, so
// the next start shows a banner with the log; two starts in a row that never got as far as a working
// window set the saved layout aside (layout.ini.crashed), so the window cannot crash-loop on it.
namespace crashlog {

int g_fd = -1;
char g_marker[1024] = "";
std::string g_dir, g_oldLog;
bool g_crashedLastTime = false;
bool g_safeStart = false;

void Put(const char* text) {
    if (g_fd < 0 || !text) return;
#ifdef _WIN32
    int r = _write(g_fd, text, unsigned(strlen(text)));
#else
    ssize_t r = write(g_fd, text, strlen(text));
#endif
    (void)r;
}

// Async-signal-safe: only write, open, close, backtrace (preloaded) and raise.
void OnFatal(int sig) {
    char num[16];
    int n = 0, v = sig;
    char rev[16];
    do { rev[n++] = char('0' + v % 10); v /= 10; } while (v && n < 15);
    for (int k = 0; k < n; ++k) num[k] = rev[n - 1 - k];
    num[n] = 0;
    Put("\n=== the window crashed: signal ");
    Put(num);
#ifdef _WIN32
    // No backtrace() on Windows: the crash itself is in Event Viewer (Application, event 1000) with the
    // faulting module and offset.
    Put(sig == SIGSEGV ? " (SIGSEGV)" : sig == SIGABRT ? " (SIGABRT)" : "");
    Put(" ===\nThe faulting module and offset are in Event Viewer: Windows Logs -> Application, event 1000.\n");
    if (g_marker[0]) {
        const int m = _open(g_marker, _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
        if (m >= 0) _close(m);
    }
#else
    Put(sig == SIGSEGV ? " (SIGSEGV)" : sig == SIGABRT ? " (SIGABRT)" : sig == SIGBUS ? " (SIGBUS)" : "");
    Put(" ===\nbacktrace (program+offset; addr2line -f -C -e ~/.local/bin/dlssnr-gui-gtk <offset> names them):\n");
    void* frames[64];
    const int count = backtrace(frames, 64);
    if (g_fd >= 0) backtrace_symbols_fd(frames, count, g_fd);
    if (g_marker[0]) {
        const int m = open(g_marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (m >= 0) close(m);
    }
#endif
    signal(sig, SIG_DFL);
    raise(sig);
}

GLogWriterOutput Writer(GLogLevelFlags level, const GLogField* fields, gsize n, gpointer) {
    if (g_fd >= 0 && (level & (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING | G_LOG_LEVEL_MESSAGE))) {
        gchar* line = g_log_writer_format_fields(level, fields, n, FALSE);
        GDateTime* now = g_date_time_new_now_local();
        gchar* when = g_date_time_format(now, "%H:%M:%S ");
        Put(when);
        Put(line);
        Put("\n");
        g_free(when);
        g_date_time_unref(now);
        g_free(line);
    }
    return g_log_writer_default(level, fields, n, nullptr);
}

std::string StartingPath() { return g_dir + "/gui.starting"; }

void Start() {
    g_dir = Dirname(DefaultLogPath());
    MakeDirs(g_dir);
    const std::string log = g_dir + "/gui.log";
    g_oldLog = log + ".old";
    const std::string marker = g_dir + "/gui.crashed";
    g_strlcpy(g_marker, marker.c_str(), sizeof(g_marker));
    if (Exists(marker)) {
        g_crashedLastTime = true;
        g_remove(marker.c_str());
    }
    if (Exists(log)) g_rename(log.c_str(), g_oldLog.c_str());
#ifdef _WIN32
    g_fd = _wopen(dlssnr::plat::Wide(log).c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_NOINHERIT | _O_BINARY,
                  _S_IREAD | _S_IWRITE);
#else
    g_fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
    {
        GDateTime* now = g_date_time_new_now_local();
        gchar* when = g_date_time_format(now, "%Y-%m-%d %H:%M:%S");
        Put(Fmt("DLSS5-NR-VKLayer Enhanced window log, started %s, pid %d\n", when, int(getpid())).c_str());
        g_free(when);
        g_date_time_unref(now);
    }

    // Starts that never reached a working window, in a row. Cleared a few seconds after the window is up.
    int failed = 0;
    {
        std::ifstream in(StartingPath());
        in >> failed;
    }
    if (failed >= 2) {
        const std::string layoutFile = ConfigDir() + "/layout.ini";
        if (Exists(layoutFile)) {
            g_rename(layoutFile.c_str(), (layoutFile + ".crashed").c_str());
            g_safeStart = true;
            Put("safe start: two failed starts in a row; the saved layout was set aside as layout.ini.crashed\n");
        }
        failed = 0;
    }
    {
        std::ofstream out(StartingPath(), std::ios::trunc);
        out << failed + 1 << "\n";
    }

#ifdef _WIN32
    for (int sig : {SIGSEGV, SIGFPE, SIGILL, SIGABRT}) signal(sig, OnFatal);
#else
    void* warm[1];
    backtrace(warm, 1);  // loads what backtrace needs now, not inside the signal handler
    struct sigaction sa{};
    sa.sa_handler = OnFatal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;
    for (int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) sigaction(sig, &sa, nullptr);
#endif
    g_log_set_writer_func(Writer, nullptr, nullptr);
}

gboolean StartedOk(gpointer) {
    std::ofstream out(StartingPath(), std::ios::trunc);
    out << 0 << "\n";
    return G_SOURCE_REMOVE;
}

void OnBannerOpen(AdwBanner* b, gpointer) {
    OpenPath(g_oldLog);
    adw_banner_set_revealed(b, FALSE);
}

// The banner over the pages when the last run crashed or this one started safe.
GtkWidget* MakeBanner() {
    if (!g_crashedLastTime && !g_safeStart) return nullptr;
    const char* text = g_safeStart && g_crashedLastTime
                           ? "The window crashed at start twice: your layout was set aside (layout.ini.crashed)"
                       : g_safeStart ? "Started without your saved layout (set aside as layout.ini.crashed)"
                                     : "The window crashed last time. Its log was kept for you.";
    GtkWidget* b = adw_banner_new(text);
    adw_banner_set_button_label(ADW_BANNER(b), "Open log");
    g_signal_connect(b, "button-clicked", G_CALLBACK(OnBannerOpen), nullptr);
    adw_banner_set_revealed(ADW_BANNER(b), TRUE);
    return b;
}

}  // namespace crashlog

// ── updates: the NEW BUILD mark and Settings -> Updates ──
//
// dlssnr-update (tools/) does the work: it checks both programs (this one and ENV_MOD) on a systemd user
// timer and writes ~/.cache/dlssnr/update.ini; ENV_MOD's window reads the same file. Here the header's
// NEW BUILD mark says "0.5.8 available" while a build is offered, and its popover shows what changed and
// runs the update in a terminal (fast-forward, build, install, restart). When nothing is offered the mark
// is the build stamp of a freshly installed build, as before, or hidden.
namespace update {

GtkWidget* g_mark = nullptr;     // the header's menu button
GtkWidget* g_label = nullptr;    // its two lines
GtkWidget* g_head = nullptr;     // the popover's first line
GtkWidget* g_notes = nullptr;    // the popover's text
GtkWidget* g_updateBtn = nullptr;
GtkWidget* g_checkedRow = nullptr;
GtkWidget* g_header = nullptr;   // the title bar: warmer while a build is offered
bool g_stamp = false;            // the build stamp is still due (the first starts of a build)
gint64 g_seen = -2;              // the state file's mtime last read
bool g_offered = false;

const char* const kIntervals[] = {"off", "6h", "12h", "daily", "weekly"};
const gint64 kIntervalSec[] = {0, 6 * 3600, 12 * 3600, 24 * 3600, 7 * 24 * 3600};

// Windows: %LOCALAPPDATA%\dlssnr\cache (written by update.ps1). Linux: ~/.cache/dlssnr (dlssnr-update).
std::string CacheDir() {
    return kNativeWindows ? ConfigDir() + "\\cache" : Env("XDG_CACHE_HOME", Home() + "/.cache") + "/dlssnr";
}
std::string StatePath() { return CacheDir() + "/update.ini"; }
std::string NotesPath() { return CacheDir() + "/update-notes.md"; }
std::string ConfigPath() { return ConfigDir() + "/update.ini"; }

std::string Get(const std::vector<std::pair<std::string, std::string>>& kv, const char* key) {
    std::string v;
    for (const auto& p : kv)
        if (p.first == key) v = p.second;
    return v;
}

// Linux: dlssnr-update. Windows: update.ps1, which install.ps1 puts beside the layer.
std::string Tool() {
    if (kNativeWindows) {
        const std::string ps = ConfigDir() + "\\layer\\update.ps1";
        return Exists(ps) ? ps : std::string();
    }
    const std::string own = Home() + "/.local/bin/dlssnr-update";
    if (Exists(own)) return own;
    gchar* found = g_find_program_in_path("dlssnr-update");
    std::string out = found ? found : "";
    g_free(found);
    return out;
}

bool Run(std::initializer_list<const char*> args) {
    const std::string tool = Tool();
    if (tool.empty()) {
        Toast(kNativeWindows ? "update.ps1 is not installed: run install.ps1 from a release zip once"
                             : "dlssnr-update is not installed: run local_install.sh once");
        return false;
    }
#ifdef _WIN32
    // PowerShell runs it: hidden for a check or a setting, in a console window of its own for the update
    // and the token prompt ("terminal", "token"), which wait for Enter at the end.
    const bool visible = args.size() && (strcmp(*args.begin(), "terminal") == 0 || strcmp(*args.begin(), "token") == 0);
    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass ";
    if (!visible) cmd += L"-WindowStyle Hidden ";
    cmd += L"-File \"" + dlssnr::plat::Wide(tool) + L"\"";
    for (const char* a : args) cmd += L" \"" + dlssnr::plat::Wide(a) + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, visible ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#endif
    std::vector<gchar*> argv;
    argv.push_back(const_cast<gchar*>(tool.c_str()));
    for (const char* a : args) argv.push_back(const_cast<gchar*>(a));
    argv.push_back(nullptr);
    GError* err = nullptr;
    const bool ok = g_spawn_async(nullptr, argv.data(), nullptr,
                                  GSpawnFlags(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL), nullptr,
                                  nullptr, nullptr, &err);
    if (err) g_error_free(err);
    return ok;
}

// The notice's second line, the same words as dlssnr-update's and ENV_MOD's.
std::string Headline(const std::vector<std::pair<std::string, std::string>>& st) {
    std::string out;
    if (Get(st, "vklayer_state") == "update") {
        const std::string v = Get(st, "vklayer_latest");
        out = v.find("commit") != std::string::npos ? "DLSS5-NR-VKLayer: " + v : v + " available";
    } else if (Get(st, "vklayer_state") == "system") {
        // Installed by the package manager: the update comes with the system's, not from here.
        out = Get(st, "vklayer_latest") + " available: it comes with the system update. Run pala -Syu";
    }
    if (Get(st, "envmod_state") == "update") {
        const std::string v = Get(st, "envmod_latest");
        const std::string e = v.find("commit") != std::string::npos ? "ENV_MOD: " + v : "ENV_MOD " + v + " available";
        out += (out.empty() ? "" : " · ") + e;
    }
    return out;
}

int IntervalIndex() {
    const std::string v = Get(ReadIni(ConfigPath()), "interval");
    for (int i = 0; i < 5; ++i)
        if (v == kIntervals[i]) return i;
    return 3;  // daily
}

void SetMark(const std::string& line1, const std::string& line2) {
    gchar* a = g_markup_escape_text(line2.c_str(), -1);
    gtk_label_set_markup(GTK_LABEL(g_label), (std::string("<b>") + line1 + "</b>\n" + a).c_str());
    g_free(a);
}

// The taskbar: Plasma (and Dock-style launchers) read com.canonical.Unity.LauncherEntry: a badge with
// a count, and "urgent", which highlights the app's button until it goes. Sent when the offer changes.
void TellTaskbar(bool offered) {
    if (kNativeWindows) return;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return;
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&props, "{sv}", "count", g_variant_new_int64(offered ? 1 : 0));
    g_variant_builder_add(&props, "{sv}", "count-visible", g_variant_new_boolean(offered));
    g_variant_builder_add(&props, "{sv}", "urgent", g_variant_new_boolean(offered));
    g_dbus_connection_emit_signal(bus, nullptr, "/io/github/dlss5vklayer/launcherentry",
                                  "com.canonical.Unity.LauncherEntry", "Update",
                                  g_variant_new("(sa{sv})", "application://io.github.dlss5vklayer.gui.desktop", &props),
                                  nullptr);
    g_dbus_connection_flush_sync(bus, nullptr, nullptr);
    g_object_unref(bus);
}

// Told on a change, and again every 15 s while a build is offered: one sent at start can come before
// Plasma has the window's taskbar button, and is then lost.
void TaskbarTick(bool changed) {
    static bool told = false;
    static gint64 toldAt = 0;
    const gint64 now = g_get_monotonic_time();
    if (!told || changed || (g_offered && now - toldAt > 15 * G_USEC_PER_SEC)) {
        told = true;
        toldAt = now;
        TellTaskbar(g_offered);
    }
}

// Every second from the tick: cheap unless the state file changed.
void Refresh() {
    if (!g_mark) return;
    if (g_seen != -2) TaskbarTick(false);  // the repeat (-2: nothing read yet)
    GStatBuf st{};
    const gint64 mtime = g_stat(StatePath().c_str(), &st) == 0 ? gint64(st.st_mtime) : -1;
    if (mtime == g_seen) return;
    g_seen = mtime;
    const auto kv = ReadIni(StatePath());
    const std::string line = Headline(kv);
    const bool was = g_offered;
    g_offered = !line.empty();
    TaskbarTick(was != g_offered);
    const std::string checked = Get(kv, "checked");
    if (g_offered) {
        SetMark("NEW BUILD", line);
        gtk_widget_set_tooltip_text(g_mark, "A new build is out: click for what changed and to update");
        SetText(g_head, "NEW BUILD: " + line);
        gchar* text = nullptr;
        gsize len = 0;
        std::string notes;
        if (g_file_get_contents(NotesPath().c_str(), &text, &len, nullptr)) {
            notes.assign(text, len);
            g_free(text);
        }
        if (notes.size() > 8000) notes = notes.substr(0, 8000) + "\n…";
        SetText(g_notes, notes.empty() ? std::string("No notes came with it.") : notes);
    } else {
        SetMark("NEW BUILD", InstalledStamp());
        gtk_widget_set_tooltip_text(g_mark, "This build is new on this computer");
        SetText(g_head, std::string("This build: ") + DLSSNR_VERSION + ", installed " + InstalledStamp() +
                            " (window built " + kBuildStamp + ")");
        SetText(g_notes, checked.empty() ? std::string("No check for a newer build yet.")
                                         : "No newer build found (checked " + checked + ").");
    }
    // Update now only for what dlssnr-update installs itself; a package install updates with pala -Syu.
    const bool installable = Get(kv, "vklayer_state") == "update" || Get(kv, "envmod_state") == "update";
    gtk_widget_set_visible(g_updateBtn, g_offered && installable);
    if (g_header) {
        if (g_offered) gtk_widget_add_css_class(g_header, "update-offered");
        else gtk_widget_remove_css_class(g_header, "update-offered");
    }
    gtk_widget_set_visible(g_mark, g_offered || g_stamp);

    if (g_checkedRow) {
        std::string sub = checked.empty() ? std::string("not yet") : checked;
        if (g_offered) sub += "  ·  NEW BUILD: " + line;
        for (const char* p : {"vklayer", "envmod"}) {
            const std::string state = Get(kv, (std::string(p) + "_state").c_str());
            if (state == "blocked" || state == "error")
                sub += std::string("\n") + (p[0] == 'v' ? "DLSS5-NR-VKLayer: " : "ENV_MOD: ") +
                       Get(kv, (std::string(p) + "_note").c_str());
        }
        adw_action_row_set_subtitle(ADW_ACTION_ROW(g_checkedRow), sub.c_str());
    }
}

// At start: check now when the last check is older than the interval (the timer may not have run yet).
void CheckIfDue() {
    const int i = IntervalIndex();
    if (kIntervalSec[i] == 0 || Tool().empty()) return;
    const gint64 last = g_ascii_strtoll(Get(ReadIni(StatePath()), "checked_epoch").c_str(), nullptr, 10);
    if (g_get_real_time() / G_USEC_PER_SEC - last >= kIntervalSec[i]) Run({"check"});
}

void MakeMark(GtkWidget* header, bool stampDue) {
    g_stamp = stampDue;
    g_label = gtk_label_new(nullptr);
    gtk_label_set_justify(GTK_LABEL(g_label), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class(g_label, "caption");
    gtk_widget_add_css_class(g_label, "new-build");
    g_mark = gtk_menu_button_new();
    gtk_menu_button_set_child(GTK_MENU_BUTTON(g_mark), g_label);
    gtk_widget_add_css_class(g_mark, "flat");
    gtk_widget_set_valign(g_mark, GTK_ALIGN_CENTER);

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start(box, 8);
    gtk_widget_set_margin_end(box, 8);
    gtk_widget_set_margin_top(box, 8);
    gtk_widget_set_margin_bottom(box, 8);
    // One size whatever it says: a wrapping label in a scrolled window asks for a narrow column, so the
    // popover shrank to a tall strip when notes came in. 640 px wide, and the text area 260 px high
    // (scrolling past that), the size it has with a short message.
    gtk_widget_set_size_request(box, 640, -1);
    g_head = gtk_label_new("");
    gtk_widget_add_css_class(g_head, "heading");
    gtk_label_set_xalign(GTK_LABEL(g_head), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(g_head), TRUE);
    gtk_box_append(GTK_BOX(box), g_head);
    g_notes = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(g_notes), TRUE);
    gtk_label_set_xalign(GTK_LABEL(g_notes), 0.0f);
    gtk_label_set_yalign(GTK_LABEL(g_notes), 0.0f);
    gtk_label_set_selectable(GTK_LABEL(g_notes), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(g_notes), 90);
    GtkWidget* scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, -1, 260);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), g_notes);
    gtk_box_append(GTK_BOX(box), scroll);
    GtkWidget* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    GtkWidget* check = gtk_button_new_with_label("Check now");
    g_signal_connect(check, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
                         if (Run({"check"})) Toast("Checking for a new build…");
                     }), nullptr);
    g_updateBtn = gtk_button_new_with_label("Update now");
    gtk_widget_add_css_class(g_updateBtn, "suggested-action");
    gtk_widget_set_tooltip_text(g_updateBtn, kNativeWindows
                                                 ? "Opens a window that downloads the new build's zip from GitHub and "
                                                   "installs it, then starts the helper and this window again. "
                                                   "Close your games first."
                                                 : "Opens a terminal that downloads, builds and installs the new build, "
                                                   "then restarts the helper and both windows");
    g_signal_connect(g_updateBtn, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
                         if (Run({"terminal"}))
                             Toast(kNativeWindows ? "Updating in its own window; this window closes and comes back"
                                                  : "Updating in a terminal; the windows restart when it is done");
                         gtk_menu_button_popdown(GTK_MENU_BUTTON(g_mark));
                     }), nullptr);
    gtk_box_append(GTK_BOX(buttons), check);
    gtk_box_append(GTK_BOX(buttons), g_updateBtn);
    gtk_box_append(GTK_BOX(box), buttons);
    GtkWidget* pop = gtk_popover_new();
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(g_mark), pop);

    adw_header_bar_pack_start(ADW_HEADER_BAR(header), g_mark);
    Refresh();
    CheckIfDue();
}

void BuildSection(GtkWidget* page) {
    Section s = AddSection(page, "Updates", "yellow",
                           "Looks for new builds of DLSS5-NR-VKLayer Enhanced and ENV_MOD. When one is out, the "
                           "NEW BUILD mark at the top says so; click it to see what changed and to update.");
    GtkWidget* every = Append(s, Titled(ComboRow({"Off", "Every 6 hours", "Every 12 hours", "Daily", "Weekly"}),
                                        "Check for updates",
                                        kNativeWindows ? "A background check (a Windows scheduled task), also when "
                                                         "this window is closed. Builds come from GitHub releases."
                                                       : "A background check (a systemd user timer), also "
                                                         "when this window is closed."));
    adw_combo_row_set_selected(ADW_COMBO_ROW(every), guint(IntervalIndex()));
    g_signal_connect(every, "notify::selected", G_CALLBACK(+[](GObject* row, GParamSpec*, gpointer) {
                         const guint i = adw_combo_row_get_selected(ADW_COMBO_ROW(row));
                         if (i < 5 && Run({"set", "interval", kIntervals[i]}))
                             Toast(i == 0 ? "Update checks are off" : "Update checks set");
                     }), nullptr);
    GtkWidget* follow = Append(s, Titled(ComboRow({"Released versions", "Every new commit"}), "Offer",
                                         "Released versions: tagged releases only (0.5.8). Every new commit: "
                                         "anything pushed, for testing."));
    adw_combo_row_set_selected(ADW_COMBO_ROW(follow), Get(ReadIni(ConfigPath()), "follow") == "commits" ? 1u : 0u);
    g_signal_connect(follow, "notify::selected", G_CALLBACK(+[](GObject* row, GParamSpec*, gpointer) {
                         const bool commits = adw_combo_row_get_selected(ADW_COMBO_ROW(row)) == 1;
                         if (Run({"set", "follow", commits ? "commits" : "releases"})) Run({"check"});
                     }), nullptr);
    // Only releases have a Windows build (a zip); every commit would need a build on this computer.
    LinuxOnlyRow(follow);
    if (kNativeWindows) {
        GtkWidget* tok = ActionRow(s, "GitHub token");
        adw_action_row_set_subtitle(ADW_ACTION_ROW(tok),
                                    "Needed while the repository is private: a fine-grained token with read-only "
                                    "Contents access to it. Stored encrypted for your Windows account.");
        GtkWidget* set = Button("Set…");
        g_signal_connect(set, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) { Run({"token"}); }), nullptr);
        adw_action_row_add_suffix(ADW_ACTION_ROW(tok), set);
    }
    g_checkedRow = ActionRow(s, "Last check");
    GtkWidget* now = Button("Check now");
    g_signal_connect(now, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
                         if (Run({"check"})) Toast("Checking for a new build…");
                     }), nullptr);
    adw_action_row_add_suffix(ADW_ACTION_ROW(g_checkedRow), now);
    g_seen = -2;  // fill the row at the next tick
}

}  // namespace update

GtkWidget* g_layoutReset = nullptr;

void OnLayoutToggle(GtkToggleButton* b, gpointer) {
    layout::g_editing = gtk_toggle_button_get_active(b);
    layout::SetDividersMovable(layout::g_editing);
    layout::UpdateEmptySections();
    if (layout::g_editing) {
        gtk_widget_add_css_class(A.win, "layout-editing");
        Toast("Rearrange: drag a row onto another one. Top or bottom half: above or below it. Left or right "
              "edge: side by side.");
    } else {
        gtk_widget_remove_css_class(A.win, "layout-editing");
        Toast("Layout saved");
    }
    if (g_layoutReset) gtk_widget_set_visible(g_layoutReset, layout::g_editing);
}

void OnLayoutReset(GtkButton*, gpointer) {
    layout::Reset();
    Toast("Layout back to the default");
}

void Activate(GtkApplication* app, gpointer) {
    if (A.win) {
        ShowFromTray();  // a second launch, or the menu entry while it sits in the tray
        return;
    }
    EnsureIcons();
    gtk_icon_theme_add_search_path(gtk_icon_theme_get_for_display(gdk_display_get_default()), IconRoot().c_str());
    gtk_window_set_default_icon_name(kAppId);

    GtkCssProvider* css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css, BuildCss().c_str());
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    ApplyColorScheme();
    ApplyOpacity(A.opacity);

    A.win = adw_application_window_new(app);
    {
        // The key rows' capture: while one waits for a key, every key press goes to it first.
        GtkEventController* keys = gtk_event_controller_key_new();
        gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
        g_signal_connect(keys, "key-pressed", G_CALLBACK(OnCaptureKey), nullptr);
        gtk_widget_add_controller(A.win, keys);
    }
    gtk_window_set_title(GTK_WINDOW(A.win), NewBuildShown()
                                                ? "DLSS5-NR-VKLayer Enhanced  -  NEW BUILD " __DATE__ " " __TIME__ " UTC"
                                                : "DLSS5-NR-VKLayer Enhanced");
    gtk_window_set_default_size(GTK_WINDOW(A.win), A.gtkW, A.gtkH);
    gtk_widget_set_size_request(A.win, 560, 480);

    GtkWidget* stack = adw_view_stack_new();
    BuildInfo(stack);
    BuildRendering(stack);
    {
        // Composition, Passes and Profiles: the fine-tuning, rarely touched, on one page.
        GtkWidget* tuning = AddPage(stack, "tuning", "Tuning", "preferences-system-symbolic");
        BuildComposition(tuning);
        BuildPasses(tuning);
        BuildProfiles(tuning);
    }
    BuildInspect(stack);
    BuildSettings(stack);
    WriteSchema();

    GtkWidget* header = adw_header_bar_new();
    // The look of the bar: NVIDIA green behind the icon, a sheen across, a glowing line under it (CSS
    // .dlss-header). The window's transparency still applies: the colours sit over its background colour.
    gtk_widget_add_css_class(header, "dlss-header");
    update::g_header = header;
    GtkWidget* switcher = adw_view_switcher_new();
    adw_view_switcher_set_stack(ADW_VIEW_SWITCHER(switcher), ADW_VIEW_STACK(stack));
    adw_view_switcher_set_policy(ADW_VIEW_SWITCHER(switcher), ADW_VIEW_SWITCHER_POLICY_WIDE);
    adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), switcher);
    // The app icon at the left of the header, green while the helper runs and grey when it is stopped.
    A.headerIcon = gtk_image_new_from_icon_name(kAppId);
    gtk_image_set_pixel_size(GTK_IMAGE(A.headerIcon), 26);
    gtk_widget_set_margin_start(A.headerIcon, 4);
    gtk_widget_set_margin_end(A.headerIcon, 2);
    gtk_widget_set_tooltip_text(A.headerIcon, "DLSS5-NR-VKLayer Enhanced");
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), A.headerIcon);
    {
        // Which build this is, in plain sight next to the icon: test builds come often, and an install from
        // an old folder otherwise looks exactly like the new one. Two lines; gone after the build's first
        // kNewBuildRuns starts (the Info tab's Version row still says when it was built).
        // The same mark says "NEW BUILD / 0.5.8 available" while dlssnr-update offers one (see update::).
        update::MakeMark(header, NewBuildShown());
    }
    {
        // The desktop's button layout (KDE: "icon:minimize,maximize,close") would add a second, static icon.
        gchar* layout = nullptr;
        g_object_get(gtk_settings_get_default(), "gtk-decoration-layout", &layout, nullptr);
        if (layout) {
            std::string out;
            std::string tok;
            for (const char* c = layout;; ++c) {
                if (*c == ',' || *c == ':' || *c == '\0') {
                    if (tok != "icon") {
                        if (!out.empty() && out.back() != ':' && !tok.empty()) out += ',';
                        out += tok;
                    }
                    tok.clear();
                    if (*c == ':') out += ':';
                    if (*c == '\0') break;
                } else {
                    tok += *c;
                }
            }
            if (out != layout) adw_header_bar_set_decoration_layout(ADW_HEADER_BAR(header), out.c_str());
            g_free(layout);
        }
    }
    A.helperBtn = Button("Start helper", "suggested-action");
    g_signal_connect(A.helperBtn, "clicked", G_CALLBACK(OnHelperBtn), nullptr);
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), A.helperBtn);
    A.injectBtn = Button("Inject");
    g_signal_connect(A.injectBtn, "clicked", G_CALLBACK(OnInjectBtn), nullptr);
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), A.injectBtn);
    // A manifest made by an earlier run points at the layer as it was installed then; made again from
    // the current one, so a reinstall to another place does not leave it pointing at nothing.
    if (autoinject::On()) {
        std::string err;
        autoinject::TurnOn(&err);
    }
    A.headerDot = gtk_label_new(nullptr);
    gtk_widget_add_css_class(A.headerDot, "dim-label");
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), A.headerDot);
    // Rearrange mode: the rows can be dragged into another order, and two put side by side.
    {
        GtkWidget* edit = gtk_toggle_button_new();
        gtk_button_set_icon_name(GTK_BUTTON(edit), "document-edit-symbolic");
        gtk_widget_set_valign(edit, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(edit, "flat");
        gtk_widget_set_tooltip_text(edit, "Rearrange the window: drag rows into another order, or two side by side");
        g_signal_connect(edit, "toggled", G_CALLBACK(OnLayoutToggle), nullptr);
        g_layoutReset = Button("Reset layout", "destructive-action");
        g_signal_connect(g_layoutReset, "clicked", G_CALLBACK(OnLayoutReset), nullptr);
        gtk_widget_set_visible(g_layoutReset, FALSE);
        adw_header_bar_pack_end(ADW_HEADER_BAR(header), edit);
        adw_header_bar_pack_end(ADW_HEADER_BAR(header), g_layoutReset);
    }

    // On a narrow window the page buttons move to a bar at the bottom, as in GNOME apps.
    GtkWidget* bottom = adw_view_switcher_bar_new();
    adw_view_switcher_bar_set_stack(ADW_VIEW_SWITCHER_BAR(bottom), ADW_VIEW_STACK(stack));

    GtkWidget* toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
    if (GtkWidget* banner = crashlog::MakeBanner()) adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), banner);
    adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(toolbar), bottom);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), stack);

    A.toasts = adw_toast_overlay_new();
    adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(A.toasts), toolbar);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(A.win), A.toasts);

    // Five pages do not fit side by side under ~950 px: the header buttons then stack the icon over
    // the label, and on a really narrow window they move to a bar at the bottom. The last matching
    // breakpoint wins.
    AdwBreakpoint* compact = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 950sp"));
    adw_breakpoint_add_setters(compact, G_OBJECT(switcher), "policy", ADW_VIEW_SWITCHER_POLICY_NARROW, nullptr);
    adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(A.win), compact);
    AdwBreakpoint* narrow = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 720sp"));
    adw_breakpoint_add_setters(narrow, G_OBJECT(bottom), "reveal", TRUE, G_OBJECT(switcher), "visible", FALSE, nullptr);
    adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(A.win), narrow);

    layout::Load();
    // A working window: this start no longer counts as a failed one.
    g_timeout_add_seconds(5, crashlog::StartedOk, nullptr);
    UpdateCompositionVisibility();
    g_signal_connect(A.win, "close-request", G_CALLBACK(OnClose), nullptr);
#ifdef _WIN32
    g_signal_connect(A.win, "realize", G_CALLBACK(OnWinRealized), nullptr);
    g_signal_connect(A.win, "map", G_CALLBACK(OnWinRealized), nullptr);
    g_signal_connect(A.win, "notify::is-active", G_CALLBACK(OnWinActive), nullptr);
#endif
    SyncTray();
    if (g_startHidden && A.trayOn) {
        // Started at login: stay in the tray. If no tray shows up within 20 s, show the window instead.
        g_application_hold(G_APPLICATION(A.app));
        g_held = true;
        g_timeout_add_seconds(20, TrayWaitDone, nullptr);
    } else {
        gtk_window_present(GTK_WINDOW(A.win));
    }
    g_startHidden = false;
    if (A.startHelperOnOpen && !HelperRunningNow()) StartHelper();

    UpdateStatus();
    g_timeout_add_seconds(1, OnTick, nullptr);
    g_timeout_add(kPerfSampleMs, OnPerfTick, nullptr);
    g_idle_add(OnFirstIdle, nullptr);  // after the window has painted
}

}  // namespace

int main(int argc, char** argv) {
    // --minimized (the autostart entry): start in the tray. Taken out before GApplication sees it.
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--minimized") == 0) g_startHidden = true;
        else argv[kept++] = argv[i];
    }
    argc = kept;
    argv[argc] = nullptr;
    LoadConfig();
    LoadGtkIni();
    const std::string stamp = InstalledStamp();
    if (A.buildSeen == stamp) {
        if (A.buildRuns <= kNewBuildRuns) ++A.buildRuns;
    } else {
        A.buildSeen = stamp;
        A.buildRuns = 1;
    }
    SaveGtkIni();
    if (kNativeWindows) A.trayOn = false;  // no tray on Windows yet (LINUX ONLY in Settings)
    crashlog::Start();
    // The environment wins over the stored config, the order the layer and the helper use.
    const std::string shmEnv = Env("DLSSNR_SHM");
    if (!shmEnv.empty()) A.shmPath = shmEnv;
    if (A.shmPath.empty()) A.shmPath = ShmDefaultPath();
    const std::string logEnv = Env("DLSSNR_LOG");
    if (!logEnv.empty()) A.logPath = logEnv;
    if (A.logPath.empty()) A.logPath = DefaultLogPath();
    A.helperCli = FindHelperCli();
    EnsureShm();
    RestoreSettings();

    // Windows has no session bus; a unique GApplication would try to autolaunch one (gdbus.exe).
    A.app = adw_application_new("io.github.dlss5vklayer.gui",
                                kNativeWindows ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(A.app, "activate", G_CALLBACK(Activate), nullptr);
    const int status = g_application_run(G_APPLICATION(A.app), argc, argv);
    g_object_unref(A.app);
    A.win = nullptr;
#ifdef _WIN32
    if (A.shmBase) UnmapViewOfFile(A.shmBase);
#else
    if (A.shmBase) munmap(A.shmBase, ShmTotalBytes());
#endif
    return status;
}
