// Native Windows: no mouse for the frame warp (see mouse.h). Raw Input belongs to the game; registering
// it from the layer would take the game's own mouse away.
#include "mouse.h"

namespace dlssnr {

MouseInput& MouseInput::Get() {
    static MouseInput m;
    return m;
}

void MouseInput::Open() {}
bool MouseInput::Usable() const { return false; }
const char* MouseInput::Backend() const { return "none"; }
bool MouseInput::Between(double, double, double* dx, double* dy) const {
    *dx = *dy = 0.0;
    return false;
}
double MouseInput::LastMoveMs() const { return 0.0; }
int MouseInput::CursorShown() const { return -1; }
uint64_t MouseInput::Events() const { return 0; }
bool MouseInput::TotalsAt(double, double*, double*) const { return false; }
void MouseInput::Publish(std::atomic<uint32_t>*, std::atomic<uint32_t>*) {}

}  // namespace dlssnr
