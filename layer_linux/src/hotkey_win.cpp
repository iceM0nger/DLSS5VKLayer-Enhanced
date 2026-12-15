// The in-game keys on native Windows (WINDOWS_PORT.md stage 1). hotkey.cpp is the Linux side.
//
// Windows makes this easy where Linux does not: GetAsyncKeyState answers for the physical keyboard
// whoever owns the window, with no permission needed. It also answers while another program has focus,
// so a press only counts while a window of the game's own process is in the foreground -- otherwise
// pressing F10 in a browser would toggle the OSD of a game behind it.
//
// Key codes stay Linux KEY_* codes everywhere (the config, the shared memory, the profiles), so one
// profile works on both systems; they are translated to virtual-key codes only here.
#include "hotkey.h"
#include "log.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace dlssnr {
namespace {

struct NamedKey {
    const char* name;
    uint32_t code;  // Linux KEY_* (linux/input-event-codes.h)
    int vk;         // Windows virtual-key code
};

// The same keys as hotkey.cpp's table, with the same Linux codes.
const NamedKey kKeys[] = {
    { "F1", 59, VK_F1 },   { "F2", 60, VK_F2 },   { "F3", 61, VK_F3 },   { "F4", 62, VK_F4 },
    { "F5", 63, VK_F5 },   { "F6", 64, VK_F6 },   { "F7", 65, VK_F7 },   { "F8", 66, VK_F8 },
    { "F9", 67, VK_F9 },   { "F10", 68, VK_F10 }, { "F11", 87, VK_F11 }, { "F12", 88, VK_F12 },
    { "HOME", 102, VK_HOME }, { "END", 107, VK_END }, { "INSERT", 110, VK_INSERT }, { "DELETE", 111, VK_DELETE },
    { "PAGEUP", 104, VK_PRIOR }, { "PAGEDOWN", 109, VK_NEXT }, { "PAUSE", 119, VK_PAUSE },
    { "SCROLLLOCK", 70, VK_SCROLL }, { "SYSRQ", 99, VK_SNAPSHOT }, { "GRAVE", 41, VK_OEM_3 },
    { "A", 30, 'A' }, { "B", 48, 'B' }, { "C", 46, 'C' }, { "D", 32, 'D' }, { "E", 18, 'E' }, { "F", 33, 'F' },
    { "G", 34, 'G' }, { "H", 35, 'H' }, { "I", 23, 'I' }, { "J", 36, 'J' }, { "K", 37, 'K' }, { "L", 38, 'L' },
    { "M", 50, 'M' }, { "N", 49, 'N' }, { "O", 24, 'O' }, { "P", 25, 'P' }, { "Q", 16, 'Q' }, { "R", 19, 'R' },
    { "S", 31, 'S' }, { "T", 20, 'T' }, { "U", 22, 'U' }, { "V", 47, 'V' }, { "W", 17, 'W' }, { "X", 45, 'X' },
    { "Y", 21, 'Y' }, { "Z", 44, 'Z' },
    { "0", 11, '0' }, { "1", 2, '1' }, { "2", 3, '2' }, { "3", 4, '3' }, { "4", 5, '4' },
    { "5", 6, '5' }, { "6", 7, '6' }, { "7", 8, '7' }, { "8", 9, '8' }, { "9", 10, '9' },
    { "LEFT", 105, VK_LEFT }, { "RIGHT", 106, VK_RIGHT }, { "UP", 103, VK_UP }, { "DOWN", 108, VK_DOWN },
    { "[", 26, VK_OEM_4 }, { "]", 27, VK_OEM_6 }, { ",", 51, VK_OEM_COMMA }, { ".", 52, VK_OEM_PERIOD },
};

int VirtualKeyFor(uint32_t code) {
    for (const auto& k : kKeys) {
        if (k.code == code) return k.vk;
    }
    return 0;
}

bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// The modifiers held now, as binding bits.
uint32_t ModsHeld() {
    uint32_t m = 0;
    if (Down(VK_CONTROL)) m |= kModCtrl;
    if (Down(VK_MENU)) m |= kModAlt;
    if (Down(VK_SHIFT)) m |= kModShift;
    if (Down(VK_LWIN) || Down(VK_RWIN)) m |= kModSuper;
    return m;
}

// True when the foreground window belongs to this (the game's) process.
bool GameHasFocus() {
    HWND w = GetForegroundWindow();
    if (!w) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

}  // namespace

uint32_t BaseKeyCodeFromName(const std::string& name) {
    if (name.empty()) return 0;
    std::string upper;
    upper.reserve(name.size());
    for (char c : name) upper.push_back(char(std::toupper((unsigned char) c)));
    if (upper.rfind("KEY_", 0) == 0) upper.erase(0, 4);
    // Names first: "1" is the 1 key, not raw code 1 (Esc).
    for (const auto& k : kKeys) {
        if (upper == k.name) return k.code;
    }
    // Any other number is a Linux key code, so a key with no name here is still reachable.
    if (std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
        return uint32_t(std::stoul(name));
    return 0;
}

const char* BaseKeyNameFromCode(uint32_t code) {
    for (const auto& k : kKeys) {
        if (k.code == code) return k.name;
    }
    return "?";
}

Hotkeys::~Hotkeys() = default;

void Hotkeys::Open() {
    if (_opened) return;
    _opened = true;
    _backend = "win32";
    Log("[hotkey] watching the keyboard through GetAsyncKeyState");
}

// Edges, not levels: a binding counts on the frame its key goes down, with exactly its modifiers held,
// while the game has focus. _pending holds the bindings whose key was seen held on the last ask, so
// holding a key does not repeat it.
bool Hotkeys::Pressed(uint32_t keyCode) {
    if (keyCode == 0) return false;
    Open();
    const int vk = VirtualKeyFor(keyCode & kKeyMask);
    if (!vk) return false;
    const bool down = Down(vk);
    const auto held = std::find(_pending.begin(), _pending.end(), keyCode);
    if (!down) {
        if (held != _pending.end()) _pending.erase(held);
        return false;
    }
    if (held != _pending.end()) return false;
    _pending.push_back(keyCode);
    return ModsHeld() == (keyCode & kModMask) && GameHasFocus();
}

bool Hotkeys::Held(uint32_t keyCode) {
    if (keyCode == 0) return false;
    Open();
    const int vk = VirtualKeyFor(keyCode & kKeyMask);
    return vk && Down(vk) && ModsHeld() == (keyCode & kModMask) && GameHasFocus();
}

}  // namespace dlssnr
