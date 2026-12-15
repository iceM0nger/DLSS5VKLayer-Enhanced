#pragma once
// The "DLSS5-VKLayer / NEURAL RENDERING ACTIVE" badge in the lower-left corner, and the
// "DLSS5-NR ON / OFF" labels the toggle key shows in the same place.
//
// Drawn with no render pass and no storage usage on the swapchain: the corner it covers is blitted
// into a small rgba16f image (a blit converts from any swapchain format the device can blit), one
// compute pass lays the premultiplied badge over it, and it is blitted back. Everything is recorded
// into the command buffer the composition already submits, so it costs no extra submit or wait.
#include "../shader_vk.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dlssnr {

// What the badge says. Active is the panel shown when neural rendering starts; the others are the
// in-game keys' labels (green letters with a silver border, no panel): NrOn / NrOff for the toggle key,
// Compare* for the compare key. EnvMod is ENV_MOD's small one-line badge in the lower-right corner: a
// switch, "ENV_MOD" and the hint text (the game's name and how many switches are ON).
// CompareTagOff / CompareTagOn are the small "DLSS-5 OFF" / "DLSS-5 ON" tags at the top of the compare wipe's
// line, placed every frame with SetPosition. Passes is the pass keys' label; its text is the hint ("PASSES 3").
enum class BadgeKind { Active, NrOn, NrOff, CompareOff, CompareWipe, CompareSide, EnvMod, FgOn, FgOff, Injected, Asleep,
                       CompareTagOff, CompareTagOn, Passes };
constexpr uint32_t kBadgeKinds = 14;

class BadgeVk : public Shader_Vk {
  public:
    BadgeVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device, VkPhysicalDevice physicalDevice,
            VkFormat swapchainFormat, uint32_t swapchainWidth, uint32_t swapchainHeight,
            BadgeKind kind = BadgeKind::Active, const std::string& hint = std::string());
    ~BadgeVk() override;

    bool Usable() const { return CanRender() && _ready; }
    // What the frame's numbers mean (badge.comp): 0 SDR, 1 HDR10 PQ, 2 scRGB linear.
    void SetHdrMode(uint32_t mode) { _hdrMode = mode; }
    const char* Reason() const { return _reason; }
    const std::string& Hint() const { return _hint; }
    uint32_t Width() const { return _w; }
    uint32_t Height() const { return _h; }
    // Moves it on the swapchain image; kept inside the image.
    void SetPosition(int32_t x, int32_t y) {
        _x = std::max<int32_t>(0, std::min<int32_t>(x, int32_t(_swW) - int32_t(_w)));
        _y = std::max<int32_t>(0, std::min<int32_t>(y, int32_t(_swH) - int32_t(_h)));
    }

    // Lays the badge over `image` at the given opacity (0..1). The image must be in
    // PRESENT_SRC_KHR, and is left there.
    bool Record(VkCommandBuffer cb, VkImage image, float fade);

  private:
    struct Constants {
        uint32_t width;
        uint32_t height;
        float fade;
        uint32_t mode;
        uint32_t pack;
        uint32_t srgb;
    };
    // One dispatch a frame against at most three frames in flight; eight leaves headroom.
    uint32_t _hdrMode = 0;
    static constexpr uint32_t kSlots = 8;

    bool MakeImage(VkFormat format, VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* memory,
                   VkImageView* view);
    void Paint(std::vector<uint8_t>& rgba) const;
    void PaintLabel(std::vector<uint8_t>& rgba) const;
    void PaintEnvMod(std::vector<uint8_t>& rgba) const;
    const char* LabelText() const {
        switch (_kind) {
            case BadgeKind::NrOff: return "DLSS5-NR OFF";
            case BadgeKind::CompareOff: return "COMPARE OFF";
            case BadgeKind::CompareWipe: return "COMPARE WIPE";
            case BadgeKind::CompareSide: return "COMPARE SIDE BY SIDE";
            case BadgeKind::FgOn: return "FRAME GEN 2X";
            case BadgeKind::FgOff: return "FRAME GEN OFF";
            case BadgeKind::Injected: return "DLSS5-NR INJECTED";
            case BadgeKind::Asleep: return "DLSS5-NR ASLEEP";
            case BadgeKind::CompareTagOff: return "DLSS-5 OFF";
            case BadgeKind::CompareTagOn: return "DLSS-5 ON";
            case BadgeKind::Passes: return _hint.empty() ? "PASSES" : _hint.c_str();
            default: return "DLSS5-NR ON";
        }
    }

    BadgeKind _kind = BadgeKind::Active;
    std::string _hint;   // the Active badge's third line: the in-game keys, e.g. "F10 OSD STATS   F12 NR"
    uint32_t _labelScale = 0, _outline = 0;   // toggle labels: font pixel and border width

    bool _ready = false;
    const char* _reason = "not built";
    VkDeviceSize _slotStride = 0;
    uint32_t _slot = 0;

    uint32_t _scale = 1;           // font pixel size of the second line; the title is one larger
    uint32_t _w = 0, _h = 0;       // badge size in pixels
    uint32_t _swW = 0, _swH = 0;   // the swapchain's size
    std::vector<uint8_t> _tagRgba; // a compare tag's picture until it is painted (premultiplied RGBA8)
    int32_t _x = 0, _y = 0;        // where it sits on the swapchain image

    VkImage _badge = VK_NULL_HANDLE;
    VkDeviceMemory _badgeMem = VK_NULL_HANDLE;
    VkImageView _badgeView = VK_NULL_HANDLE;
    // The corner of the frame, raw bits in the swapchain's own layout (see badge.comp).
    VkBuffer _regionBuf = VK_NULL_HANDLE;
    VkDeviceMemory _regionBufMem = VK_NULL_HANDLE;
    uint32_t _pack = 0, _srgb = 0, _pixelBytes = 4;
    VkBuffer _staging = VK_NULL_HANDLE;
    VkDeviceMemory _stagingMem = VK_NULL_HANDLE;
    bool _uploaded = false;
};

}  // namespace dlssnr
