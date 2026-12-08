#include "osd_vk.h"

#include "../badge/Badge_Shader_Vk.h"
#include "../log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace dlssnr {

namespace {

// 5x7, one byte per row, bit 4 = leftmost column. Capitals, digits and the signs the OSD writes;
// lower case is drawn as capitals, '^' is the degree sign, anything else as a space.
struct Glyph {
    char c;
    uint8_t rows[7];
};
constexpr Glyph kFont[] = {
    { 'A', { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } },
    { 'D', { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E } },
    { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } },
    { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { 'H', { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'I', { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { 'J', { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C } },
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } },
    { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'N', { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'Q', { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D } },
    { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'V', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A } },
    { 'X', { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 } },
    { 'Z', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F } },
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } },
    { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } },
    { '3', { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } },
    { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } },
    { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } },
    { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C } },
    { ',', { 0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08 } },
    { ':', { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 } },
    { '%', { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 } },
    { '/', { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 } },
    { '+', { 0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00 } },
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } },
    { '=', { 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 } },
    { '(', { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 } },
    { ')', { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 } },
    { '|', { 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { '^', { 0x0C, 0x12, 0x12, 0x0C, 0x00, 0x00, 0x00 } },
};

const uint8_t* GlyphRows(char c) {
    const char u = char(std::toupper(static_cast<unsigned char>(c)));
    for (const Glyph& g : kFont)
        if (g.c == u) return g.rows;
    return nullptr;
}

// The badge's colours: NVIDIA-ish green labels, near-white values, a near-black panel.
constexpr float kGreen[3] = { 0.46f, 0.73f, 0.0f };
constexpr float kText[3] = { 0.93f, 0.93f, 0.93f };
constexpr float kPanel[3] = { 0.03f, 0.03f, 0.03f };
constexpr float kPanelAlpha = 0.62f;
constexpr float kDim[3] = { 0.60f, 0.62f, 0.66f };
constexpr float kGraphBg[3] = { 0.24f, 0.31f, 0.42f };   // a blue-grey box behind the graph
constexpr float kAmber[3] = { 0.94f, 0.70f, 0.20f };
constexpr float kRed[3] = { 0.95f, 0.32f, 0.27f };

}  // namespace

