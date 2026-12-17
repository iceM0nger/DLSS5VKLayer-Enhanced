// Raw mouse movement for the frame warp: see mouse.h.
#include "mouse.h"
#include "../log.h"

#include <linux/input.h>

#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace dlssnr {
namespace {

double Now() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// One point of the history: the running totals after a movement, and when it arrived.
struct Sample {
    double t;
    double x, y;     // the totals after it
    double px, py;   // and before it
};

struct State {
    std::once_flag once;
    std::atomic<const char*> backend{"none"};
    std::atomic<bool> usable{false};
    std::atomic<double> lastMove{0.0};
    std::atomic<int> cursor{-1};
    std::atomic<uint64_t> events{0};  // the X cursor: 1 visible, 0 hidden (blank), -1 unknown
    mutable std::mutex m;
    std::deque<Sample> history;   // oldest first; about the last second
    double x = 0.0, y = 0.0;      // running totals
    double since = 0.0;           // when the reader started: the history is complete from here
    std::atomic<uint32_t>* pubX = nullptr;  // Publish: the totals x16 also go here (under m)
    std::atomic<uint32_t>* pubY = nullptr;

    void Add(double dx, double dy) {
        events.fetch_add(1, std::memory_order_relaxed);
        if (dx == 0.0 && dy == 0.0) return;
        const double t = Now();
        std::lock_guard<std::mutex> lk(m);
        history.push_back({t, x + dx, y + dy, x, y});
        x += dx;
        y += dy;
        if (pubX && pubY) {
            pubX->store(uint32_t(int64_t(std::llround(x * 16.0))), std::memory_order_release);
            pubY->store(uint32_t(int64_t(std::llround(y * 16.0))), std::memory_order_release);
        }
        // A second is plenty: no frame is shown later than that after it was made. The cap bounds a
        // 8000 Hz mouse too.
        while (!history.empty() && (history.front().t < t - 1000.0 || history.size() > 16384)) history.pop_front();
        lastMove.store(t, std::memory_order_relaxed);
    }

