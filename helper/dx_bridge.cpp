// The helper's side of the DX bridge (common/dx_bridge.h): frames from the dxgi.dll proxy in a DX12 game.
//
// A thread of its own with a Vulkan device of its own, on the GPU the game uses (matched by LUID). It
// imports the proxy's shared texture and fence by name and works on the texture between the proxy's two
// fence values. Kept apart from the model's device on purpose: increment 1 only proves the exchange, and a
// separate device cannot disturb the helper's work for Vulkan games.
//
// Increment 1 (kModeTest): the frame gets a quarter-size copy of itself in the top-left corner. If that
// shows in the game, sharing, fence sync and image layouts all work across D3D12 and Vulkan.
#include "logging.h"
#include "../common/dx_bridge.h"

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace dlssnr;
namespace xb = dlssnr::dxbridge;

namespace {

#define BRIDGE_INSTANCE_FNS(X)                                                                           \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties2)                 \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFormatProperties)                   \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)                      \
    X(vkEnumerateDeviceExtensionProperties)
#define BRIDGE_DEVICE_FNS(X)                                                                             \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkDestroyCommandPool)                \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer)    \
    X(vkQueueSubmit) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences)              \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory)               \
    X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateSemaphore) X(vkDestroySemaphore)                      \
    X(vkImportSemaphoreWin32HandleKHR) X(vkCmdPipelineBarrier) X(vkCmdBlitImage) X(vkCmdCopyImage)       \
    X(vkDeviceWaitIdle) X(vkGetSemaphoreCounterValue)

struct Bridge {
    HMODULE lib = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
#define X(n) PFN_##n n = nullptr;
    BRIDGE_INSTANCE_FNS(X)
    BRIDGE_DEVICE_FNS(X)
#undef X
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint8_t luid[VK_LUID_SIZE] = {};
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    bool cbPending = false;

    // The game's frame, shared, and a private copy for the test drawing.
    VkImage shared = VK_NULL_HANDLE;
    VkDeviceMemory sharedMem = VK_NULL_HANDLE;
    VkImage scratch = VK_NULL_HANDLE;
    VkDeviceMemory scratchMem = VK_NULL_HANDLE;
    VkSemaphore fence = VK_NULL_HANDLE;  // the proxy's D3D12 fence, as a timeline semaphore
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkFilter filter = VK_FILTER_LINEAR;
    uint32_t width = 0, height = 0;
    bool ready = false;
};

Bridge g;
xb::Box* g_box = nullptr;