OsdVk::OsdVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device, VkPhysicalDevice physicalDevice,
             VkFormat swapchainFormat, uint32_t swapchainWidth, uint32_t swapchainHeight)
    : Shader_Vk("dlssnr-osd", vk, instance, device, physicalDevice) {
    if (device == VK_NULL_HANDLE || !_vk->vkCmdBlitImage) { _reason = "no blit entry point"; return; }
    const auto can = [&](VkFormat f, VkFormatFeatureFlags need) {
        VkFormatProperties fp{};
        _instance->vkGetPhysicalDeviceFormatProperties(_physicalDevice, f, &fp);
        return (fp.optimalTilingFeatures & need) == need;
    };
    if (!can(swapchainFormat, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        _reason = "the swapchain format cannot be blitted";
        return;
    }
    if (!can(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                                 VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
        !can(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        _reason = "no storage support for the working formats";
        return;
    }

    // The badge's sizing: font pixels of 2 at 1080p, 3 at 1440p, 4 at 2160p.
    _scale = std::min<uint32_t>(8, std::max<uint32_t>(1, uint32_t(std::lround(swapchainHeight / 540.0))));
    const uint32_t s = _scale, pad = 5 * s, lineH = 11 * s;
    _w = pad * 2 + (kLabelCols + 1 + kValueCols) * 6 * s - s;
    _h = pad * 2 + (kRows + kGraphLines) * lineH - 4 * s;
    const uint32_t margin = std::max<uint32_t>(12, uint32_t(swapchainHeight * 0.02));
    if (_w + 2 * margin > swapchainWidth || _h + 2 * margin > swapchainHeight) {
        _reason = "the window is too small for it";
        return;
    }
    _x = int32_t(margin);
    _y = int32_t(margin);

    VkPhysicalDeviceProperties props{};
    _instance->vkGetPhysicalDeviceProperties(_physicalDevice, &props);
    const VkDeviceSize alignment = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 1);
    _slotStride = ((sizeof(Constants) + alignment - 1) / alignment) * alignment;
    if (!CreateBufferResource(&_constantBuffer, &_constantBufferMemory, _slotStride * kSlots,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ||
        _vk->vkMapMemory(_device, _constantBufferMemory, 0, _slotStride * kSlots, 0, &_mappedConstantBuffer) !=
            VK_SUCCESS) {
        _reason = "constant buffer";
        return;
    }
    if (!MakeImage(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &_panel,
                   &_panelMem, &_panelView) ||
        !MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   &_region, &_regionMem, &_regionView) ||
        !MakeImage(swapchainFormat, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &_corner,
                   &_cornerMem, nullptr)) {
        _reason = "images";
        return;
    }
    const VkDeviceSize bytes = VkDeviceSize(_w) * _h * 4;
    for (uint32_t i = 0; i < kStaging; ++i) {
        if (!CreateBufferResource(&_staging[i], &_stagingMem[i], bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ||
            _vk->vkMapMemory(_device, _stagingMem[i], 0, bytes, 0, &_stagingMap[i]) != VK_SUCCESS) {
            _reason = "staging buffers";
            return;
        }
    }

    std::vector<VkDescriptorSetLayoutBinding> bindings = {
        CreateBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        CreateBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        CreateBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
    };
    CreateLayouts(bindings);
    if (_descriptorSetLayout == VK_NULL_HANDLE || _pipelineLayout == VK_NULL_HANDLE) { _reason = "layouts"; return; }
    std::vector<VkDescriptorPoolSize> poolSizes = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSlots },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots },
    };
    CreateDescriptorPool(poolSizes, kSlots);
    CreateDescriptorSets(kSlots);
    if (_descriptorSets.size() < kSlots) { _reason = "descriptor sets"; return; }
    for (uint32_t i = 0; i < kSlots; ++i) {
        VkDescriptorBufferInfo bufferInfo{ _constantBuffer, _slotStride * i, sizeof(Constants) };
        VkDescriptorImageInfo panelInfo{ VK_NULL_HANDLE, _panelView, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo regionInfo{ VK_NULL_HANDLE, _regionView, VK_IMAGE_LAYOUT_GENERAL };
        const VkWriteDescriptorSet writes[] = {
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 0, 0, 1,
              VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bufferInfo, nullptr },
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 1, 0, 1,
              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &panelInfo, nullptr, nullptr },
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 2, 0, 1,
              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &regionInfo, nullptr, nullptr },
        };
        _vk->vkUpdateDescriptorSets(_device, 3, writes, 0, nullptr);
    }
    // The badge's blend: premultiplied "over", one multiply-add.
    const std::vector<char> code((const char*) badge_spv, (const char*) badge_spv + sizeof(badge_spv));
    if (!CreateComputePipeline(_pipelineLayout, &_pipeline, code, "main")) { _reason = "pipeline"; return; }

    _init = true;
    _ready = true;
    _reason = "";
    Log("[osd] ready: %ux%u at (%d,%d), font %u px", _w, _h, _x, _y, s);
}

OsdVk::~OsdVk() {
    if (!_vk || _device == VK_NULL_HANDLE) return;
    if (_panelView) _vk->vkDestroyImageView(_device, _panelView, nullptr);
    if (_panel) _vk->vkDestroyImage(_device, _panel, nullptr);
    if (_panelMem) _vk->vkFreeMemory(_device, _panelMem, nullptr);
    if (_regionView) _vk->vkDestroyImageView(_device, _regionView, nullptr);
    if (_region) _vk->vkDestroyImage(_device, _region, nullptr);
    if (_regionMem) _vk->vkFreeMemory(_device, _regionMem, nullptr);
    if (_corner) _vk->vkDestroyImage(_device, _corner, nullptr);
    if (_cornerMem) _vk->vkFreeMemory(_device, _cornerMem, nullptr);
    for (uint32_t i = 0; i < kStaging; ++i) {
        if (_stagingMap[i]) _vk->vkUnmapMemory(_device, _stagingMem[i]);
        if (_staging[i]) _vk->vkDestroyBuffer(_device, _staging[i], nullptr);
        if (_stagingMem[i]) _vk->vkFreeMemory(_device, _stagingMem[i], nullptr);
    }
}