    // The totals as they stood at t: those of the last sample at or before it.
    void At(double t, double* ox, double* oy) const {
        // Newest first: the spans asked about are recent.
        for (auto it = history.rbegin(); it != history.rend(); ++it) {
            if (it->t <= t) {
                *ox = it->x;
                *oy = it->y;
                return;
            }
        }
        // Before the oldest sample kept: the totals before it.
        if (!history.empty()) {
            *ox = history.front().px;
            *oy = history.front().py;
            return;
        }
        *ox = x;
        *oy = y;
    }
};

State& S() {
    static State* s = new State();  // never destroyed: the reader thread outlives every static
    return *s;
}

// ── XInput2 ──
// XFixesCursorImage as libXfixes lays it out, up to the fields read here (declared here so the build does
// not need the XFixes headers).
struct CursorImage {
    short x, y;
    unsigned short width, height;
    unsigned short xhot, yhot;
    unsigned long cursor_serial;
    unsigned long* pixels;  // one ARGB pixel in each long
};

struct Xi {
    void* xfixes = nullptr;
    int (*fixesQueryExtension)(Display*, int*, int*) = nullptr;
    CursorImage* (*getCursorImage)(Display*) = nullptr;
    int (*xFree)(void*) = nullptr;
    unsigned long lastSerial = 0;
    int lastVisible = -1;
    void* x11 = nullptr;
    void* xi = nullptr;
    Display* dpy = nullptr;
    int opcode = 0;
    Display* (*openDisplay)(const char*) = nullptr;
    int (*queryExtension)(Display*, const char*, int*, int*, int*) = nullptr;
    int (*pending)(Display*) = nullptr;
    int (*nextEvent)(Display*, XEvent*) = nullptr;
    int (*getEventData)(Display*, XGenericEventCookie*) = nullptr;
    void (*freeEventData)(Display*, XGenericEventCookie*) = nullptr;
    int (*flush)(Display*) = nullptr;
    int (*connectionNumber)(Display*) = nullptr;
    Window (*defaultRootWindow)(Display*) = nullptr;
    int (*queryVersion)(Display*, int*, int*) = nullptr;
    int (*selectEvents)(Display*, Window, XIEventMask*, int) = nullptr;
};

bool OpenXi(Xi& x) {
    if (!getenv("DISPLAY")) return false;
    x.x11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    x.xi = dlopen("libXi.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!x.x11 || !x.xi) return false;
    x.openDisplay = (Display * (*)(const char*)) dlsym(x.x11, "XOpenDisplay");
    x.queryExtension = (int (*)(Display*, const char*, int*, int*, int*)) dlsym(x.x11, "XQueryExtension");
    x.pending = (int (*)(Display*)) dlsym(x.x11, "XPending");
    x.nextEvent = (int (*)(Display*, XEvent*)) dlsym(x.x11, "XNextEvent");
    x.getEventData = (int (*)(Display*, XGenericEventCookie*)) dlsym(x.x11, "XGetEventData");
    x.freeEventData = (void (*)(Display*, XGenericEventCookie*)) dlsym(x.x11, "XFreeEventData");
    x.flush = (int (*)(Display*)) dlsym(x.x11, "XFlush");
    x.connectionNumber = (int (*)(Display*)) dlsym(x.x11, "XConnectionNumber");
    x.defaultRootWindow = (Window (*)(Display*)) dlsym(x.x11, "XDefaultRootWindow");
    x.queryVersion = (int (*)(Display*, int*, int*)) dlsym(x.xi, "XIQueryVersion");
    x.selectEvents = (int (*)(Display*, Window, XIEventMask*, int)) dlsym(x.xi, "XISelectEvents");
    if (!x.openDisplay || !x.queryExtension || !x.pending || !x.nextEvent || !x.getEventData || !x.freeEventData ||
        !x.flush || !x.connectionNumber || !x.defaultRootWindow || !x.queryVersion || !x.selectEvents)
        return false;
    // A connection of its own, used by the reader thread alone: Xlib is not safe across threads on one
    // connection, and the in-game keys have theirs.
    x.dpy = x.openDisplay(nullptr);
    if (!x.dpy) return false;
    int event = 0, error = 0;
    if (!x.queryExtension(x.dpy, "XInputExtension", &x.opcode, &event, &error)) return false;
    int major = 2, minor = 2;
    if (x.queryVersion(x.dpy, &major, &minor) != Success) return false;
    unsigned char mask[XIMaskLen(XI_LASTEVENT)] = {};
    XISetMask(mask, XI_RawMotion);
    XIEventMask em{};
    em.deviceid = XIAllMasterDevices;
    em.mask_len = sizeof(mask);
    em.mask = mask;
    x.selectEvents(x.dpy, x.defaultRootWindow(x.dpy), &em, 1);
    x.flush(x.dpy);
    // XFixes, for whether the cursor shows (CheckCursor). Optional.
    x.xfixes = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (x.xfixes) {
        x.fixesQueryExtension = (int (*)(Display*, int*, int*)) dlsym(x.xfixes, "XFixesQueryExtension");
        x.getCursorImage = (CursorImage * (*)(Display*)) dlsym(x.xfixes, "XFixesGetCursorImage");
        x.xFree = (int (*)(void*)) dlsym(x.x11, "XFree");
        int fe = 0, ferr = 0;
        if (!x.fixesQueryExtension || !x.getCursorImage || !x.xFree || !x.fixesQueryExtension(x.dpy, &fe, &ferr))
            x.getCursorImage = nullptr;
    }
    if (!x.getCursorImage) Log("[warp] XFixes is not there: menus cannot be told from play, the warp never pauses");
    return true;
}

// Whether the X cursor shows: a game holding the mouse for its camera hides it (Wine sets a blank cursor),
// a menu shows it. The cursor image is the one the server shows now, whichever window it is over; only a
// new one (its serial) is looked at pixel by pixel.
void CheckCursor(Xi& x) {
    if (!x.getCursorImage) return;
    CursorImage* img = x.getCursorImage(x.dpy);
    if (!img) return;
    if (img->cursor_serial != x.lastSerial || x.lastVisible < 0) {
        x.lastSerial = img->cursor_serial;
        int visible = 0;
        const size_t n = size_t(img->width) * img->height;
        for (size_t i = 0; i < n && img->pixels; ++i)
            if ((img->pixels[i] >> 24) & 0xFF) {
                visible = 1;
                break;
            }
        if (visible != x.lastVisible) Log("[warp] the cursor is %s", visible ? "shown (a menu): warp paused" : "hidden");
        x.lastVisible = visible;
        S().cursor.store(visible);
    }
    x.xFree(img);
}

void RunXi(Xi& x) {
    State& s = S();
    pollfd p{x.connectionNumber(x.dpy), POLLIN, 0};
    double nextCursor = 0.0;
    for (;;) {
        // Ten times a second: a menu opened shows within a frame or two of play.
        const double now = Now();
        if (now >= nextCursor) {
            nextCursor = now + 100.0;
            CheckCursor(x);
        }
        while (x.pending(x.dpy) > 0) {
            XEvent ev;
            x.nextEvent(x.dpy, &ev);
            XGenericEventCookie* c = &ev.xcookie;
            if (c->type != GenericEvent || c->extension != x.opcode || !x.getEventData(x.dpy, c)) continue;
            if (c->evtype == XI_RawMotion) {
                const XIRawEvent* r = (const XIRawEvent*)c->data;
                // raw_values holds one value per bit set in the mask, in axis order; 0 and 1 are x and y.
                double v[2] = {0.0, 0.0};
                int k = 0;
                for (int axis = 0; axis < r->valuators.mask_len * 8 && axis < 64; ++axis) {
                    if (!XIMaskIsSet(r->valuators.mask, axis)) continue;
                    if (axis < 2) v[axis] = r->raw_values[k];
                    ++k;
                }
                s.Add(v[0], v[1]);
            }
            x.freeEventData(x.dpy, c);
        }
        // Waits for the next event; the timeout only lets a closed connection be noticed.
        const int n = poll(&p, 1, 100);
        if (n < 0 && errno != EINTR) break;
        if (p.revents & (POLLERR | POLLHUP)) break;
    }
    Log("[warp] the X server's mouse events stopped");
    s.usable.store(false);
}

// ── evdev ──
bool TestBit(const unsigned long* bits, int bit) {
    return (bits[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1UL;
}

bool LooksLikeAMouse(int fd) {
    unsigned long ev[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) < 0 || !TestBit(ev, EV_REL)) return false;
    unsigned long rel[(REL_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel) < 0) return false;
    return TestBit(rel, REL_X) && TestBit(rel, REL_Y);
}

std::vector<int> OpenMice() {
    std::vector<int> fds;
    DIR* d = opendir("/dev/input");
    if (!d) return fds;
    while (dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "event", 5) != 0) continue;
        const std::string path = std::string("/dev/input/") + e->d_name;
        const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (LooksLikeAMouse(fd)) fds.push_back(fd);
        else close(fd);
    }
    closedir(d);
    return fds;
}

void RunEvdev(std::vector<int> fds) {
    State& s = S();
    auto lastScan = std::chrono::steady_clock::now();
    for (;;) {
        std::vector<pollfd> p;
        for (int fd : fds) p.push_back({fd, POLLIN, 0});
        poll(p.data(), p.size(), 1000);
        double dx = 0.0, dy = 0.0;
        for (size_t i = 0; i < p.size(); ++i) {
            if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(fds[i]);
                fds[i] = -1;
                continue;
            }
            input_event ev[64];
            for (;;) {
                const ssize_t n = read(fds[i], ev, sizeof(ev));
                if (n <= 0) break;
                for (size_t k = 0; k < size_t(n) / sizeof(input_event); ++k) {
                    if (ev[k].type != EV_REL) continue;
                    if (ev[k].code == REL_X) dx += ev[k].value;
                    else if (ev[k].code == REL_Y) dy += ev[k].value;
                }
            }
        }
        s.Add(dx, dy);
        std::vector<int> kept;
        for (int fd : fds)
            if (fd >= 0) kept.push_back(fd);
        fds.swap(kept);
        // A mouse plugged in later: look again every few seconds.
        const auto now = std::chrono::steady_clock::now();
        if (now - lastScan > std::chrono::seconds(5)) {
            lastScan = now;
            for (int fd : fds) close(fd);
            fds = OpenMice();
        }
    }
}