void SetError(const char* fmt, ...) {
    char buf[sizeof(g_box->error)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Log("[dx] %s", buf);
    if (g_box) memcpy(g_box->error, buf, sizeof buf);
}

VkFormat FromDxgi(uint32_t f) {
    switch (f) {
        case 28: case 29: return VK_FORMAT_R8G8B8A8_UNORM;         // R8G8B8A8_UNORM(_SRGB)
        case 87: case 91: return VK_FORMAT_B8G8R8A8_UNORM;         // B8G8R8A8_UNORM(_SRGB)
        case 24: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;        // R10G10B10A2_UNORM
        case 10: return VK_FORMAT_R16G16B16A16_SFLOAT;             // R16G16B16A16_FLOAT
        default: return VK_FORMAT_UNDEFINED;
    }
}

bool LoadLoader() {
    if (g.gipa) return true;
    g.lib = LoadLibraryW(L"vulkan-1.dll");
    if (!g.lib) { SetError("vulkan-1.dll not found"); return false; }
    g.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void*>(GetProcAddress(g.lib, "vkGetInstanceProcAddr")));
    if (!g.gipa) { SetError("vkGetInstanceProcAddr missing"); return false; }
    g.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(g.gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    return g.vkCreateInstance != nullptr;
}

bool MakeInstance() {
    if (g.instance) return true;
    if (!LoadLoader()) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "dlssnr dx bridge";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (g.vkCreateInstance(&ici, nullptr, &g.instance) != VK_SUCCESS) { SetError("vkCreateInstance failed"); return false; }
#define X(n) g.n = reinterpret_cast<PFN_##n>(g.gipa(g.instance, #n));
    BRIDGE_INSTANCE_FNS(X)
#undef X
    return true;
}

void DropImages() {
    if (!g.device) return;
    if (g.cbPending) {
        g.vkWaitForFences(g.device, 1, &g.done, VK_TRUE, 2000ull * 1000 * 1000);
        g.cbPending = false;
    }
    g.vkDeviceWaitIdle(g.device);
    if (g.shared) g.vkDestroyImage(g.device, g.shared, nullptr);
    if (g.sharedMem) g.vkFreeMemory(g.device, g.sharedMem, nullptr);
    if (g.scratch) g.vkDestroyImage(g.device, g.scratch, nullptr);
    if (g.scratchMem) g.vkFreeMemory(g.device, g.scratchMem, nullptr);
    if (g.fence) g.vkDestroySemaphore(g.device, g.fence, nullptr);
    g.shared = g.scratch = VK_NULL_HANDLE;
    g.sharedMem = g.scratchMem = VK_NULL_HANDLE;
    g.fence = VK_NULL_HANDLE;
    g.ready = false;
}

void DropDevice() {
    DropImages();
    if (!g.device) return;
    if (g.done) g.vkDestroyFence(g.device, g.done, nullptr);
    if (g.pool) g.vkDestroyCommandPool(g.device, g.pool, nullptr);
    g.vkDestroyDevice(g.device, nullptr);
    g.device = VK_NULL_HANDLE;
    g.pool = VK_NULL_HANDLE;
    g.cb = VK_NULL_HANDLE;
    g.done = VK_NULL_HANDLE;
}

// The device on the game's GPU: the adapter LUID the proxy wrote.
bool MakeDevice(const uint8_t* wantLuid) {
    if (g.device && memcmp(g.luid, wantLuid, VK_LUID_SIZE) == 0) return true;
    DropDevice();
    if (!MakeInstance()) return false;
    uint32_t n = 0;
    g.vkEnumeratePhysicalDevices(g.instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    g.vkEnumeratePhysicalDevices(g.instance, &n, devs.data());
    g.phys = VK_NULL_HANDLE;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        g.vkGetPhysicalDeviceProperties2(d, &p);
        if (id.deviceLUIDValid && memcmp(id.deviceLUID, wantLuid, VK_LUID_SIZE) == 0) {
            g.phys = d;
            Log("[dx] the game's GPU: %s", p.properties.deviceName);
            break;
        }
    }
    if (!g.phys) { SetError("no Vulkan device has the game's adapter LUID"); return false; }
    memcpy(g.luid, wantLuid, VK_LUID_SIZE);

    uint32_t qn = 0;
    g.vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    g.vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &qn, qf.data());
    g.family = UINT32_MAX;
    for (uint32_t i = 0; i < qn; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g.family = i; break; }
    if (g.family == UINT32_MAX) { SetError("no graphics queue"); return false; }

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* exts[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = exts;
    if (g.vkCreateDevice(g.phys, &dci, nullptr, &g.device) != VK_SUCCESS) {
        SetError("vkCreateDevice failed (external memory/semaphore win32 or timeline semaphores missing)");
        g.device = VK_NULL_HANDLE;
        return false;
    }
#define X(n) g.n = reinterpret_cast<PFN_##n>(g.vkGetDeviceProcAddr(g.device, #n));
    BRIDGE_DEVICE_FNS(X)
#undef X
    g.vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g.family;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandBufferCount = 1;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (g.vkCreateCommandPool(g.device, &pci, nullptr, &g.pool) != VK_SUCCESS ||
        (cai.commandPool = g.pool, g.vkAllocateCommandBuffers(g.device, &cai, &g.cb) != VK_SUCCESS) ||
        g.vkCreateFence(g.device, &fci, nullptr, &g.done) != VK_SUCCESS) {
        SetError("could not make the command buffer");
        DropDevice();
        return false;
    }
    return true;
}

int MemoryType(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    g.vkGetPhysicalDeviceMemoryProperties(g.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return int(i);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (bits & (1u << i)) return int(i);
    return -1;
}

bool MakeImage(VkImage& img, VkDeviceMemory& mem, const wchar_t* importName) {
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, importName ? &ext : nullptr};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = g.format;
    ci.extent = {g.width, g.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (g.vkCreateImage(g.device, &ci, nullptr, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    g.vkGetImageMemoryRequirements(g.device, img, &req);
    const int type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type < 0) return false;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = img;
    VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &ded};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    imp.name = importName;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, importName ? static_cast<const void*>(&imp) : nullptr};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = uint32_t(type);
    if (g.vkAllocateMemory(g.device, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    return g.vkBindImageMemory(g.device, img, mem, 0) == VK_SUCCESS;
}

// A new texture and fence from the proxy (first frame, a resize, a new game).
bool Import() {
    DropImages();
    xb::Box& b = *g_box;
    uint8_t luid[VK_LUID_SIZE];
    memcpy(luid, &b.adapterLuidLow, 4);
    memcpy(luid + 4, &b.adapterLuidHigh, 4);
    if (!MakeDevice(luid)) return false;
    g.width = b.width;
    g.height = b.height;
    g.format = FromDxgi(b.dxgiFormat);
    if (g.format == VK_FORMAT_UNDEFINED) { SetError("DXGI format %u is not handled yet", b.dxgiFormat); return false; }
    VkFormatProperties fp{};
    g.vkGetPhysicalDeviceFormatProperties(g.phys, g.format, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((fp.optimalTilingFeatures & need) != need) { SetError("format %d cannot be blitted", int(g.format)); return false; }
    g.filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR
                                                                                              : VK_FILTER_NEAREST;
    wchar_t texName[xb::kNameChars], fenceName[xb::kNameChars];
    memcpy(texName, b.textureName, sizeof texName);
    memcpy(fenceName, b.fenceName, sizeof fenceName);
    texName[xb::kNameChars - 1] = fenceName[xb::kNameChars - 1] = 0;
    if (!MakeImage(g.shared, g.sharedMem, texName)) {
        SetError("could not import the game's shared texture (%ux%u, format %d)", g.width, g.height, int(g.format));
        return false;
    }
    if (!MakeImage(g.scratch, g.scratchMem, nullptr)) { SetError("could not make the scratch image"); return false; }
    VkSemaphoreTypeCreateInfo st{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &st};
    if (g.vkCreateSemaphore(g.device, &sci, nullptr, &g.fence) != VK_SUCCESS) { SetError("no timeline semaphore"); return false; }
    VkImportSemaphoreWin32HandleInfoKHR is{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    is.semaphore = g.fence;
    is.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    is.name = fenceName;
    const VkResult r = g.vkImportSemaphoreWin32HandleKHR(g.device, &is);
    if (r != VK_SUCCESS) { SetError("could not import the game's shared fence (%d)", int(r)); return false; }
    g.ready = true;
    Log("[dx] imported the game's frame: %ux%u, format %d, %s filter", g.width, g.height, int(g.format),
        g.filter == VK_FILTER_LINEAR ? "linear" : "nearest");
    return true;
}

void Barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
             uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = srcFamily;
    b.dstQueueFamilyIndex = dstFamily;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    g.vkCmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
}

// One frame: the texture holds it once the fence reaches `in`; the result is there at in + 1.
bool Process(uint64_t in) {
    if (g.cbPending) {
        if (g.vkWaitForFences(g.device, 1, &g.done, VK_TRUE, 1000ull * 1000 * 1000) != VK_SUCCESS) {
            SetError("the previous frame's work did not finish in 1 s");
            return false;
        }
        g.cbPending = false;
    }
    g.vkResetFences(g.device, 1, &g.done);
    g.vkResetCommandBuffer(g.cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g.vkBeginCommandBuffer(g.cb, &bi);
    // From D3D12 (the external queue family) in GENERAL, which keeps what the game drew.
    Barrier(g.shared, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
            VK_QUEUE_FAMILY_EXTERNAL, g.family);
    Barrier(g.scratch, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy c{};
    c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.extent = {g.width, g.height, 1};
    g.vkCmdCopyImage(g.cb, g.shared, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.scratch,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    Barrier(g.shared, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    Barrier(g.scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    // The test drawing: the whole frame, a quarter of its size, in the top-left corner.
    VkImageBlit bl{};
    bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.srcOffsets[1] = {int32_t(g.width), int32_t(g.height), 1};
    bl.dstOffsets[0] = {16, 16, 0};
    bl.dstOffsets[1] = {16 + int32_t(g.width / 4), 16 + int32_t(g.height / 4), 1};
    g.vkCmdBlitImage(g.cb, g.scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.shared,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, g.filter);
    // Back to D3D12, in GENERAL again.
    Barrier(g.shared, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
            g.family, VK_QUEUE_FAMILY_EXTERNAL);
    g.vkEndCommandBuffer(g.cb);

    const uint64_t out = in + 1;
    VkTimelineSemaphoreSubmitInfo tl{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tl.waitSemaphoreValueCount = 1;
    tl.pWaitSemaphoreValues = &in;
    tl.signalSemaphoreValueCount = 1;
    tl.pSignalSemaphoreValues = &out;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, &tl};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g.fence;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.fence;
    const VkResult r = g.vkQueueSubmit(g.queue, 1, &si, g.done);
    if (r != VK_SUCCESS) { SetError("vkQueueSubmit failed (%d)", int(r)); return false; }
    g.cbPending = true;
    g_box->doneValue.store(out);
    g_box->framesDone.fetch_add(1);
    return true;
}

DWORD WINAPI BridgeMain(void*) {
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(xb::kBoxBytes), xb::kBoxName);
    if (!map) { Log("[dx] could not make the bridge mailbox (error %lu); DX games stay unprocessed", GetLastError()); return 0; }
    g_box = static_cast<xb::Box*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, xb::kBoxBytes));
    if (!g_box) { Log("[dx] could not map the bridge mailbox"); return 0; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, xb::kFrameEvent);
    g_box->version = xb::kVersion;
    g_box->mode.store(xb::kModeTest);
    g_box->bridgePid.store(GetCurrentProcessId());
    g_box->magic = xb::kMagic;
    Log("[dx] bridge ready for DX12 games (test mode: picture-in-picture)");
    uint32_t gen = 0, frames = 0;
    uint64_t last = 0;
    bool broken = false;
    DWORD lastLog = GetTickCount();
    for (;;) {
        WaitForSingleObject(ev, 100);
        g_box->heartbeat.fetch_add(1);
        const uint32_t want = g_box->gen.load();
        if (want && want != gen) {
            gen = want;
            last = 0;
            broken = false;
            if (Import()) {
                g_box->genAccepted.store(gen);
            } else {
                g_box->genFailed.store(gen);
                DropImages();
            }
        }
        if (!g.ready || broken) continue;
        const uint64_t v = g_box->frameValue.load();
        if (!v || v == last || !(v & 1)) continue;
        last = v;
        if (!Process(v)) {
            broken = true;  // until the proxy sends a new texture
            g_box->genFailed.store(gen);
            continue;
        }
        ++frames;
        if (GetTickCount() - lastLog >= 5000) {
            Log("[dx] %u frames from %s in the last %.1f s", frames, g_box->gameExe,
                (GetTickCount() - lastLog) / 1000.0);
            frames = 0;
            lastLog = GetTickCount();
        }
    }
}

}  // namespace

// Started once by the helper's main (Windows only; under Wine it runs too and simply sees no game).
void StartDxBridge() {
    char v[8] = {};
    if (GetEnvironmentVariableA("DLSSNR_DX_BRIDGE", v, sizeof v) && v[0] == '0') {
        Log("[dx] bridge off (DLSSNR_DX_BRIDGE=0)");
        return;
    }
    if (HANDLE t = CreateThread(nullptr, 0, BridgeMain, nullptr, 0, nullptr)) CloseHandle(t);
}
