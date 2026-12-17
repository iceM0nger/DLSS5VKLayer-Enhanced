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
    // GPU timestamps around each warp, for the OSD and the log. Optional.
    VkPhysicalDeviceProperties props{};
    _instance->vkGetPhysicalDeviceProperties(_physicalDevice, &props);
    _tickNs = double(props.limits.timestampPeriod);
    VkQueryPoolCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = kSlots * 2;
    if (_tickNs <= 0.0 || !_vk->vkCreateQueryPool || _vk->vkCreateQueryPool(_device, &qi, nullptr, &_queries) != VK_SUCCESS)
        _queries = VK_NULL_HANDLE;
    _ready = true;
    _reason = "ready";
}

FrameWarpVk::~FrameWarpVk() {
    if (!_vk || _device == VK_NULL_HANDLE) return;
    if (_scratch) _vk->vkDestroyImage(_device, _scratch, nullptr);
    if (_scratchMem) _vk->vkFreeMemory(_device, _scratchMem, nullptr);
    if (_queries) _vk->vkDestroyQueryPool(_device, _queries, nullptr);
}

void FrameWarpVk::Record(VkCommandBuffer cb, VkImage image, int dx, int dy, const Keep* keep, uint32_t keepCount) {
    if (!_ready || !cb || !image) return;
    dx = std::max(-MaxX(), std::min(MaxX(), dx));
    dy = std::max(-MaxY(), std::min(MaxY(), dy));
    if (dx == 0 && dy == 0) return;
    ReadTimes();

    const int W = int(_w), H = int(_h);
    const int ax = std::abs(dx), ay = std::abs(dy);
    // What stays in the picture: source rows and columns, and where they land.
    const int sx0 = dx < 0 ? ax : 0, sy0 = dy < 0 ? ay : 0;
    const int tx0 = dx > 0 ? ax : 0, ty0 = dy > 0 ? ay : 0;
    const uint32_t keepW = uint32_t(W - ax), keepH = uint32_t(H - ay);

    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = range;
        b.image = img;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        return b;
    };
    auto region = [](int sx, int sy, int tx, int ty, int w, int h) {
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.srcOffset = {sx, sy, 0};
        c.dstOffset = {tx, ty, 0};
        c.extent = {uint32_t(w), uint32_t(h), 1};
        return c;
    };
    const uint32_t slot = _slot;
    _slot = (_slot + 1) % kSlots;

    // 1. The frame out to the scratch image. Its old contents are not needed (UNDEFINED); the last frame's
    // copies out of it are ordered before this by the stage mask.
    VkImageMemoryBarrier b[2] = {
        barrier(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT),
        barrier(_scratch, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT)};
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 2, b);
    if (_queries) {
        _vk->vkCmdResetQueryPool(cb, _queries, slot * 2, 2);
        _vk->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, _queries, slot * 2);
    }
    const VkImageCopy whole = region(0, 0, 0, 0, W, H);
    _vk->vkCmdCopyImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        1, &whole);

    // 2. Back, shifted, and the edge column and row once into the strips. GENERAL: the strips are then
    // widened by copies inside the frame itself, which needs one layout for reading and writing.
    b[0] = barrier(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, 0,
                   VK_ACCESS_TRANSFER_WRITE_BIT);
    b[1] = barrier(_scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 2, b);
    VkImageCopy first[3];
    uint32_t n = 0;
    first[n++] = region(sx0, sy0, tx0, ty0, int(keepW), int(keepH));
    // The column next to the picture's edge, and the row: the first line of each strip, beside the picture.
    const int seedX = dx > 0 ? ax - 1 : W - ax, seedY = dy > 0 ? ay - 1 : H - ay;
    if (ax) first[n++] = region(dx > 0 ? 0 : W - 1, sy0, seedX, ty0, 1, int(keepH));
    if (ay) first[n++] = region(sx0, dy > 0 ? 0 : H - 1, tx0, seedY, int(keepW), 1);
    _vk->vkCmdCopyImage(cb, _scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_GENERAL, n, first);

    // 3. The strips filled by doubling: 1, 2, 4 ... lines, each copy from what is already filled, away from
    // the picture. A handful of copies for any shift, where one copy per line cost a copy per pixel of it.
    VkImageMemoryBarrier self = barrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    for (int filled = 1; filled < std::max(ax, ay); filled *= 2) {
        VkImageCopy grow[2];
        uint32_t g = 0;
        if (filled < ax) {
            const int w = std::min(filled, ax - filled);
            // Filled lines sit against the picture; the next ones go further out.
            if (dx > 0) grow[g++] = region(ax - filled, ty0, ax - filled - w, ty0, w, int(keepH));
            else grow[g++] = region(W - ax + filled - w, ty0, W - ax + filled, ty0, w, int(keepH));
        }
        if (filled < ay) {
            const int h = std::min(filled, ay - filled);
            if (dy > 0) grow[g++] = region(tx0, ay - filled, tx0, ay - filled - h, int(keepW), h);
            else grow[g++] = region(tx0, H - ay + filled - h, tx0, H - ay + filled, int(keepW), h);
        }
        _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                  nullptr, 1, &self);
        _vk->vkCmdCopyImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, g, grow);
    }

    // 4. The HUD corners, back from the unmoved frame (their own copy: they land on pixels written above).
    VkImageCopy kept[8];
    uint32_t nk = 0;
    for (uint32_t i = 0; keep && i < keepCount && nk < 8; ++i) {
        const int x0 = std::max(0, keep[i].x), y0 = std::max(0, keep[i].y);
        const int x1 = std::min(W, keep[i].x + keep[i].w), y1 = std::min(H, keep[i].y + keep[i].h);
        if (x1 <= x0 || y1 <= y0) continue;
        kept[nk++] = region(x0, y0, x0, y0, x1 - x0, y1 - y0);
    }
    if (nk) {
        _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                  nullptr, 1, &self);
        _vk->vkCmdCopyImage(cb, _scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_GENERAL, nk,
                            kept);
    }

    b[0] = barrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    _vk->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                              nullptr, 1, b);
    if (_queries) {
        _vk->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, _queries, slot * 2 + 1);
        _pending[slot] = true;
    }
}

// The GPU time of the warps that have finished, from their timestamps; never waits.
void FrameWarpVk::ReadTimes() {
    if (!_queries) return;
    for (uint32_t s = 0; s < kSlots; ++s) {
        if (!_pending[s] || s == _slot) continue;
        uint64_t t[2] = {};
        if (_vk->vkGetQueryPoolResults(_device, _queries, s * 2, 2, sizeof(t), t, sizeof(uint64_t),
                                       VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            continue;
        _pending[s] = false;
        if (t[1] < t[0]) continue;
        const double ms = double(t[1] - t[0]) * _tickNs / 1e6;
        _gpuMs = _gpuMs > 0.0 ? _gpuMs * 0.9 + ms * 0.1 : ms;
        _gpuMaxMs = std::max(_gpuMaxMs, ms);
    }
}

}  // namespace dlssnr
