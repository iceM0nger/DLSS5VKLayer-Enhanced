#include "badge_vk.h"

#include "Badge_Shader_Vk.h"
#include "Tag_Images.h"
#include "../log.h"

// PNG only, and every function static: the layer lives inside someone else's process, which may carry
// its own stb_image.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../../../core/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <utility>

namespace dlssnr {

namespace {

// The compare tag's picture (Tag_Images.h), decoded and scaled to `height` pixels tall: premultiplied
// RGBA8, each output pixel the area average of the source pixels it covers. Empty if it cannot decode.
std::vector<uint8_t> LoadTag(bool on, uint32_t height, uint32_t* outW) {
    *outW = 0;
    const unsigned char* png = on ? kTagOnPng : kTagOffPng;
    const int bytes = on ? int(sizeof(kTagOnPng)) : int(sizeof(kTagOffPng));
    int sw = 0, sh = 0, comp = 0;
    unsigned char* src = stbi_load_from_memory(png, bytes, &sw, &sh, &comp, 4);
    if (!src || sw <= 0 || sh <= 0 || height == 0) {
        if (src) stbi_image_free(src);
        return {};
    }
    const uint32_t dh = std::min<uint32_t>(height, uint32_t(sh));
    const uint32_t dw = std::max<uint32_t>(1, uint32_t(std::lround(double(sw) * dh / sh)));
    const double fx = double(sw) / dw, fy = double(sh) / dh;
    std::vector<uint8_t> out(size_t(dw) * dh * 4);
    for (uint32_t y = 0; y < dh; ++y) {
        const double y0 = y * fy, y1 = y0 + fy;
        for (uint32_t x = 0; x < dw; ++x) {
            const double x0 = x * fx, x1 = x0 + fx;
            double acc[4] = { 0, 0, 0, 0 }, wsum = 0;
            for (int sy = int(y0); sy < int(std::ceil(y1)) && sy < sh; ++sy) {
                const double wy = std::min(y1, sy + 1.0) - std::max(y0, double(sy));
                for (int sx = int(x0); sx < int(std::ceil(x1)) && sx < sw; ++sx) {
                    const double w = wy * (std::min(x1, sx + 1.0) - std::max(x0, double(sx)));
                    const unsigned char* p = src + (size_t(sy) * sw + sx) * 4;
                    const double a = p[3] / 255.0;
                    for (int c = 0; c < 3; ++c) acc[c] += w * p[c] * a;
                    acc[3] += w * p[3];
                    wsum += w;
                }
            }
            uint8_t* o = &out[(size_t(y) * dw + x) * 4];
            for (int c = 0; c < 4; ++c) o[c] = uint8_t(std::lround(std::min(255.0, wsum > 0 ? acc[c] / wsum : 0.0)));
        }
    }
    stbi_image_free(src);
    *outW = dw;
    return out;
}

// 5x7 capitals, one byte per row, bit 4 = leftmost column. Only what the badge spells, plus a few
// spares; anything else draws as a space.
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
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } },
    { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'N', { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'V', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A } },
    { 'X', { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 } },
    { 'Z', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F } },
    { 'J', { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C } },
    { 'Q', { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D } },
    // Digits and a few signs, for the key names in the hint line (F10, PAGEUP, ...).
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
    { '/', { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 } },
    { ':', { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 } },
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } },
    { '_', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F } },
};

const uint8_t* GlyphRows(char c) {
    for (const Glyph& g : kFont)
        if (g.c == c) return g.rows;
    return nullptr;
}

constexpr const char* kTitle = "DLSS5-NR-VKLAYER";
constexpr const char* kSubtitle = "ENHANCED - NEURAL RENDERING ACTIVE";

uint32_t TextWidth(const char* s, uint32_t scale) {
    const uint32_t n = uint32_t(std::strlen(s));
    return n ? n * 6 * scale - scale : 0;
}

