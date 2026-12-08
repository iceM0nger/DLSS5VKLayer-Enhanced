#pragma once
// The in-game OSD: a small panel in the top-left corner with the frame rate, frame generation, GPU and
// CPU load, power and temperatures. Shown and hidden with the OSD key (F10 by default) or the window.
//
// Drawn the way the "active" badge is (badge/badge_vk.h): the corner is blitted into an rgba16f image,
// the badge's compute pass lays the premultiplied panel over it, and it is blitted back -- no render
// pass, no storage usage on the swapchain. Unlike the badge the panel's text changes, so it is painted
// on the CPU into one of four staging buffers and uploaded by the next Record: the text four times a
// second, the frame-time graph under it twenty times a second (only once the last paint was uploaded).
#include "../shader_vk.h"

#include <string>
#include <vector>

namespace dlssnr {

// GPU crash markers (VK_NV_device_diagnostic_checkpoints), set by the layer when the extension is on.
// Each call leaves a marker in the command buffer; after a DEVICE_LOST the layer logs the last ones the
// GPU reached. The tag must be a string literal: the driver keeps the pointer.
inline void (*g_gpuMark)(VkCommandBuffer cb, const char* tag) = nullptr;
inline void GpuMark(VkCommandBuffer cb, const char* tag) { if (g_gpuMark) g_gpuMark(cb, tag); }

struct OsdLine {
    std::string label;   // green, in the left column (a title: the whole line, across both columns)
    std::string value;   // white
    bool title = false;
    bool dim = false;         // a title drawn in grey (the hardware's names at the bottom)
    bool graphBelow = false;  // the frame-time graph goes under this line
};

class OsdVk : public Shader_Vk {
  public:
    OsdVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device, VkPhysicalDevice physicalDevice,
          VkFormat swapchainFormat, uint32_t swapchainWidth, uint32_t swapchainHeight);
    ~OsdVk() override;

    bool Usable() const { return CanRender() && _ready; }
    // What the frame's numbers mean (badge.comp): 0 SDR, 1 HDR10 PQ, 2 scRGB linear.
    void SetHdrMode(uint32_t mode) { _hdrMode = mode; }
    const char* Reason() const { return _reason; }

    // New text; uploaded by the next Record. At most kRows lines of kValueCols characters each.
    void SetLines(const std::vector<OsdLine>& lines);
    // New frame times for the graph, oldest first, in milliseconds. Painted with the current text, but only
    // when the previous paint has been uploaded, so a fast caller never outruns the staging buffers.
    void SetGraph(const std::vector<float>& frameMs);
    // Lays the panel over `image`, which must be in PRESENT_SRC_KHR and is left there.
    bool Record(VkCommandBuffer cb, VkImage image);

    static constexpr uint32_t kRows = 16;
    static constexpr uint32_t kGraphLines = 5;   // the graph's height, in text lines
    static constexpr uint32_t kLabelCols = 7;
    static constexpr uint32_t kValueCols = 32;

  private:
    struct Constants {
        uint32_t width;
        uint32_t height;
        float fade;
        uint32_t pad;
    };
    uint32_t _hdrMode = 0;
    static constexpr uint32_t kSlots = 8;
    static constexpr uint32_t kStaging = 4;

    bool MakeImage(VkFormat format, VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* memory,
                   VkImageView* view);
    void Paint(uint8_t* rgba) const;
    void Repaint();

    std::vector<OsdLine> _lines;
    std::vector<float> _graph;
    // Painted here, in ordinary memory, then copied to a staging buffer in one go. The staging memory is
    // host-visible and often write-combined: fine to write, very slow to read, and the graph's blending
    // reads every pixel it touches (painting into it directly cost tens of milliseconds a frame).
    std::vector<uint8_t> _canvas;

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
    // The swapchain's corner in the swapchain's own format. The swapchain image is only ever copied
    // to and from (as the composition does); the format change is a blit between the layer's own
    // images. Blitting the swapchain image itself lost the device in Doom Eternal (Windows, NVIDIA).
    VkImage _corner = VK_NULL_HANDLE;
    VkDeviceMemory _cornerMem = VK_NULL_HANDLE;
    VkBuffer _staging[kStaging] = {};
    VkDeviceMemory _stagingMem[kStaging] = {};
    void* _stagingMap[kStaging] = {};
    uint32_t _nextStaging = 0;
    int _pending = -1;          // the staging buffer the next Record uploads, -1 for none
    bool _panelInitialised = false;
};

}  // namespace dlssnr
