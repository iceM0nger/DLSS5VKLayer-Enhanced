#pragma once
// Frame warp, experimental: the idea of NVIDIA Reflex 2 Frame Warp without NVIDIA's runtime or the
// game's camera.
//
// A frame shows the camera as it was when the game read the mouse for it. By the time it is on screen
// the mouse has moved on: a frame's render time, the frame generation's wait, the queue. Reflex 2 turns
// the finished frame by that newer movement just before it is shown, so a camera turn appears sooner.
// It knows the game's camera and depth (the game hands them over) and fills what the turn uncovers with
// a trained model.
//
// The layer has neither, so this is the simple form, the one VR's "timewarp" started with: a turn of a
// few tenths of a degree moves a distant scene across the screen almost as a whole, so the frame is
// shifted by the mouse movement times a gain (pixels per count), and the strip the shift uncovers takes
// the edge pixels beside it. Near objects are not right (they move with the background), the HUD moves
// too, and roll and movement are not corrected: only the camera turn the mouse makes.
//
// The pass is copies only -- no shader, no storage usage on the swapchain, any format: the frame is
// copied out to a scratch image of its own format and copied back shifted, with the edge column or row
// repeated into the uncovered strip. The image is in PRESENT_SRC_KHR before and after.
//
// The gain is the user's (the window's "Pixels per mouse count"), because it depends on the game's
// mouse sensitivity and field of view; see layer.cpp, WarpShiftFor, for when a frame was made and how
// far it is shifted.
#include "../shader_vk.h"

namespace dlssnr {

class FrameWarpVk : public Shader_Vk {
  public:
    FrameWarpVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device, VkPhysicalDevice physicalDevice,
                VkFormat format, uint32_t width, uint32_t height);
    ~FrameWarpVk() override;

    bool Usable() const { return _ready; }
    const char* Reason() const { return _reason; }

    // The largest shift it does, in pixels, per axis.
    int MaxX() const { return int(_w / 16); }
    int MaxY() const { return int(_h / 16); }

    // A part of the frame put back unmoved after the shift: the game's HUD (it is in the frame, so the shift
    // moves it too). Pixels of the frame; clipped to it.
    struct Keep {
        int x, y, w, h;
    };

    // Moves the picture in `image` (PRESENT_SRC_KHR, left there) by (dx, dy) pixels: positive moves it
    // right and down. Clamped to MaxX / MaxY. Nothing is recorded for (0, 0). Then copies each of `keep`
    // (up to 8) back from the unmoved frame.
    void Record(VkCommandBuffer cb, VkImage image, int dx, int dy, const Keep* keep = nullptr, uint32_t keepCount = 0);

    // The warp's GPU time, from timestamps: smoothed, and the largest since TakeMaxMs. 0 before the first
    // finished warp, or where the device has no timestamps.
    double GpuMs() const { return _gpuMs; }
    double TakeMaxMs() {
        const double m = _gpuMaxMs;
        _gpuMaxMs = 0.0;
        return m;
    }

  private:
    bool _ready = false;
    const char* _reason = "not built";
    VkFormat _format = VK_FORMAT_UNDEFINED;
    uint32_t _w = 0, _h = 0;
    VkImage _scratch = VK_NULL_HANDLE;
    VkDeviceMemory _scratchMem = VK_NULL_HANDLE;
    static constexpr uint32_t kSlots = 8;
    VkQueryPool _queries = VK_NULL_HANDLE;
    double _tickNs = 0.0;
    uint32_t _slot = 0;
    bool _pending[kSlots] = {};
    double _gpuMs = 0.0, _gpuMaxMs = 0.0;
    void ReadTimes();
};

}  // namespace dlssnr