// The layer stays loaded while the reader runs: the loader may unload a layer when the last instance
// goes, and a thread left running in unmapped code would crash the game.
void Pin() {
    Dl_info info{};
    if (dladdr((void*)&Pin, &info) && info.dli_fname) dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
}

}  // namespace

MouseInput& MouseInput::Get() {
    static MouseInput m;
    return m;
}

void MouseInput::Open() {
    State& s = S();
    std::call_once(s.once, [&s] {
        Pin();
        {
            std::lock_guard<std::mutex> lk(s.m);
            s.since = Now();
        }
        const char* forced = getenv("DLSSNR_WARP_MOUSE");
        const bool wantX = !forced || std::strcmp(forced, "x11") == 0;
        const bool wantEvdev = !forced || std::strcmp(forced, "evdev") == 0;
        Xi* x = new Xi();
        if (wantX && OpenXi(*x)) {
            s.backend.store("x11");
            s.usable.store(true);
            Log("[warp] reading the mouse through XInput2 raw motion on %s", getenv("DISPLAY"));
            std::thread([x] { RunXi(*x); }).detach();
            return;
        }
        delete x;
        if (wantEvdev) {
            std::vector<int> fds = OpenMice();
            if (!fds.empty()) {
                s.backend.store("evdev");
                s.usable.store(true);
                Log("[warp] reading %zu mouse device(s) through evdev", fds.size());
                std::thread([fds] { RunEvdev(fds); }).detach();
                return;
            }
        }
        Log("[warp] no way to read the mouse: no X server answered, and /dev/input needs the 'input' group. "
            "Frame warp stays off.");
    });
}

