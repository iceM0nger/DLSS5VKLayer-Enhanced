// Frame warp's pass: see framewarp.h.
#include "framewarp.h"
#include "../log.h"

#include <algorithm>
#include <cstdlib>

namespace dlssnr {

FrameWarpVk::FrameWarpVk(const DeviceTable* vk, const InstanceTable* instance, VkDevice device,
                         VkPhysicalDevice physicalDevice, VkFormat format, uint32_t width, uint32_t height)
    : Shader_Vk("framewarp", vk, instance, device, physicalDevice), _format(format), _w(width), _h(height) {
    if (!_vk || !_instance || _w < 64 || _h < 64) {
        _reason = "no device";
        return;
    }
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = _format;
    ci.extent = {_w, _h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (_vk->vkCreateImage(_device, &ci, nullptr, &_scratch) != VK_SUCCESS) {
        _scratch = VK_NULL_HANDLE;
        _reason = "could not make the scratch image";
        return;
    }
    VkMemoryRequirements req{};
    _vk->vkGetImageMemoryRequirements(_device, _scratch, &req);
    const uint32_t type = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || _vk->vkAllocateMemory(_device, &ai, nullptr, &_scratchMem) != VK_SUCCESS) {
        _scratchMem = VK_NULL_HANDLE;
        _reason = "no memory for the scratch image";
        return;
    }
    if (_vk->vkBindImageMemory(_device, _scratch, _scratchMem, 0) != VK_SUCCESS) {
        _reason = "could not bind the scratch image";
        return;
    }
    _regions.reserve(1 + size_t(MaxX()) + size_t(MaxY()));
    _ready = true;
    _reason = "ready";
}

FrameWarpVk::~FrameWarpVk() {
    if (!_vk || _device == VK_NULL_HANDLE) return;
    if (_scratch) _vk->vkDestroyImage(_device, _scratch, nullptr);
    if (_scratchMem) _vk->vkFreeMemory(_device, _scratchMem, nullptr);
}

void FrameWarpVk::Record(VkCommandBuffer cb, VkImage image, int dx, int dy, const Keep* keep, uint32_t keepCount) {
    if (!_ready || !cb || !image) return;
    dx = std::max(-MaxX(), std::min(MaxX(), dx));
    dy = std::max(-MaxY(), std::min(MaxY(), dy));
    if (dx == 0 && dy == 0) return;

    const int W = int(_w), H = int(_h);
    const int ax = std::abs(dx), ay = std::abs(dy);
    // What stays in the picture: source rows and columns, and where they land.
    const int sx0 = dx < 0 ? ax : 0, sy0 = dy < 0 ? ay : 0;
    const int tx0 = dx > 0 ? ax : 0, ty0 = dy > 0 ? ay : 0;
    const uint32_t keepW = uint32_t(W - ax), keepH = uint32_t(H - ay);

    _regions.clear();
    VkImageCopy c{};
    c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.srcOffset = {sx0, sy0, 0};
    c.dstOffset = {tx0, ty0, 0};
    c.extent = {keepW, keepH, 1};
    _regions.push_back(c);
    // The uncovered columns: each takes the picture's edge column, shifted with the rest.
    const int edgeCol = dx > 0 ? 0 : W - 1;
    for (int i = 0; i < ax; ++i) {
        VkImageCopy e = c;
        e.srcOffset = {edgeCol, sy0, 0};
        e.dstOffset = {dx > 0 ? i : W - ax + i, ty0, 0};
        e.extent = {1, keepH, 1};
        _regions.push_back(e);
    }
    // The uncovered rows, likewise. The corner where both meet keeps the unshifted picture: a few pixels.
    const int edgeRow = dy > 0 ? 0 : H - 1;
    for (int i = 0; i < ay; ++i) {
        VkImageCopy e = c;
        e.srcOffset = {sx0, edgeRow, 0};
        e.dstOffset = {tx0, dy > 0 ? i : H - ay + i, 0};
        e.extent = {keepW, 1, 1};
        _regions.push_back(e);
    }

    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b[2]{};
    for (auto& x : b) {
        x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        x.subresourceRange = range;
    }
    // The frame out to the scratch image. The scratch image's old contents are not needed (UNDEFINED);
    // the last frame's copies out of it are ordered before this by the stage mask.
    b[0].image = image;
    b[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[1].image = _scratch;
    b[1].srcAccessMask = 0;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 2, b);
    VkImageCopy whole{};
    whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.extent = {_w, _h, 1};
    _vk->vkCmdCopyImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        1, &whole);

    // And back, shifted.
    b[0].srcAccessMask = 0;  // the read above only has to finish before the writes below
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 2, b);
    _vk->vkCmdCopyImage(cb, _scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        uint32_t(_regions.size()), _regions.data());

    // The HUD corners, back from the unmoved frame. A copy of its own, after a barrier: these land on pixels
    // the copy above wrote, and regions of one copy may not overlap.
    VkImageCopy kept[8];
    uint32_t nk = 0;
    for (uint32_t i = 0; keep && i < keepCount && nk < 8; ++i) {
        const int x0 = std::max(0, keep[i].x), y0 = std::max(0, keep[i].y);
        const int x1 = std::min(W, keep[i].x + keep[i].w), y1 = std::min(H, keep[i].y + keep[i].h);
        if (x1 <= x0 || y1 <= y0) continue;
        VkImageCopy k{};
        k.srcSubresource = k.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        k.srcOffset = k.dstOffset = {x0, y0, 0};
        k.extent = {uint32_t(x1 - x0), uint32_t(y1 - y0), 1};
        kept[nk++] = k;
    }
    if (nk) {
        VkImageMemoryBarrier w = b[0];
        w.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        w.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        w.oldLayout = w.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                  nullptr, 1, &w);
        _vk->vkCmdCopyImage(cb, _scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nk, kept);
    }

    b[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                              nullptr, 1, b);
}

}  // namespace dlssnr