bool OsdVk::MakeImage(VkFormat format, VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* memory,
                      VkImageView* view) {
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = { _w, _h, 1 };
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (_vk->vkCreateImage(_device, &ci, nullptr, image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    _vk->vkGetImageMemoryRequirements(_device, *image, &req);
    const uint32_t type = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (_vk->vkAllocateMemory(_device, &ai, nullptr, memory) != VK_SUCCESS) return false;
    if (_vk->vkBindImageMemory(_device, *image, *memory, 0) != VK_SUCCESS) return false;
    if (!view) return true;  // a transfer-only image has no view
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = *image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    return _vk->vkCreateImageView(_device, &vi, nullptr, view) == VK_SUCCESS;
}

void OsdVk::Paint(uint8_t* rgba) const {
    const std::vector<OsdLine>& lines = _lines;
    std::memset(rgba, 0, size_t(_w) * _h * 4);
    const auto put = [&](int x, int y, const float* rgb, float a) {
        if (x < 0 || y < 0 || x >= int(_w) || y >= int(_h)) return;
        uint8_t* p = &rgba[(size_t(y) * _w + x) * 4];
        for (int i = 0; i < 3; ++i) p[i] = uint8_t(std::lround(std::min(1.0f, rgb[i] * a) * 255.0f));
        p[3] = uint8_t(std::lround(a * 255.0f));
    };
    // "Over" onto what is already there (premultiplied), for the graph's layers.
    const auto over = [&](int x, int y, const float* rgb, float a) {
        if (x < 0 || y < 0 || x >= int(_w) || y >= int(_h) || a <= 0.0f) return;
        uint8_t* p = &rgba[(size_t(y) * _w + x) * 4];
        for (int i = 0; i < 3; ++i)
            p[i] = uint8_t(std::lround(std::min(1.0f, rgb[i] * a + p[i] / 255.0f * (1.0f - a)) * 255.0f));
        p[3] = uint8_t(std::lround(std::min(1.0f, a + p[3] / 255.0f * (1.0f - a)) * 255.0f));
    };
    const uint32_t s = _scale, pad = 5 * s, lineH = 11 * s;
    const uint32_t rows = std::min<uint32_t>(kRows, uint32_t(lines.size()));
    if (!rows) return;
    int graphRow = -1;
    for (uint32_t i = 0; i < rows; ++i)
        if (lines[i].graphBelow) { graphRow = int(i); break; }
    const uint32_t graphBlock = graphRow >= 0 ? kGraphLines * lineH : 0;
    // The panel only as tall as its lines, and only as wide as the longest one, with rounded corners.
    // Widest line in characters: a title spans both columns, the rest are label column + value.
    const size_t totalCols = kLabelCols + 1 + kValueCols;
    size_t longest = graphRow >= 0 ? kLabelCols + 1 + 26 : 0;   // the graph wants some width
    for (uint32_t i = 0; i < rows; ++i)
        longest = std::max(longest, lines[i].title ? std::min(lines[i].label.size(), totalCols)
                                                   : kLabelCols + 1 + std::min<size_t>(lines[i].value.size(), kValueCols));
    const uint32_t pw = std::min(_w, uint32_t(pad * 2 + longest * 6 * s - s));
    const uint32_t ph = std::min(_h, pad * 2 + rows * lineH - 4 * s + graphBlock);
    const float r = float(3 * s);
    for (uint32_t y = 0; y < ph; ++y)
        for (uint32_t x = 0; x < pw; ++x) {
            const float cx = std::min(float(x) + 0.5f, float(pw) - float(x) - 0.5f);
            const float cy = std::min(float(y) + 0.5f, float(ph) - float(y) - 0.5f);
            float a = kPanelAlpha;
            if (cx < r && cy < r) a *= std::min(1.0f, std::max(0.0f, r - std::hypot(r - cx, r - cy) + 0.5f));
            if (a > 0.0f) put(int(x), int(y), kPanel, a);
        }
    const auto text = [&](const std::string& str, size_t maxChars, uint32_t ox, uint32_t oy, const float* rgb) {
        for (size_t i = 0; i < str.size() && i < maxChars; ++i) {
            const uint8_t* g = GlyphRows(str[i]);
            if (!g) continue;
            const uint32_t gx = ox + uint32_t(i) * 6 * s;
            for (uint32_t row = 0; row < 7; ++row)
                for (uint32_t col = 0; col < 5; ++col)
                    if (g[row] & (0x10u >> col))
                        for (uint32_t dy = 0; dy < s; ++dy)
                            for (uint32_t dx = 0; dx < s; ++dx)
                                put(int(gx + col * s + dx), int(oy + row * s + dy), rgb, 1.0f);
        }
    };
    for (uint32_t i = 0; i < rows; ++i) {
        const uint32_t y = pad + i * lineH + (graphRow >= 0 && int(i) > graphRow ? graphBlock : 0);
        if (lines[i].title) {
            text(lines[i].label, totalCols, pad, y, lines[i].dim ? kDim : kGreen);
            continue;
        }
        text(lines[i].label, kLabelCols, pad, y, kGreen);
        text(lines[i].value, kValueCols, pad + (kLabelCols + 1) * 6 * s, y, kText);
    }
    if (graphRow < 0) return;

    // The frame-time graph: a box the width of the panel, one column per few frames, newest on the right.
    // The dashed line is the median frame time; a frame half again as slow is amber, twice as slow red.
    const int gx0 = int(pad), gy0 = int(pad + (graphRow + 1) * lineH);
    const int gw = int(pw) - 2 * int(pad), gh = int(graphBlock) - int(4 * s);
    if (gw < 8 || gh < 8) return;
    const float gr = float(2 * s);
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const float cx = std::min(float(x) + 0.5f, float(gw) - float(x) - 0.5f);
            const float cy = std::min(float(y) + 0.5f, float(gh) - float(y) - 0.5f);
            float a = 0.42f;
            if (cx < gr && cy < gr) a *= std::min(1.0f, std::max(0.0f, gr - std::hypot(gr - cx, gr - cy) + 0.5f));
            over(gx0 + x, gy0 + y, kGraphBg, a);
        }
    const std::vector<float>& g = _graph;
    const size_t n = g.size();
    if (n < 2) return;
    std::vector<float> sorted(g);
    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
    const float median = std::max(0.1f, sorted[n / 2]);
    const float peak = *std::max_element(g.begin(), g.end());
    // The scale: up to the slowest frame (with room), at least twice the median, in whole 5 ms steps.
    float top = std::max(peak * 1.15f, median * 2.0f);
    top = std::max(5.0f, std::ceil(top / 5.0f) * 5.0f);
    const auto yOf = [&](float ms) {
        return gy0 + gh - 1 - int(std::lround(std::min(ms, top) / top * float(gh - 1)));
    };
    const int ym = yOf(median);
    for (int x = 0; x < gw; x += int(4 * s))
        for (int d = 0; d < int(2 * s) && x + d < gw; ++d) over(gx0 + x + d, ym, kText, 0.35f);
    const int thick = std::max(1, int(s) / 2 + 1);
    int prevY = -1;
    for (int x = 0; x < gw; ++x) {
        const float f = float(x) * float(n - 1) / float(std::max(1, gw - 1));
        const size_t i0 = size_t(f);
        const size_t i1 = std::min(n - 1, i0 + 1);
        const float v = g[i0] + (g[i1] - g[i0]) * (f - float(i0));
        // The column's worst frame decides its colour, so a single spike is not lost between columns.
        const float worst = std::max(g[i0], g[i1]);
        const float* col = worst > median * 2.0f ? kRed : worst > median * 1.5f ? kAmber : kGreen;
        const int y = yOf(v);
        for (int yy = y + 1; yy < gy0 + gh; ++yy) over(gx0 + x, yy, col, 0.16f);
        const int a = prevY < 0 ? y : std::min(prevY, y), b = prevY < 0 ? y : std::max(prevY, y);
        for (int yy = a - thick / 2; yy <= b + (thick - 1) / 2; ++yy) over(gx0 + x, yy, col, 1.0f);
        prevY = y;
    }
    // The scale's top, small and grey, in the corner.
    char label[16];
    std::snprintf(label, sizeof(label), "%.0f MS", double(top));
    text(label, 8, uint32_t(gx0) + 2 * s, uint32_t(gy0) + 2 * s, kDim);
}

void OsdVk::Repaint() {
    const uint32_t i = _nextStaging;
    _nextStaging = (_nextStaging + 1) % kStaging;
    _canvas.resize(size_t(_w) * _h * 4);
    Paint(_canvas.data());
    std::memcpy(_stagingMap[i], _canvas.data(), _canvas.size());
    _pending = int(i);
}

void OsdVk::SetLines(const std::vector<OsdLine>& lines) {
    if (!Usable()) return;
    _lines = lines;
    Repaint();
}

void OsdVk::SetGraph(const std::vector<float>& frameMs) {
    if (!Usable()) return;
    _graph = frameMs;
    if (_pending < 0 && !_lines.empty()) Repaint();
}

bool OsdVk::Record(VkCommandBuffer cb, VkImage image) {
    if (!Usable() || cb == VK_NULL_HANDLE || image == VK_NULL_HANDLE) return false;
    if (!_panelInitialised && _pending < 0) return false;  // nothing painted yet
    const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    const auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags srcA,
                             VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = range;
        _vk->vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    GpuMark(cb, "osd: start");
    // New text: into the panel image, after whatever earlier frame was still blending the old one.
    if (_pending >= 0) {
        barrier(_panel, _panelInitialised ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { _w, _h, 1 };
        _vk->vkCmdCopyBufferToImage(cb, _staging[_pending], _panel, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(_panel, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        _panelInitialised = true;
        _pending = -1;
    }

    // DLSSNR_OSD_STEP, for finding which step a driver objects to: 1 stops after the panel upload,
    // 2 after reading the frame's corner, 3 after the blend; unset or 0 draws the whole OSD.
    static const int step = [] {
        const char* e = getenv("DLSSNR_OSD_STEP");
        return e ? std::atoi(e) : 0;
    }();
    GpuMark(cb, "osd: panel uploaded");
    if (step == 1) return true;
    const auto backToPresent = [&] {
        barrier(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        return true;
    };

    const uint32_t slot = _slot;
    _slot = (_slot + 1) % kSlots;
    Constants c{ _w, _h, 1.0f, _hdrMode };
    std::memcpy((char*) _mappedConstantBuffer + _slotStride * slot, &c, sizeof(c));

    // The swapchain image in the transfer layouts the composition uses, not GENERAL: some games'
    // swapchains (Doom Eternal on NVIDIA under Windows) lose the device when blitted in GENERAL.
    barrier(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(_region, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[0] = { _x, _y, 0 };
    blit.srcOffsets[1] = { _x + int32_t(_w), _y + int32_t(_h), 1 };
    blit.dstOffsets[0] = { 0, 0, 0 };
    blit.dstOffsets[1] = { int32_t(_w), int32_t(_h), 1 };
    // Copied out of the swapchain image, then blitted (converted) between the layer's own images.
    VkImageCopy copy{};
    copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copy.srcOffset = { _x, _y, 0 };
    copy.extent = { _w, _h, 1 };
    barrier(_corner, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    _vk->vkCmdCopyImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _corner, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        1, &copy);
    barrier(_corner, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    GpuMark(cb, "osd: corner copied");
    blit.srcOffsets[0] = { 0, 0, 0 };
    blit.srcOffsets[1] = { int32_t(_w), int32_t(_h), 1 };
    _vk->vkCmdBlitImage(cb, _corner, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _region, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                        VK_FILTER_NEAREST);
    GpuMark(cb, "osd: corner read");
    if (step == 2) return backToPresent();
    barrier(_region, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    _vk->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
    _vk->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1, &_descriptorSets[slot],
                                 0, nullptr);
    _vk->vkCmdDispatch(cb, (_w + 7) / 8, (_h + 7) / 8, 1);
    GpuMark(cb, "osd: blended");
    if (step == 3) return backToPresent();
    barrier(_region, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    std::swap(blit.srcOffsets, blit.dstOffsets);
    barrier(_corner, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    _vk->vkCmdBlitImage(cb, _region, VK_IMAGE_LAYOUT_GENERAL, _corner, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                        VK_FILTER_NEAREST);
    barrier(_corner, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    std::swap(copy.srcOffset, copy.dstOffset);
    _vk->vkCmdCopyImage(cb, _corner, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        1, &copy);
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    GpuMark(cb, "osd: done");
    return true;
}

}  // namespace dlssnr