bool MouseInput::Usable() const { return S().usable.load(); }
const char* MouseInput::Backend() const { return S().backend.load(); }
double MouseInput::LastMoveMs() const { return S().lastMove.load(std::memory_order_relaxed); }
int MouseInput::CursorShown() const { return S().cursor.load(std::memory_order_relaxed); }
uint64_t MouseInput::Events() const { return S().events.load(std::memory_order_relaxed); }

bool MouseInput::TotalsAt(double t, double* x, double* y) const {
    const State& s = S();
    std::lock_guard<std::mutex> lk(s.m);
    s.At(t, x, y);
    return t >= s.since;
}

void MouseInput::Publish(std::atomic<uint32_t>* x16, std::atomic<uint32_t>* y16) {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.m);
    s.pubX = x16;
    s.pubY = y16;
    if (x16 && y16) {
        x16->store(uint32_t(int64_t(std::llround(s.x * 16.0))), std::memory_order_release);
        y16->store(uint32_t(int64_t(std::llround(s.y * 16.0))), std::memory_order_release);
    }
}

bool MouseInput::Between(double t0, double t1, double* dx, double* dy) const {
    const State& s = S();
    std::lock_guard<std::mutex> lk(s.m);
    double x0, y0, x1, y1;
    s.At(t0, &x0, &y0);
    s.At(t1, &x1, &y1);
    *dx = x1 - x0;
    *dy = y1 - y0;
    return t0 >= s.since;
}

}  // namespace dlssnr