// NVIDIA-ish green, a near-black panel, near-white text.
constexpr float kGreen[3] = { 0.46f, 0.73f, 0.0f };
constexpr float kLabelGreen[3] = { 0.33f, 0.55f, 0.0f };   // toggle labels: a deeper green than the badge
constexpr float kPanel[3] = { 0.03f, 0.03f, 0.03f };
constexpr float kPanelAlpha = 0.72f;
constexpr float kText[3] = { 0.93f, 0.93f, 0.93f };
constexpr float kEnvBlue[3] = { 0.30f, 0.61f, 1.0f };   // ENV_MOD's blue, from its icon
constexpr const char* kEnvTitle = "ENV_MOD";

}  // namespace

BadgeVk::BadgeVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device,
                 VkPhysicalDevice physicalDevice, VkFormat swapchainFormat, uint32_t swapchainWidth,
                 uint32_t swapchainHeight, BadgeKind kind, const std::string& hint)
    : Shader_Vk("dlssnr-badge", vk, instance, device, physicalDevice), _kind(kind) {
    for (char c : hint) _hint.push_back(char(std::toupper(static_cast<unsigned char>(c))));
    if (device == VK_NULL_HANDLE || !_vk->vkCmdCopyImageToBuffer) { _reason = "no copy entry point"; return; }

    // The swapchain format has to blit both ways; the two working formats are near-universal but
    // are checked the same way rather than assumed.
    const auto can = [&](VkFormat f, VkFormatFeatureFlags need) {
        VkFormatProperties fp{};
        _instance->vkGetPhysicalDeviceFormatProperties(_physicalDevice, f, &fp);
        return (fp.optimalTilingFeatures & need) == need;
    };
    const int pack = OverlayPack(swapchainFormat, &_srgb, &_pixelBytes);
    if (pack < 0) {
        _reason = "the swapchain format is not one the overlays know";
        return;
    }
    _pack = uint32_t(pack);
    if (!can(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        _reason = "no storage support for the panel's format";
        return;
    }

    // Size from the screen height: font pixels of 2 at 1080p, 3 at 1440p, 4 at 2160p.
    _scale = std::min<uint32_t>(8, std::max<uint32_t>(1, uint32_t(std::lround(swapchainHeight / 540.0))));
    const uint32_t s = _scale, st = s + 1;
    if (_kind == BadgeKind::Active) {
        const uint32_t pad = 4 * s, accent = 2 * s, gap = 4 * s, lineGap = 3 * s;
        uint32_t textW = std::max(TextWidth(kTitle, st), TextWidth(kSubtitle, s));
        if (!_hint.empty()) textW = std::max(textW, TextWidth(_hint.c_str(), s));
        _w = pad + accent + gap + textW + pad;
        _h = pad + 7 * st + lineGap + 7 * s + pad;
        if (!_hint.empty()) _h += lineGap + 7 * s;
    } else if (_kind == BadgeKind::EnvMod) {
        // One line at the small font: 39 px tall at 1440p. pad, switch (8 font pixels), gap, title, gap, hint.
        const uint32_t pad = 3 * s;
        _w = pad + 8 * s + 3 * s + TextWidth(kEnvTitle, s) + (_hint.empty() ? 0 : 4 * s + TextWidth(_hint.c_str(), s)) + pad;
        _h = pad + 7 * s + pad;
    } else {
        // Twice the badge's font size: 6 px font pixels at 1440p, 42 px tall letters. The border is
        // half a font pixel wide, plus one dark pixel outside it so it reads on bright scenes too.
        _labelScale = 2 * s;
        _outline = std::max<uint32_t>(2, _labelScale / 2);
        const uint32_t edge = _outline + 1;
        _w = TextWidth(LabelText(), _labelScale) + 2 * edge;
        _h = 7 * _labelScale + 2 * edge;
        // The compare tags are pictures (badge/tags/*.svg): a twelfth of the screen tall, glow included.
        if (_kind == BadgeKind::CompareTagOff || _kind == BadgeKind::CompareTagOn) {
            uint32_t tw = 0;
            _tagRgba = LoadTag(_kind == BadgeKind::CompareTagOn,
                               std::max<uint32_t>(24, uint32_t(std::lround(swapchainHeight / 12.0))), &tw);
            if (_tagRgba.empty()) {
                _reason = "the compare tag's picture did not decode";
                return;
            }
            _w = tw;
            _h = uint32_t(_tagRgba.size() / (size_t(tw) * 4));
        }
    }
    const uint32_t margin = std::max<uint32_t>(16, uint32_t(swapchainHeight * 0.03));
    if (_w + 2 * margin > swapchainWidth || _h + 2 * margin > swapchainHeight) {
        _reason = "the window is too small for it";
        return;
    }
    _swW = swapchainWidth;
    _swH = swapchainHeight;
    _x = int32_t(_kind == BadgeKind::EnvMod ? swapchainWidth - margin - _w : margin);   // ENV_MOD: lower right
    _y = int32_t(swapchainHeight - margin - _h);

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

    if (!MakeImage(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &_badge,
                   &_badgeMem, &_badgeView) ||
        !CreateBufferResource(&_regionBuf, &_regionBufMem, VkDeviceSize(_w) * _h * _pixelBytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        _reason = "images";
        return;
    }

    // The badge's pixels, painted once on the CPU and uploaded by the first Record.
    std::vector<uint8_t> rgba;
    if (_kind == BadgeKind::Active) Paint(rgba);
    else if (_kind == BadgeKind::EnvMod) PaintEnvMod(rgba);
    else if (!_tagRgba.empty()) rgba = std::move(_tagRgba);
    else PaintLabel(rgba);
    void* mapped = nullptr;
    if (!CreateBufferResource(&_staging, &_stagingMem, rgba.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ||
        _vk->vkMapMemory(_device, _stagingMem, 0, rgba.size(), 0, &mapped) != VK_SUCCESS) {
        _reason = "staging buffer";
        return;
    }
    std::memcpy(mapped, rgba.data(), rgba.size());
    _vk->vkUnmapMemory(_device, _stagingMem);

    std::vector<VkDescriptorSetLayoutBinding> bindings = {
        CreateBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        CreateBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        CreateBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
    };
    CreateLayouts(bindings);
    if (_descriptorSetLayout == VK_NULL_HANDLE || _pipelineLayout == VK_NULL_HANDLE) { _reason = "layouts"; return; }
    std::vector<VkDescriptorPoolSize> poolSizes = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSlots },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSlots },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSlots },
    };
    CreateDescriptorPool(poolSizes, kSlots);
    CreateDescriptorSets(kSlots);
    if (_descriptorSets.size() < kSlots) { _reason = "descriptor sets"; return; }

    // Every set points at the same two images; only the constant slot differs. Written once.
    for (uint32_t i = 0; i < kSlots; ++i) {
        VkDescriptorBufferInfo bufferInfo{ _constantBuffer, _slotStride * i, sizeof(Constants) };
        VkDescriptorImageInfo badgeInfo{ VK_NULL_HANDLE, _badgeView, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorBufferInfo regionInfo{ _regionBuf, 0, VK_WHOLE_SIZE };
        const VkWriteDescriptorSet writes[] = {
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 0, 0, 1,
              VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bufferInfo, nullptr },
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 1, 0, 1,
              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &badgeInfo, nullptr, nullptr },
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, _descriptorSets[i], 2, 0, 1,
              VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &regionInfo, nullptr },
        };
        _vk->vkUpdateDescriptorSets(_device, 3, writes, 0, nullptr);
    }

    const std::vector<char> code((const char*) badge_spv, (const char*) badge_spv + sizeof(badge_spv));
    if (!CreateComputePipeline(_pipelineLayout, &_pipeline, code, "main")) { _reason = "pipeline"; return; }

    _init = true;
    _ready = true;
    _reason = "";
    if (_kind == BadgeKind::Active) Log("[badge] ready: %ux%u at (%d,%d), font %u/%u px", _w, _h, _x, _y, st, s);
    else if (_kind == BadgeKind::EnvMod) Log("[badge] ENV_MOD badge ready: %ux%u at (%d,%d): %s", _w, _h, _x, _y, _hint.c_str());
    else Log("[badge] \"%s\" label ready: %ux%u at (%d,%d)", LabelText(), _w, _h, _x, _y);
}

