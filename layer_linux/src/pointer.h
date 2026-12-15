#pragma once
// Where the mouse is over the game's window, for dragging the compare line.
//
// The layer has no window of its own, but the game told Vulkan which window it presents to when it made
// its surface (vkCreateXlibSurfaceKHR / vkCreateXcbSurfaceKHR / vkCreateWin32SurfaceKHR), and the layer
// keeps that. With the window known:
//
//   X11 / XWayland   our own xcb connection to the same X server (window ids are global): QueryPointer
//                    for the position relative to the window and the button state, GetGeometry for its
//                    size. Proton games are X11 clients under XWayland, and so is gamescope's inside.
//   Win32            GetCursorPos, ScreenToClient and GetClientRect; the left button through
//                    GetAsyncKeyState, only while the game's window is in front.
//   Wayland          not possible: a Wayland client sees the pointer only through its own seat, and the
//                    layer is not that client. The keys still work there.
//
// libxcb is opened by name, so the layer does not need X at load time.
#include <cstdint>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdlib>
#include <dlfcn.h>
#endif

namespace dlssnr {

enum class WindowKind : uint32_t { None, X11, Win32 };

struct NativeWindow {
    WindowKind kind = WindowKind::None;
    uint64_t handle = 0;  // X11 Window / xcb_window_t, or HWND
};

struct PointerState {
    bool valid = false;  // the position below means something
    bool inside = false; // the pointer is over the window
    bool left = false;   // the left button is down
    int x = 0, y = 0;    // relative to the window's top-left corner
    int w = 0, h = 0;    // the window's size
};

#ifdef _WIN32

inline PointerState QueryPointer(const NativeWindow& win) {
    PointerState p;
    if (win.kind != WindowKind::Win32 || !win.handle) return p;
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(win.handle));
    if (!IsWindow(hwnd)) return p;
    // Only while the game is in front: a click in another window is not meant for the game.
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId()) return p;
    POINT pt{};
    RECT rc{};
    if (!GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt) || !GetClientRect(hwnd, &rc)) return p;
    p.valid = true;
    p.x = pt.x;
    p.y = pt.y;
    p.w = rc.right - rc.left;
    p.h = rc.bottom - rc.top;
    p.inside = p.x >= 0 && p.y >= 0 && p.x < p.w && p.y < p.h;
    // The physical left button, also when the user swapped the buttons.
    p.left = (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
    return p;
}

#else

namespace pointer_detail {

// libxcb rather than Xlib: Xlib reports a failed request (the window went away between two frames) to
// a process-wide error handler whose default ends the program, and replacing it would take it from the
// game. xcb hands each error back with its reply. The reply layouts are the X protocol's own.
struct Cookie { unsigned int sequence; };
struct PointerReply {
    uint8_t responseType, sameScreen;
    uint16_t sequence;
    uint32_t length, root, child;
    int16_t rootX, rootY, winX, winY;
    uint16_t mask;
    uint8_t pad[2];
};
struct GeometryReply {
    uint8_t responseType, depth;
    uint16_t sequence;
    uint32_t length, root;
    int16_t x, y;
    uint16_t width, height, borderWidth;
    uint8_t pad[2];
};

struct Xcb {
    bool tried = false;
    void* conn = nullptr;
    void* (*connect)(const char*, int*) = nullptr;
    int (*hasError)(void*) = nullptr;
    Cookie (*queryPointer)(void*, uint32_t) = nullptr;
    PointerReply* (*queryPointerReply)(void*, Cookie, void**) = nullptr;
    Cookie (*getGeometry)(void*, uint32_t) = nullptr;
    GeometryReply* (*getGeometryReply)(void*, Cookie, void**) = nullptr;
};

inline Xcb& Get() {
    static Xcb x;
    if (x.tried) return x;
    x.tried = true;
    const char* disp = getenv("DISPLAY");
    if (!disp || !*disp) return x;
    void* lib = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return x;
    x.connect = (decltype(x.connect)) dlsym(lib, "xcb_connect");
    x.hasError = (decltype(x.hasError)) dlsym(lib, "xcb_connection_has_error");
    x.queryPointer = (decltype(x.queryPointer)) dlsym(lib, "xcb_query_pointer");
    x.queryPointerReply = (decltype(x.queryPointerReply)) dlsym(lib, "xcb_query_pointer_reply");
    x.getGeometry = (decltype(x.getGeometry)) dlsym(lib, "xcb_get_geometry");
    x.getGeometryReply = (decltype(x.getGeometryReply)) dlsym(lib, "xcb_get_geometry_reply");
    if (!x.connect || !x.hasError || !x.queryPointer || !x.queryPointerReply || !x.getGeometry ||
        !x.getGeometryReply)
        return x;
    void* c = x.connect(nullptr, nullptr);
    if (c && !x.hasError(c)) x.conn = c;
    return x;
}

}  // namespace pointer_detail

inline PointerState QueryPointer(const NativeWindow& win) {
    PointerState p;
    if (win.kind != WindowKind::X11 || !win.handle) return p;
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    pointer_detail::Xcb& x = pointer_detail::Get();
    if (!x.conn || x.hasError(x.conn)) return p;
    const uint32_t w = uint32_t(win.handle);
    // Both requests go out before either answer is waited for: one round trip, not two.
    const pointer_detail::Cookie pc = x.queryPointer(x.conn, w);
    const pointer_detail::Cookie gc = x.getGeometry(x.conn, w);
    void* err = nullptr;
    pointer_detail::PointerReply* pr = x.queryPointerReply(x.conn, pc, &err);
    if (err) free(err);
    err = nullptr;
    pointer_detail::GeometryReply* gr = x.getGeometryReply(x.conn, gc, &err);
    if (err) free(err);
    if (pr && gr && pr->sameScreen) {
        p.valid = true;
        p.x = pr->winX;
        p.y = pr->winY;
        p.w = gr->width;
        p.h = gr->height;
        p.inside = p.x >= 0 && p.y >= 0 && p.x < p.w && p.y < p.h;
        p.left = (pr->mask & (1u << 8)) != 0;  // Button1Mask
    }
    free(pr);
    free(gr);
    return p;
}

#endif

}  // namespace dlssnr
