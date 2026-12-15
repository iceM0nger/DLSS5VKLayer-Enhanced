#pragma once
// An in-game key, in every environment this layer runs in.
//
// This is harder than it looks, because the layer has no window. It is a shared object inside someone
// else's process, and the three environments it has to work in do not agree on what "the keyboard" is:
//
//   X11 / XWayland   an X server exists, but not every way of asking it still works
//   winewayland      the game is a Wayland client; the layer is not a client at all
//   gamescope        a nested compositor with its own Xwayland inside it
//
// Two backends, measured rather than assumed on an XWayland session with a real key press:
//
//   evdev    reads the kernel's own input devices. Works everywhere -- a Proton game is still a Linux
//            process and gamescope does not sit between a process and /dev/input -- and has the lowest
//            latency. It needs read access to /dev/input/event*, which is root:input. Keyboards
//            deliberately get no uaccess ACL, unlike joysticks, because that would let any program
//            keylog, so this means the 'input' group and most people are not in it.
//
//   XInput2  raw key events selected on the root window. Needs no permission, and raw events arrive
//            regardless of which client has focus -- including when the focused client is a Wayland
//            one and no X client is focused at all. Verified with a real key from a virtual keyboard,
//            not with XTEST, which injects at the server and would have made this pass falsely.
//
// XQueryKeymap, which is what vkBasalt uses, was tried first and does not work here: on an XWayland
// session it reports nothing for a real key press. It is fine on a true Xorg session and that is
// increasingly not what people run.
#include <cctype>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <sys/types.h>
#include <vector>

namespace dlssnr {

// A key binding: a Linux KEY_* code in the low 16 bits, and the modifiers that must be held with it in
// the bits above (Ctrl+Alt+N is KEY_N | kModCtrl | kModAlt). A plain key is just its KEY_ code, as it
// always was, so stored settings and profiles keep their meaning. The modifiers must match exactly: a
// binding of F9 does not fire on Ctrl+F9. 0 is unbound.
constexpr uint32_t kKeyMask = 0xFFFFu;
constexpr uint32_t kModCtrl = 1u << 16;
constexpr uint32_t kModAlt = 1u << 17;
constexpr uint32_t kModShift = 1u << 18;
constexpr uint32_t kModSuper = 1u << 19;
constexpr uint32_t kModMask = kModCtrl | kModAlt | kModShift | kModSuper;

// One key's name and back, per platform table (hotkey.cpp, hotkey_win.cpp). Names are the KEY_ names
// without the prefix, case-insensitive: "F10", "Home", "N". 0 / "?" for anything unrecognised.
uint32_t BaseKeyCodeFromName(const std::string& name);
const char* BaseKeyNameFromCode(uint32_t code);

// A whole binding: "F10", "Ctrl+Alt+N", "Shift+Super+F5". Modifier words: Ctrl (Control), Alt, Shift,
// Super (Win, Meta, Logo). A bare number is a raw binding value. Returns 0 for anything unrecognised.
inline uint32_t KeyCodeFromName(const std::string& name) {
    uint32_t mods = 0;
    size_t start = 0;
    for (;;) {
        const size_t plus = name.find('+', start);
        if (plus == std::string::npos || plus + 1 >= name.size()) break;
        std::string word;
        for (size_t i = start; i < plus; ++i) word.push_back(char(std::toupper((unsigned char) name[i])));
        if (word == "CTRL" || word == "CONTROL") mods |= kModCtrl;
        else if (word == "ALT") mods |= kModAlt;
        else if (word == "SHIFT") mods |= kModShift;
        else if (word == "SUPER" || word == "WIN" || word == "META" || word == "LOGO") mods |= kModSuper;
        else return 0;
        start = plus + 1;
    }
    const uint32_t base = BaseKeyCodeFromName(name.substr(start));
    return base ? (base | mods) : 0;
}

// The binding's name, e.g. "Ctrl+Alt+N". The pointer stays valid for the life of the process.
inline const char* KeyNameFromCode(uint32_t code) {
    if (!(code & kModMask)) return BaseKeyNameFromCode(code);
    static std::mutex m;
    static std::map<uint32_t, std::string> names;
    std::lock_guard<std::mutex> lk(m);
    auto it = names.find(code);
    if (it == names.end()) {
        std::string s;
        if (code & kModCtrl) s += "Ctrl+";
        if (code & kModAlt) s += "Alt+";
        if (code & kModShift) s += "Shift+";
        if (code & kModSuper) s += "Super+";
        s += BaseKeyNameFromCode(code & kKeyMask);
        it = names.emplace(code, s).first;
    }
    return it->second.c_str();
}

class Hotkeys {
  public:
    ~Hotkeys();

