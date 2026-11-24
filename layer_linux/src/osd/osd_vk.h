#pragma once
// The in-game OSD: a small panel in the top-left corner with the frame rate, frame generation, GPU and
// CPU load, power and temperatures. Shown and hidden with the OSD key (F10 by default) or the window.
//
// Drawn the way the "active" badge is (badge/badge_vk.h): the corner is blitted into an rgba16f image,
// the badge's compute pass lays the premultiplied panel over it, and it is blitted back -- no render
// pass, no storage usage on the swapchain. Unlike the badge the panel's text changes, so it is painted
// on the CPU a few times a second into one of three staging buffers and uploaded by the next Record.
#include "../shader_vk.h"

#include <string>
#include <vector>

namespace dlssnr {

struct OsdLine {
    std::string label;   // green, in the left column (a title: the whole line, across both columns)
    std::string value;   // white
    bool title = false;
};

class OsdVk : public Shader_Vk {
  public:
    OsdVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device, VkPhysicalDevice physicalDevice,
          VkFormat swapchainFormat, uint32_t swapchainWidth, uint32_t swapchainHeight);
    ~OsdVk() override;

    bool Usable() const { return CanRender() && _ready; }
    const char* Reason() const { return _reason; }

    // New text; uploaded by the next Record. At most kRows lines of kValueCols characters each.
    void SetLines(const std::vector<OsdLine>& lines);
    // Lays the panel over `image`, which must be in PRESENT_SRC_KHR and is left there.
    bool Record(VkCommandBuffer cb, VkImage image);

    static constexpr uint32_t kRows = 11;
    static constexpr uint32_t kLabelCols = 7;
    static constexpr uint32_t kValueCols = 32;

  private:
    struct Constants {
        uint32_t width;
        uint32_t height;
        float fade;
        uint32_t pad;
    };
    static constexpr uint32_t kSlots = 8;
    static constexpr uint32_t kStaging = 3;

    bool MakeImage(VkFormat format, VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* memory,
                   VkImageView* view);
    void Paint(const std::vector<OsdLine>& lines, uint8_t* rgba) const;

    bool _ready = false;
    const char* _reason = "not built";
    VkDeviceSize _slotStride = 0;
    uint32_t _slot = 0;

    uint32_t _scale = 1;
    uint32_t _w = 0, _h = 0;
    int32_t _x = 0, _y = 0;

    VkImage _panel = VK_NULL_HANDLE;
    VkDeviceMemory _panelMem = VK_NULL_HANDLE;
    VkImageView _panelView = VK_NULL_HANDLE;
    VkImage _region = VK_NULL_HANDLE;
    VkDeviceMemory _regionMem = VK_NULL_HANDLE;
    VkImageView _regionView = VK_NULL_HANDLE;
    VkBuffer _staging[kStaging] = {};
    VkDeviceMemory _stagingMem[kStaging] = {};
    void* _stagingMap[kStaging] = {};
    uint32_t _nextStaging = 0;
    int _pending = -1;          // the staging buffer the next Record uploads, -1 for none
    bool _panelInitialised = false;
};

}  // namespace dlssnr