BadgeVk::~BadgeVk() {
    if (!_vk || _device == VK_NULL_HANDLE) return;
    if (_badgeView) _vk->vkDestroyImageView(_device, _badgeView, nullptr);
    if (_badge) _vk->vkDestroyImage(_device, _badge, nullptr);
    if (_badgeMem) _vk->vkFreeMemory(_device, _badgeMem, nullptr);
    if (_regionBuf) _vk->vkDestroyBuffer(_device, _regionBuf, nullptr);
    if (_regionBufMem) _vk->vkFreeMemory(_device, _regionBufMem, nullptr);
    if (_staging) _vk->vkDestroyBuffer(_device, _staging, nullptr);
    if (_stagingMem) _vk->vkFreeMemory(_device, _stagingMem, nullptr);
}

bool BadgeVk::MakeImage(VkFormat format, VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* memory,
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

void BadgeVk::Paint(std::vector<uint8_t>& rgba) const {
    rgba.assign(size_t(_w) * _h * 4, 0);
    const auto put = [&](int x, int y, const float* rgb, float a) {
        if (x < 0 || y < 0 || x >= int(_w) || y >= int(_h)) return;
        uint8_t* p = &rgba[(size_t(y) * _w + x) * 4];
        // Premultiplied, so the shader's "over" is b + d * (1 - b.a).
        for (int i = 0; i < 3; ++i) p[i] = uint8_t(std::lround(std::min(1.0f, rgb[i] * a) * 255.0f));
        p[3] = uint8_t(std::lround(a * 255.0f));
    };

    const uint32_t s = _scale, st = s + 1;
    const uint32_t pad = 4 * s, accent = 2 * s, gap = 4 * s, lineGap = 3 * s;
    const float r = float(3 * s);  // corner radius

    // The panel, with rounded corners.
    for (uint32_t y = 0; y < _h; ++y) {
        for (uint32_t x = 0; x < _w; ++x) {
            const float cx = std::min(float(x) + 0.5f, float(_w) - float(x) - 0.5f);
            const float cy = std::min(float(y) + 0.5f, float(_h) - float(y) - 0.5f);
            float a = kPanelAlpha;
            if (cx < r && cy < r) {
                const float d = std::hypot(r - cx, r - cy);
                a *= std::min(1.0f, std::max(0.0f, r - d + 0.5f));
            }
            if (a > 0.0f) put(int(x), int(y), kPanel, a);
        }
    }

    // The green bar down the left side.
    for (uint32_t y = pad; y < _h - pad; ++y)
        for (uint32_t x = pad; x < pad + accent; ++x) put(int(x), int(y), kGreen, 1.0f);

    const auto text = [&](const char* str, uint32_t ox, uint32_t oy, uint32_t scale, const float* rgb) {
        for (uint32_t i = 0; str[i]; ++i) {
            const uint8_t* rows = GlyphRows(str[i]);
            if (!rows) continue;
            const uint32_t gx = ox + i * 6 * scale;
            for (uint32_t row = 0; row < 7; ++row)
                for (uint32_t col = 0; col < 5; ++col)
                    if (rows[row] & (0x10u >> col))
                        for (uint32_t dy = 0; dy < scale; ++dy)
                            for (uint32_t dx = 0; dx < scale; ++dx)
                                put(int(gx + col * scale + dx), int(oy + row * scale + dy), rgb, 1.0f);
        }
    };
    const uint32_t tx = pad + accent + gap;
    text(kTitle, tx, pad, st, kGreen);
    text(kSubtitle, tx, pad + 7 * st + lineGap, s, kText);
    // The in-game keys, in green like the title, under the subtitle.
    if (!_hint.empty()) text(_hint.c_str(), tx, pad + 7 * st + lineGap + 7 * s + lineGap, s, kGreen);
}

// ENV_MOD's badge: the dark panel, a blue switch with a white knob (ENV_MOD's icon), "ENV_MOD" in blue and
// the hint in white, on one line. Premultiplied like the others; the shapes are antialiased.
void BadgeVk::PaintEnvMod(std::vector<uint8_t>& rgba) const {
    rgba.assign(size_t(_w) * _h * 4, 0);
    const auto clamp01 = [](float v) { return std::min(1.0f, std::max(0.0f, v)); };
    // "Over" in premultiplied terms, for a colour at coverage a.
    const auto over = [&](int x, int y, const float* rgb, float a) {
        if (x < 0 || y < 0 || x >= int(_w) || y >= int(_h) || a <= 0.0f) return;
        uint8_t* p = &rgba[(size_t(y) * _w + x) * 4];
        for (int i = 0; i < 3; ++i) p[i] = uint8_t(std::lround(clamp01(rgb[i] * a + p[i] / 255.0f * (1.0f - a)) * 255.0f));
        p[3] = uint8_t(std::lround(clamp01(a + p[3] / 255.0f * (1.0f - a)) * 255.0f));
    };
    // Coverage of a rounded rectangle (x0, y0, w, h, radius) at a pixel centre.
    const auto rrect = [&](float px, float py, float x0, float y0, float w, float h, float r) {
        const float qx = std::max(std::fabs(px - (x0 + w / 2)) - (w / 2 - r), 0.0f);
        const float qy = std::max(std::fabs(py - (y0 + h / 2)) - (h / 2 - r), 0.0f);
        return clamp01(r - std::hypot(qx, qy) + 0.5f);
    };

    const float s = float(_scale);
    const uint32_t k = _scale, pad = 3 * k;
    const float pillX = float(pad), pillW = 8.0f * s, pillH = 5.0f * s, pillY = (float(_h) - pillH) / 2;
    const float knobR = 1.8f * s, knobX = pillX + pillW - pillH / 2, knobY = pillY + pillH / 2;
    static constexpr float kWhite[3] = { 1.0f, 1.0f, 1.0f };
    for (uint32_t y = 0; y < _h; ++y) {
        for (uint32_t x = 0; x < _w; ++x) {
            const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
            over(int(x), int(y), kPanel, kPanelAlpha * rrect(fx, fy, 0, 0, float(_w), float(_h), 3.0f * s));
            over(int(x), int(y), kEnvBlue, rrect(fx, fy, pillX, pillY, pillW, pillH, pillH / 2));
            over(int(x), int(y), kWhite, clamp01(knobR - std::hypot(fx - knobX, fy - knobY) + 0.5f));
        }
    }
    const auto text = [&](const char* str, uint32_t ox, const float* rgb) {
        const uint32_t oy = pad;
        for (uint32_t i = 0; str[i]; ++i) {
            const uint8_t* rows = GlyphRows(str[i]);
            if (!rows) continue;
            for (uint32_t row = 0; row < 7; ++row)
                for (uint32_t col = 0; col < 5; ++col)
                    if (rows[row] & (0x10u >> col))
                        for (uint32_t dy = 0; dy < k; ++dy)
                            for (uint32_t dx = 0; dx < k; ++dx)
                                over(int(ox + i * 6 * k + col * k + dx), int(oy + row * k + dy), rgb, 1.0f);
        }
    };
    const uint32_t tx = pad + 8 * k + 3 * k;
    text(kEnvTitle, tx, kEnvBlue);
    if (!_hint.empty()) text(_hint.c_str(), tx + TextWidth(kEnvTitle, k) + 4 * k, kText);
}

void BadgeVk::PaintLabel(std::vector<uint8_t>& rgba) const {
    const uint32_t k = _labelScale, o = _outline, edge = o + 1;
    // Which pixels are letter, then everything within the border's reach of a letter.
    std::vector<uint8_t> glyph(size_t(_w) * _h, 0), ring(size_t(_w) * _h, 0);
    const char* str = LabelText();
    for (uint32_t i = 0; str[i]; ++i) {
        const uint8_t* rows = GlyphRows(str[i]);
        if (!rows) continue;
        for (uint32_t row = 0; row < 7; ++row)
            for (uint32_t col = 0; col < 5; ++col)
                if (rows[row] & (0x10u >> col))
                    for (uint32_t dy = 0; dy < k; ++dy)
                        for (uint32_t dx = 0; dx < k; ++dx)
                            glyph[size_t(edge + row * k + dy) * _w + edge + i * 6 * k + col * k + dx] = 1;
    }
    // ring: 1 = silver border, 2 = the dark pixel outside it.
    const int ro = int(o), rd = int(edge);
    for (int y = 0; y < int(_h); ++y)
        for (int x = 0; x < int(_w); ++x) {
            if (!glyph[size_t(y) * _w + x]) continue;
            for (int dy = -rd; dy <= rd; ++dy)
                for (int dx = -rd; dx <= rd; ++dx) {
                    const int px = x + dx, py = y + dy;
                    if (px < 0 || py < 0 || px >= int(_w) || py >= int(_h)) continue;
                    const int d2 = dx * dx + dy * dy;
                    uint8_t& r = ring[size_t(py) * _w + px];
                    if (d2 <= ro * ro) r = 1;
                    else if (d2 <= rd * rd && r == 0) r = 2;
                }
        }

    rgba.assign(size_t(_w) * _h * 4, 0);
    const auto put = [&](uint32_t x, uint32_t y, const float* rgb, float a) {
        uint8_t* p = &rgba[(size_t(y) * _w + x) * 4];
        for (int i = 0; i < 3; ++i) p[i] = uint8_t(std::lround(std::min(1.0f, rgb[i] * a) * 255.0f));
        p[3] = uint8_t(std::lround(a * 255.0f));
    };
    const float dark[3] = { 0.0f, 0.0f, 0.0f };
    for (uint32_t y = 0; y < _h; ++y) {
        // Silver with a light top and a darker bottom, which reads as metal rather than grey.
        const float t = float(y) / float(_h > 1 ? _h - 1 : 1);
        const float v = 0.76f - 0.26f * t;
        const float silver[3] = { v, v, v + 0.03f };
        for (uint32_t x = 0; x < _w; ++x) {
            const size_t i = size_t(y) * _w + x;
            if (glyph[i]) put(x, y, kLabelGreen, 1.0f);
            else if (ring[i] == 1) put(x, y, silver, 1.0f);
            else if (ring[i] == 2) put(x, y, dark, 0.55f);
        }
    }
}

bool BadgeVk::Record(VkCommandBuffer cb, VkImage image, float fade) {
    if (!Usable() || cb == VK_NULL_HANDLE || image == VK_NULL_HANDLE) return false;
    fade = std::min(1.0f, std::max(0.0f, fade));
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

    if (!_uploaded) {
        barrier(_badge, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { _w, _h, 1 };
        _vk->vkCmdCopyBufferToImage(cb, _staging, _badge, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(_badge, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        _uploaded = true;
    }

    const uint32_t slot = _slot;
    _slot = (_slot + 1) % kSlots;
    Constants c{ _w, _h, fade, _hdrMode, _pack, _srgb };
    std::memcpy((char*) _mappedConstantBuffer + _slotStride * slot, &c, sizeof(c));

    // The corner of the finished frame, copied as raw bits into the region buffer; the shader unpacks,
    // blends and packs it, and it is copied back. Only copies touch the swapchain image, as in the
    // composition: Doom Eternal (Windows, NVIDIA) lost the device on any blit out of its format.
    barrier(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const auto bufBarrier = [&](VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS,
                                VkPipelineStageFlags dstS) {
        VkBufferMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = _regionBuf;
        b.offset = 0;
        b.size = VK_WHOLE_SIZE;
        _vk->vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 1, &b, 0, nullptr);
    };
    // An earlier frame's copy back may still be reading the buffer.
    bufBarrier(VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copy.imageOffset = { _x, _y, 0 };
    copy.imageExtent = { _w, _h, 1 };
    _vk->vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _regionBuf, 1, &copy);
    bufBarrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    _vk->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
    _vk->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, _pipelineLayout, 0, 1, &_descriptorSets[slot],
                                 0, nullptr);
    _vk->vkCmdDispatch(cb, (_w + 7) / 8, (_h + 7) / 8, 1);
    bufBarrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT);

    // And back, then hand the image to the present as the composition would have.
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    _vk->vkCmdCopyBufferToImage(cb, _regionBuf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    return true;
}

}  // namespace dlssnr