    // Opens whichever backend is available. Safe to call repeatedly; only the first does anything.
    void Open();

    // True once, on the frame the key goes down. Cheap enough for the present hook: the evdev backend
    // drains a non-blocking read, and the X11 one is a single round trip against a cached connection.
    bool Pressed(uint32_t keyCode);

    // True on every frame the key is down with exactly its modifiers held (for keys that act while
    // held, like moving the compare line). Does not take the key's press away from Pressed.
    bool Held(uint32_t keyCode);

    const char* Backend() const { return _backend; }

  private:
    bool OpenEvdev();
    void RescanEvdev();
    bool OpenX11();
    bool PressedEvdev(uint32_t keyCode);
    bool PressedX11(uint32_t keyCode);
    void PumpEvdev();  // read what the keyboards have sent since the last ask
    void PumpX11();

    bool _opened = false;
    const char* _backend = "none";

    std::vector<int> _fds;              // evdev keyboards
    std::vector<uint32_t> _pending;     // bindings seen down since the last ask: key | modifiers held then
    uint32_t _modsHeld = 0;             // evdev / X11: kMod* bits of the modifier keys held now
    std::set<uint32_t> _down;           // evdev / X11: the other keys held now (KEY_ codes)
    uint8_t _modKeysDown[8] = {};       // ... per physical modifier key, left and right counted apart

    void NoteKey(uint32_t code, int value);  // evdev / X11: one key event (1 down, 0 up, 2 repeat)

    // Which device files are already open, so a rescan is cheap and does not double-open.
    std::set<std::string> _known;
    std::vector<std::string> _knownOrder;

    // Which device files were looked at and turned out not to be keyboards. Remembering the
    // rejections is what makes a rescan cheap: without this every mouse, audio jack and lid switch
    // is re-opened and re-closed every second, and closing an evdev node is not free -- measured at
    // 4-16 ms each on a machine with 24 of them, all of it on the present thread.
    //
    // Keyed by inode, not just by name. devtmpfs hands out a fresh inode when a node is destroyed
    // and recreated, so an unplug/replug that reuses "event6" still looks new here and is probed
    // again. Name alone would cache the verdict for whatever device lands on that path next, which
    // is the same class of bug the EVIOCGVERSION check above exists to avoid.
    std::map<std::string, ino_t> _notKeyboard;

    // A keyboard plugged in mid-game has to be picked up, but a readdir every present would be silly.
    // Once a second is far below what anyone would notice and does not vary with frame rate.
    std::chrono::steady_clock::time_point _lastScan{};
    bool _announced = false;

    // Resolved by name so the layer does not hard-require X at load time.
    void* _x11 = nullptr;
    void* _xi = nullptr;
    void* _display = nullptr;
    int _xiOpcode = 0;

    void* (*_xOpenDisplay)(const char*) = nullptr;
    int (*_xQueryExtension)(void*, const char*, int*, int*, int*) = nullptr;
    int (*_xPending)(void*) = nullptr;
    int (*_xNextEvent)(void*, void*) = nullptr;
    int (*_xGetEventData)(void*, void*) = nullptr;
    void (*_xFreeEventData)(void*, void*) = nullptr;
    int (*_xFlush)(void*) = nullptr;
    int (*_xQueryKeymap)(void*, char*) = nullptr;  // optional: corrects keys whose release we never saw
    std::chrono::steady_clock::time_point _lastSync{};
    bool DrainX11();   // reads the queued events; true if there were any
    void SyncX11();    // drops keys we think are held that the server says are up
    int (*_xiQueryVersion)(void*, int*, int*) = nullptr;
    int (*_xiSelectEvents)(void*, unsigned long, void*, int) = nullptr;
};

}  // namespace dlssnr
