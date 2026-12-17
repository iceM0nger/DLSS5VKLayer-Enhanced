#pragma once
// Raw mouse movement for the frame warp (framewarp.h), timestamped on the layer's clock.
//
// The warp needs to know how far the mouse moved between the moment a frame was made and the moment it
// is shown. Games read the mouse as raw counts (no pointer acceleration), and so does this: a reader
// thread adds every movement to two running totals and keeps a short history of them, each stamped
// with std::chrono::steady_clock in milliseconds (the layer's NowMs). Between(t0, t1) is then the
// movement in that span, read off the history.
//
// Two backends, the same two the in-game keys use (hotkey.h), in the other order of preference:
//
//   XInput2  raw motion events selected on the root window. No permission needed, delivered whatever
//            has focus, and Xwayland turns a locked Wayland pointer's relative motion into them, so a
//            Proton game holding the mouse for its camera still produces them.
//   evdev    the kernel's mice (/dev/input/event*, REL_X / REL_Y). Needs the 'input' group. Used when
//            there is no X server, or none that answers.
//
// Native Windows has none: Raw Input is registered per process and device class, so registering it
// here would take the mouse away from the game itself. Usable() is false there and the warp says so.
#include <atomic>
#include <cstdint>

namespace dlssnr {

class MouseInput {
  public:
    static MouseInput& Get();

    // Starts the reader thread, the first time. Cheap afterwards.
    void Open();
    // A backend is reading the mouse.
    bool Usable() const;
    const char* Backend() const;
    // The raw counts moved between t0 and t1 (steady-clock milliseconds), right and down positive.
    // False when the history does not reach back to t0 (the reader started later, or the span is too
    // old); *dx and *dy are then what is known.
    bool Between(double t0, double t1, double* dx, double* dy) const;
    // When the mouse last moved (steady-clock ms), 0 never.
    double LastMoveMs() const;
    // Whether the X cursor shows now: 1 shown (a menu), 0 hidden (the game holds the mouse for its camera),
    // -1 unknown (no X server, or no XFixes). Checked ten times a second by the reader thread.
    int CursorShown() const;
    // Mouse events read so far (for the log's events per second).
    uint64_t Events() const;
    // The running totals as they stood at t (ms, steady clock). False if the history does not reach back.
    bool TotalsAt(double t, double* x, double* y) const;
    // From now on every movement also writes the running totals x16 (wrapping) here, for the helper.
    // nullptr stops it. The memory has to outlive the reader or be withdrawn first.
    void Publish(std::atomic<uint32_t>* x16, std::atomic<uint32_t>* y16);

  private:
    MouseInput() = default;
};

}  // namespace dlssnr
