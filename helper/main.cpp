// dlssnr_helper.exe — Windows-side DLSSNR (Feature 18) service.
// Owns its own Vulkan device + the nvngx_dlssnr.dll snippet (verified
// standalone_runner sequence), waits on the shared-memory frame queue written
// by VK_LAYER_NV_dlssnr, runs the neural pass, and returns processed frames.
#include "ngx_snippet.h"
#include "guard.h"
#include "logging.h"
#include "../common/shm_protocol.h"
#include "../common/version.h"
#include "mvec_deadzone_spv.h"
#include <vulkan/vulkan_win32.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <algorithm>
#include <vector>

using namespace dlssnr;

static bool TimeEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_TIME");
        return p && p[0] == '1';
    }();
    return v;
}

static int TimeInterval() {
    static const int v = [] {
        const char* p = getenv("DLSSNR_TIME_EVERY");
        return p && *p ? atoi(p) : 30;
    }();
    return v > 0 ? v : 30;
}

static double NowMs() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000.0 / double(freq.QuadPart);
}

// ---------------------------------------------------------------------------
// Stall watch. On 2026-11-23 one frame never finished: the heartbeat froze for 40 s and the log
// said nothing, because a frame that is merely slow logs nothing until it ends. The main loop says
// which request it is working on and ProcessFrame says which step it is in; a second thread reports
// a frame that has been running for more than three seconds, and the main loop reports when it
// ends. Diagnostic only: nothing here changes what a frame does.
// ---------------------------------------------------------------------------
static std::atomic<const char*> gStage{ "" };
static std::atomic<uint32_t> gStageReq{ 0 };      // the request being processed, 0 when idle
static std::atomic<uint64_t> gStageSince{ 0 };    // NowMs() bits when that request started
static std::atomic<uint32_t> gStallReported{ 0 }; // the request the watch has reported, if any

static inline void Stage(const char* what) { gStage.store(what, std::memory_order_relaxed); }

static DWORD WINAPI StallWatch(LPVOID) {
    double lastLog = 0.0;
    for (;;) {
        Sleep(500);
        const uint32_t req = gStageReq.load();
        if (!req) continue;
        const double now = NowMs();
        const double ran = now - BitsDouble(gStageSince.load());
        if (ran < 3000.0) continue;
        if (gStallReported.load() != req || now - lastLog >= 10000.0) {
            Log("[stall] frame %u has run for %.1f s and is still in: %s", req, ran / 1000.0,
                gStage.load(std::memory_order_relaxed));
            gStallReported.store(req);
            lastLog = now;
        }
    }
}

static inline void CpuYield() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    Sleep(0);
#endif
}

// ---------------------------------------------------------------------------
// Shared memory transport (must match layer_linux/src/layer.cpp)
// ---------------------------------------------------------------------------
struct ShmMap {
    HANDLE mapping = nullptr;
    HANDLE file = nullptr;
    void* base = nullptr;
    ShmHeader* hdr = nullptr;
    uint8_t* inPixels = nullptr;
    uint8_t* outPixels = nullptr;
    uint8_t* genPixels = nullptr;  // frame generation's region (v24)
};

static bool ShmOpen(ShmMap& s) {
    // Under Wine, DLSSNR_SHM holds the POSIX path the Linux layer uses; it is reached through the
    // Wine-visible drive (Z:\...). On native Windows the path is already a Windows one
    // (%LOCALAPPDATA%\dlssnr\shm.bin by default) and is used as it is.
    const char* env = getenv("DLSSNR_SHM");
    std::string p = (env && *env) ? env : ShmDefaultPath();
    std::wstring winPath;
    if (!p.empty() && p[0] == '/') {
        winPath = L"Z:";
        for (char c : p) winPath += (c == '/') ? L'\\' : (wchar_t)c;
    } else {
        // getenv hands back the ANSI code page's bytes.
        winPath.resize(p.size());
        winPath.resize(size_t(MultiByteToWideChar(CP_ACP, 0, p.data(), int(p.size()), &winPath[0], int(p.size()))));
    }
    std::wstring dir = winPath;
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        dir.resize(slash);
        if (!dir.empty()) CreateDirectoryW(dir.c_str(), nullptr);
    }
    s.file = CreateFileW(winPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s.file == INVALID_HANDLE_VALUE) { Log("[helper] open %ls failed (%lu)", winPath.c_str(), GetLastError()); return false; }
    LARGE_INTEGER size;
    size.QuadPart = (LONGLONG)ShmTotalBytes();
    SetFilePointerEx(s.file, size, nullptr, FILE_BEGIN);
    SetEndOfFile(s.file);
    s.mapping = CreateFileMappingW(s.file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    if (!s.mapping) { Log("[helper] CreateFileMapping failed"); return false; }
    // Windows hands out views at the 64 KiB allocation granularity, but the API does not promise it
    // and Wine does not guarantee it. The transport import (VK_EXT_external_memory_host) demands a
    // 64 KiB-aligned host pointer, so ask for aligned addresses first and keep only views that
    // actually land aligned; a base that does not simply means the helper keeps its staging copies.
    s.base = nullptr;
    for (uintptr_t hint = 0x200000000000ull; hint < 0x200000000000ull + (8ull << 20); hint += 64ull << 10) {
        void* b = MapViewOfFileEx(s.mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0, (void*)hint);
        if (!b) continue;
        if ((reinterpret_cast<uintptr_t>(b) & ((64ull << 10) - 1)) == 0) { s.base = b; break; }
        UnmapViewOfFile(b);
    }
    if (!s.base) s.base = MapViewOfFile(s.mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!s.base) { Log("[helper] MapViewOfFile failed"); return false; }
    s.hdr = (ShmHeader*)s.base;
    s.inPixels = (uint8_t*)s.base + kHeaderBytes;
    s.outPixels = s.inPixels + kMaxFrame;
    s.genPixels = (uint8_t*)s.base + kGenOffset;
    if (s.hdr->magic.load() != kShmMagic || s.hdr->version.load() != kShmVersion ||
        s.hdr->passes.load() == 0) {
        // Loud, for the same reason the layer says it: a live process on the other side of a version
        // mismatch silently resets this one's header back, and every setting looks dead.
        if (s.hdr->magic.load() == kShmMagic && s.hdr->version.load() != kShmVersion)
            Log("[helper] header is version %u but this helper is v%u -- another process is out of "
                "date, re-initialising it; update the layer, the helper and the GUI together",
                s.hdr->version.load(), kShmVersion);
        ShmInitDefaults(s.hdr);
    }
    if (s.hdr->quit.load()) Log("[helper] clearing stale quit flag");
    s.hdr->quit.store(0);
    // Pick up where the layer is, without claiming a frame this helper never answered. A response
    // that runs ahead of the request is a stale mapping; a response that matches a request the old
    // helper never marked good would tell the layer to compose a frame that was never produced.
    {
        const uint32_t req = s.hdr->seq_req.load();
        const uint32_t resp = s.hdr->seq_resp.load();
        const uint32_t ok = s.hdr->seq_ok.load();
        if (resp > req) s.hdr->seq_resp.store(req);
        else if (req > 0 && resp == req && ok < req) s.hdr->seq_resp.store(req - 1);
        else s.hdr->seq_resp.store(req);
    }
    // Announced before anything slow happens. The first frame at a new size makes the model load a
    // 165 MB library and build a feature -- hundreds of milliseconds at least -- during which this
    // process ticks no heartbeat because it is busy. A layer inferring liveness from heartbeats alone
    // concludes nobody is there at exactly the moment the helper is working hardest, which is how a
    // running helper came to be ignored.
    s.hdr->helperState.store(kHelperStarting);
    s.hdr->fgBuilt.store(0);
    s.hdr->controlSeq.fetch_add(1);
    s.hdr->heartbeat.fetch_add(1);
    Log("[helper] shm attached: %ls", winPath.c_str());
    return true;
}

// ---------------------------------------------------------------------------
// Vulkan context (from standalone_runner/main.cpp, verified)
// ---------------------------------------------------------------------------
static HMODULE g_vkModule = nullptr;
static PFN_vkGetInstanceProcAddr g_gipa = nullptr;

#define VK_FN(name) static PFN_##name name = nullptr;
VK_FN(vkCreateInstance) VK_FN(vkDestroyInstance) VK_FN(vkEnumeratePhysicalDevices)
VK_FN(vkGetPhysicalDeviceProperties) VK_FN(vkGetPhysicalDeviceFormatProperties) VK_FN(vkEnumerateDeviceExtensionProperties)
VK_FN(vkGetPhysicalDeviceQueueFamilyProperties) VK_FN(vkCreateDevice) VK_FN(vkDestroyDevice)
VK_FN(vkGetDeviceQueue) VK_FN(vkCreateCommandPool) VK_FN(vkDestroyCommandPool)
VK_FN(vkAllocateCommandBuffers) VK_FN(vkBeginCommandBuffer) VK_FN(vkEndCommandBuffer) VK_FN(vkResetCommandBuffer)
VK_FN(vkQueueSubmit) VK_FN(vkCreateFence) VK_FN(vkDestroyFence) VK_FN(vkWaitForFences)
VK_FN(vkResetFences) VK_FN(vkCreateImage) VK_FN(vkDestroyImage) VK_FN(vkCreateImageView) VK_FN(vkDestroyImageView)
VK_FN(vkGetImageMemoryRequirements) VK_FN(vkAllocateMemory) VK_FN(vkFreeMemory)
VK_FN(vkMapMemory) VK_FN(vkUnmapMemory) VK_FN(vkBindImageMemory)
VK_FN(vkGetImageSubresourceLayout)
VK_FN(vkCreateBuffer) VK_FN(vkDestroyBuffer) VK_FN(vkGetBufferMemoryRequirements)
VK_FN(vkBindBufferMemory) VK_FN(vkCmdCopyBufferToImage) VK_FN(vkCmdCopyImageToBuffer)
VK_FN(vkGetMemoryHostPointerPropertiesEXT)
VK_FN(vkGetMemoryFdKHR) VK_FN(vkGetMemoryFdPropertiesKHR) VK_FN(vkGetMemoryWin32HandleKHR)
VK_FN(vkCmdCopyImage) VK_FN(vkCmdPipelineBarrier) VK_FN(vkDeviceWaitIdle)
VK_FN(vkGetPhysicalDeviceProperties2) VK_FN(vkGetPhysicalDeviceOpticalFlowImageFormatsNV)
VK_FN(vkCreateOpticalFlowSessionNV) VK_FN(vkDestroyOpticalFlowSessionNV)
VK_FN(vkBindOpticalFlowSessionImageNV) VK_FN(vkCmdOpticalFlowExecuteNV) VK_FN(vkCmdBlitImage)
VK_FN(vkCmdPipelineBarrier2) VK_FN(vkQueueSubmit2) VK_FN(vkCmdWriteTimestamp2)
VK_FN(vkCreateQueryPool) VK_FN(vkDestroyQueryPool) VK_FN(vkCmdResetQueryPool)
VK_FN(vkCmdWriteTimestamp) VK_FN(vkCmdCopyQueryPoolResults)
VK_FN(vkCreateSemaphore) VK_FN(vkDestroySemaphore) VK_FN(vkCmdClearColorImage)
VK_FN(vkCreateShaderModule) VK_FN(vkDestroyShaderModule)
VK_FN(vkCreatePipelineLayout) VK_FN(vkDestroyPipelineLayout)
VK_FN(vkCreateComputePipelines) VK_FN(vkDestroyPipeline)
VK_FN(vkCmdBindPipeline) VK_FN(vkCmdDispatch) VK_FN(vkCmdBindDescriptorSets)
VK_FN(vkCreateDescriptorSetLayout) VK_FN(vkDestroyDescriptorSetLayout)
VK_FN(vkCreateDescriptorPool) VK_FN(vkDestroyDescriptorPool)
VK_FN(vkAllocateDescriptorSets) VK_FN(vkUpdateDescriptorSets)
#undef VK_FN



struct GpuImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspect() const {
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
};

struct VkCtx {
    VkInstance instance = nullptr;
    VkPhysicalDevice physical = nullptr;
    VkDevice device = nullptr;
    VkQueue queue = nullptr;
    uint32_t queueFamily = 0;
    VkQueue opticalQueue = VK_NULL_HANDLE;
    uint32_t opticalQueueFamily = UINT32_MAX;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandPool cmdPoolFlow = VK_NULL_HANDLE;
    VkCommandBuffer cmdScratch = VK_NULL_HANDLE;
    VkCommandBuffer cmdCreate = VK_NULL_HANDLE;
    VkCommandBuffer cmdEval = VK_NULL_HANDLE;
    VkCommandBuffer cmdFlow = VK_NULL_HANDLE;
    VkCommandBuffer cmdFlowPost = VK_NULL_HANDLE;
    // Fence ring: every submit takes the next fence; the CPU only blocks on a
    // fence when its result is genuinely needed (never per-submit).
    static constexpr uint32_t kFenceRing = 8;
    VkFence fences[kFenceRing] = {};
    uint32_t fenceCursor = 0;
    // Graphics -> optical-flow -> graphics handoff for the async NVOF stages.
    VkSemaphore semPrep = VK_NULL_HANDLE;
    VkSemaphore semFlow = VK_NULL_HANDLE;
    VkBuffer uploadStaging = VK_NULL_HANDLE;
    VkBuffer readStaging = VK_NULL_HANDLE;
    VkDeviceMemory uploadMem = VK_NULL_HANDLE;
    VkDeviceMemory readMem = VK_NULL_HANDLE;
    void* uploadMap = nullptr;
    void* readMap = nullptr;
    size_t stagingSize = 0;
    bool opticalFlow = false;
    bool sync2 = false;
    // Phase 5: the dma-buf exchange. This process owns both images that cross the boundary -- the
    // proxy it reads and the answer it writes -- and exports each as a dma-buf whose fd number it
    // names in the shared header. The layer takes its own reference through pidfd_getfd.
    // The export fds stay open for as long as the images do; the layer's open is a fresh one.
    bool dmaBuf = false;
    bool gpuChosen = false;  // DLSSNR_GPU picked one card out of several
    uint32_t linuxPid = 0;
    GpuImage proxyIn{};
    int proxyExportFd = -1;
    uint32_t proxyGen = 0, proxyW = 0, proxyH = 0, proxySeq = 0;
    GpuImage answerOut{};
    int answerExportFd = -1;
    uint32_t answerGen = 0, answerSeq = 0;
    // Frame generation, stage 2: the generated frame goes back the same way as the answer.
    GpuImage genOut{};
    int genExportFd = -1;
    uint32_t genGen = 0, genSeq = 0;
    VkQueryPool flowQuery = nullptr;
    VkBuffer queryStaging = nullptr;
    VkDeviceMemory queryMem = nullptr;
    void* queryMap = nullptr;
    bool flowQueryAvailable = false;
    float timestampPeriod = 1.0f;
    uint32_t flowTimestampBits = 0;
    // Persistent MVec post pass (pipeline itself is per-size). The deadzone shader comes in two
    // compile-time variants -- one per flow format -- because a spec-constant branch on this driver
    // mispredicted and wrote NaN into MVec; the pipeline picks the module that matches the session.
    bool mvComputeSupported = false;
    VkShaderModule mvShaderFixed5 = nullptr;
    VkShaderModule mvShaderFloat = nullptr;
    VkDescriptorSetLayout mvDescLayout = nullptr;
    VkPipelineLayout mvPipeLayout = nullptr;
    // Transport: the shared-memory pixel regions imported as buffers via
    // VK_EXT_external_memory_host. When the driver accepts the import, the proxy upload and the
    // answer readback are GPU copies into and out of the mapping itself -- no staging, no memcpy.
    VkBuffer transportIn = VK_NULL_HANDLE;
    VkBuffer transportOut = VK_NULL_HANDLE;
    VkDeviceMemory transportInMem = VK_NULL_HANDLE;
    VkDeviceMemory transportOutMem = VK_NULL_HANDLE;
    void* transportInPtr = nullptr;
    void* transportOutPtr = nullptr;
    size_t transportBytes = 0;
};

static uint32_t FindMemoryType(VkCtx& c, uint32_t bits, VkMemoryPropertyFlags want);
static void DestroyImage2D(VkCtx& c, GpuImage& img);
static uint32_t FindHostMemoryType(VkCtx& c, uint32_t bits, bool preferCached);
static bool CreateStaging(VkCtx& c, size_t bytes);
static float HalfToFloat(uint16_t h);

static bool HasDeviceExt(VkPhysicalDevice phys, const char* name) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> props(count);
    vkEnumerateDeviceExtensionProperties(phys, nullptr, &count, props.data());
    for (auto& p : props) if (!std::strcmp(p.extensionName, name)) return true;
    return false;
}

// DLSSNR_GPU: an index into the usable cards, or part of a card's name. Returns -1 for no match.
static int MatchGpu(const std::vector<std::string>& names, const char* want) {
    auto lower = [](std::string s) {
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        return s;
    };
    char* end = nullptr;
    const unsigned long index = strtoul(want, &end, 10);
    // A short whole number is an index; "5060" is not, and falls through to the name match.
    if (end != want && !*end && strlen(want) < 3) return index < names.size() ? (int)index : -1;
    for (size_t i = 0; i < names.size(); ++i)
        if (lower(names[i]).find(lower(want)) != std::string::npos) return (int)i;
    return -1;
}

static bool CreateContext(VkCtx& c) {
    g_vkModule = LoadLibraryA("vulkan-1.dll");
    if (!g_vkModule) { Log("[helper] no vulkan-1.dll"); return false; }
    g_gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(g_vkModule, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)g_gipa(nullptr, "vkCreateInstance");

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "dlssnr_helper";
    app.apiVersion = VK_API_VERSION_1_3;
    const char* instExts[] = { "VK_KHR_get_physical_device_properties2", "VK_EXT_debug_utils" };
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
    if (vkCreateInstance(&ici, nullptr, &c.instance) != VK_SUCCESS) {
        // debug_utils unavailable: retry without it
        ici.enabledExtensionCount = 1;
        if (vkCreateInstance(&ici, nullptr, &c.instance) != VK_SUCCESS) { Log("[helper] vkCreateInstance failed"); return false; }
    }

#define LOAD(name) name = (PFN_##name)g_gipa(c.instance, #name);
    LOAD(vkDestroyInstance) LOAD(vkEnumeratePhysicalDevices) LOAD(vkGetPhysicalDeviceProperties)
    LOAD(vkGetPhysicalDeviceFormatProperties)
    LOAD(vkEnumerateDeviceExtensionProperties) LOAD(vkGetPhysicalDeviceQueueFamilyProperties)
    LOAD(vkCreateDevice) LOAD(vkDestroyDevice) LOAD(vkGetDeviceQueue) LOAD(vkCreateCommandPool)
    LOAD(vkDestroyCommandPool) LOAD(vkAllocateCommandBuffers) LOAD(vkBeginCommandBuffer)
    LOAD(vkEndCommandBuffer) LOAD(vkResetCommandBuffer) LOAD(vkQueueSubmit) LOAD(vkCreateFence) LOAD(vkDestroyFence)
    LOAD(vkWaitForFences) LOAD(vkResetFences) LOAD(vkCreateImage) LOAD(vkDestroyImage)
    LOAD(vkCreateImageView) LOAD(vkDestroyImageView) LOAD(vkGetImageMemoryRequirements)
    LOAD(vkAllocateMemory) LOAD(vkFreeMemory) LOAD(vkMapMemory) LOAD(vkUnmapMemory)
    LOAD(vkBindImageMemory) LOAD(vkGetImageSubresourceLayout) LOAD(vkCreateBuffer) LOAD(vkDestroyBuffer)
    LOAD(vkGetBufferMemoryRequirements) LOAD(vkBindBufferMemory) LOAD(vkCmdCopyBufferToImage)
    LOAD(vkCmdCopyImageToBuffer) LOAD(vkCmdCopyImage) LOAD(vkCmdPipelineBarrier) LOAD(vkDeviceWaitIdle)
    LOAD(vkGetMemoryHostPointerPropertiesEXT) LOAD(vkGetMemoryFdKHR) LOAD(vkGetMemoryFdPropertiesKHR) LOAD(vkGetMemoryWin32HandleKHR)
    LOAD(vkGetPhysicalDeviceProperties2) LOAD(vkGetPhysicalDeviceOpticalFlowImageFormatsNV)
    LOAD(vkCreateOpticalFlowSessionNV) LOAD(vkDestroyOpticalFlowSessionNV)
    LOAD(vkBindOpticalFlowSessionImageNV) LOAD(vkCmdOpticalFlowExecuteNV) LOAD(vkCmdBlitImage)
    LOAD(vkCmdPipelineBarrier2) LOAD(vkQueueSubmit2) LOAD(vkCmdWriteTimestamp2)
    LOAD(vkCreateQueryPool) LOAD(vkDestroyQueryPool) LOAD(vkCmdResetQueryPool)
    LOAD(vkCmdWriteTimestamp) LOAD(vkCmdCopyQueryPoolResults)
    LOAD(vkCreateSemaphore) LOAD(vkDestroySemaphore) LOAD(vkCmdClearColorImage)
    LOAD(vkCreateShaderModule) LOAD(vkDestroyShaderModule)
    LOAD(vkCreatePipelineLayout) LOAD(vkDestroyPipelineLayout)
    LOAD(vkCreateComputePipelines) LOAD(vkDestroyPipeline)
    LOAD(vkCmdBindPipeline) LOAD(vkCmdDispatch) LOAD(vkCmdBindDescriptorSets)
    LOAD(vkCreateDescriptorSetLayout) LOAD(vkDestroyDescriptorSetLayout)
    LOAD(vkCreateDescriptorPool) LOAD(vkDestroyDescriptorPool)
    LOAD(vkAllocateDescriptorSets) LOAD(vkUpdateDescriptorSets)
#undef LOAD

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(c.instance, &devCount, nullptr);
    std::vector<VkPhysicalDevice> phys(devCount);
    vkEnumeratePhysicalDevices(c.instance, &devCount, phys.data());
    std::vector<VkPhysicalDevice> usable;
    std::vector<std::string> names;
    for (auto p : phys) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(p, &props);
        if (props.vendorID != 0x10DE) continue;
        if (!HasDeviceExt(p, "VK_NVX_binary_import") || !HasDeviceExt(p, "VK_NVX_image_view_handle")) continue;
        Log("[helper] gpu %u: %s", (unsigned)usable.size(), props.deviceName);
        usable.push_back(p);
        names.push_back(props.deviceName);
    }
    if (!usable.empty()) {
        int pick = 0;
        const char* want = getenv("DLSSNR_GPU");
        if (want && *want) {
            const int match = MatchGpu(names, want);
            if (match < 0) {
                Log("[helper] DLSSNR_GPU=%s matches no usable card; using gpu 0", want);
            } else {
                pick = match;
                c.gpuChosen = usable.size() > 1;
            }
        }
        c.physical = usable[pick];
        Log("[helper] device: %s (gpu %d)", names[pick].c_str(), pick);
    }
    if (!c.physical) { Log("[helper] no NVIDIA device with NVX exts"); return false; }
    c.opticalFlow = HasDeviceExt(c.physical, VK_NV_OPTICAL_FLOW_EXTENSION_NAME);

    uint32_t famCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.physical, &famCount, nullptr);
    std::vector<VkQueueFamilyProperties> fams(famCount);
    vkGetPhysicalDeviceQueueFamilyProperties(c.physical, &famCount, fams.data());
    bool haveQueue = false;
    for (uint32_t i = 0; i < famCount; ++i) {
        if ((fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            c.queueFamily = i; haveQueue = true;
            if (fams[i].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) break;
        }
    }
    if (!haveQueue) { Log("[helper] no graphics+compute queue"); return false; }
    for (uint32_t i = 0; i < famCount; ++i) {
        if (fams[i].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) {
            c.opticalQueueFamily = i;
            break;
        }
    }
    if (c.opticalQueueFamily == UINT32_MAX) {
        Log("[helper] no optical-flow queue family");
        c.opticalFlow = false;
    }
    Log("[helper] queue family=%u flags=%#x optical=%u",
        c.queueFamily, fams[c.queueFamily].queueFlags, c.opticalQueueFamily);

    float prio = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> qcis;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = c.queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    qcis.push_back(qci);
    if (c.opticalFlow && c.opticalQueueFamily != UINT32_MAX && c.opticalQueueFamily != c.queueFamily) {
        VkDeviceQueueCreateInfo qciFlow{};
        qciFlow.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qciFlow.queueFamilyIndex = c.opticalQueueFamily;
        qciFlow.queueCount = 1;
        qciFlow.pQueuePriorities = &prio;
        qcis.push_back(qciFlow);
    }
    std::vector<const char*> enabled;
    for (const char* e : { "VK_NVX_binary_import", "VK_NVX_image_view_handle",
                           "VK_KHR_maintenance1", "VK_KHR_maintenance2", "VK_KHR_maintenance3",
                           "VK_KHR_maintenance4", "VK_KHR_buffer_device_address", "VK_KHR_push_descriptor",
                           "VK_KHR_synchronization2", VK_NV_OPTICAL_FLOW_EXTENSION_NAME,
                           VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
                           VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                           VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                           VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME })
        if (HasDeviceExt(c.physical, e)) enabled.push_back(e);
    c.sync2 = HasDeviceExt(c.physical, "VK_KHR_synchronization2");
    VkPhysicalDeviceOpticalFlowFeaturesNV flowFeatures{};
    flowFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV;
    flowFeatures.opticalFlow = VK_TRUE;
    VkPhysicalDeviceSynchronization2Features sync2Features{};
    sync2Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    sync2Features.synchronization2 = VK_TRUE;
    if (c.opticalFlow && c.sync2) flowFeatures.pNext = &sync2Features;
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    if (c.opticalFlow) dci.pNext = &flowFeatures;
    else if (c.sync2) dci.pNext = &sync2Features;
    dci.queueCreateInfoCount = (uint32_t)qcis.size();
    dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = (uint32_t)enabled.size();
    dci.ppEnabledExtensionNames = enabled.data();
    if (vkCreateDevice(c.physical, &dci, nullptr, &c.device) != VK_SUCCESS) { Log("[helper] vkCreateDevice failed"); return false; }
    vkGetDeviceQueue(c.device, c.queueFamily, 0, &c.queue);
    if (c.opticalFlow && c.opticalQueueFamily != UINT32_MAX)
        vkGetDeviceQueue(c.device, c.opticalQueueFamily, 0, &c.opticalQueue);

    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(c.physical, &props);
        c.timestampPeriod = props.limits.timestampPeriod > 0.0f ? props.limits.timestampPeriod : 1.0f;
        const uint32_t queryFamily = (c.opticalFlow && c.opticalQueueFamily != UINT32_MAX)
            ? c.opticalQueueFamily : c.queueFamily;
        if (queryFamily < famCount) c.flowTimestampBits = fams[queryFamily].timestampValidBits;
    }

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = c.queueFamily;
    if (vkCreateCommandPool(c.device, &cpci, nullptr, &c.cmdPool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = c.cmdPool;
    cbai.commandBufferCount = 4;
    VkCommandBuffer bufs[4];
    if (vkAllocateCommandBuffers(c.device, &cbai, bufs) != VK_SUCCESS) return false;
    c.cmdScratch = bufs[0]; c.cmdCreate = bufs[1]; c.cmdEval = bufs[2]; c.cmdFlowPost = bufs[3];

    if (c.opticalFlow && c.opticalQueueFamily != UINT32_MAX) {
        VkCommandPoolCreateInfo fpci{};
        fpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        fpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        fpci.queueFamilyIndex = c.opticalQueueFamily;
        if (vkCreateCommandPool(c.device, &fpci, nullptr, &c.cmdPoolFlow) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo fcbai{};
        fcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        fcbai.commandPool = c.cmdPoolFlow;
        fcbai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(c.device, &fcbai, &c.cmdFlow) != VK_SUCCESS) return false;
    }

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (uint32_t i = 0; i < VkCtx::kFenceRing; ++i) {
        if (vkCreateFence(c.device, &fci, nullptr, &c.fences[i]) != VK_SUCCESS) return false;
    }
    if (c.opticalFlow && c.opticalQueue && vkCreateSemaphore) {
        VkSemaphoreCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkCreateSemaphore(c.device, &sci, nullptr, &c.semPrep) != VK_SUCCESS ||
            vkCreateSemaphore(c.device, &sci, nullptr, &c.semFlow) != VK_SUCCESS) {
            Log("[helper] semaphore creation failed, NVOF stays synchronous");
            if (c.semPrep) { vkDestroySemaphore(c.device, c.semPrep, nullptr); c.semPrep = nullptr; }
            if (c.semFlow) { vkDestroySemaphore(c.device, c.semFlow, nullptr); c.semFlow = nullptr; }
        }
    }

    // GPU MVec deadzone pass needs storage access on both flow and MVec formats.
    if (vkGetPhysicalDeviceFormatProperties && vkCreateShaderModule && vkCreateComputePipelines &&
        vkCmdDispatch && vkCreateDescriptorSetLayout && vkCreateDescriptorPool &&
        vkAllocateDescriptorSets && vkUpdateDescriptorSets && kMVecDeadzoneSpvFixed5Len) {
        VkFormatProperties u16{};
        VkFormatProperties f16{};
        vkGetPhysicalDeviceFormatProperties(c.physical, VK_FORMAT_R16G16_UINT, &u16);
        vkGetPhysicalDeviceFormatProperties(c.physical, VK_FORMAT_R16G16_SFLOAT, &f16);
        c.mvComputeSupported =
            (u16.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
            (f16.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    }
    Log("[helper] mvec gpu compute supported=%d", int(c.mvComputeSupported));

    if (c.opticalFlow && c.flowTimestampBits && vkCreateQueryPool && vkCmdResetQueryPool &&
        vkCmdCopyQueryPoolResults && (vkCmdWriteTimestamp2 || vkCmdWriteTimestamp)) {
        VkQueryPoolCreateInfo qpi{};
        qpi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpi.queryCount = 2;
        if (vkCreateQueryPool(c.device, &qpi, nullptr, &c.flowQuery) == VK_SUCCESS) {
            VkBufferCreateInfo bci{};
            bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bci.size = 16;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (vkCreateBuffer(c.device, &bci, nullptr, &c.queryStaging) == VK_SUCCESS) {
                VkMemoryRequirements req{};
                vkGetBufferMemoryRequirements(c.device, c.queryStaging, &req);
                VkMemoryAllocateInfo mai{};
                mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                mai.allocationSize = req.size;
                mai.memoryTypeIndex = FindHostMemoryType(c, req.memoryTypeBits, true);
                if (mai.memoryTypeIndex != UINT32_MAX &&
                    vkAllocateMemory(c.device, &mai, nullptr, &c.queryMem) == VK_SUCCESS &&
                    vkBindBufferMemory(c.device, c.queryStaging, c.queryMem, 0) == VK_SUCCESS &&
                    vkMapMemory(c.device, c.queryMem, 0, VK_WHOLE_SIZE, 0, &c.queryMap) == VK_SUCCESS) {
                    c.flowQueryAvailable = true;
                } else {
                    if (c.queryMem) vkFreeMemory(c.device, c.queryMem, nullptr);
                    if (c.queryStaging) vkDestroyBuffer(c.device, c.queryStaging, nullptr);
                    if (c.flowQuery) vkDestroyQueryPool(c.device, c.flowQuery, nullptr);
                    c.queryMem = nullptr; c.queryStaging = nullptr; c.flowQuery = nullptr; c.queryMap = nullptr;
                }
            } else if (c.flowQuery) {
                vkDestroyQueryPool(c.device, c.flowQuery, nullptr);
                c.flowQuery = nullptr;
            }
        }
    }
    Log("[helper] flow timestamp query=%d bits=%u period=%.3f",
        int(c.flowQueryAvailable), c.flowTimestampBits, c.timestampPeriod);

    // Staging is allocated on the first frame, at that frame's size, rather than at the largest frame
    // the protocol can carry. Every path that needs it grows it on demand already. Reserving the
    // maximum up front cost two host-visible buffers of kMaxFrame each -- which, once the protocol
    // grew to cover a supersampled 4K model raster, is a quarter of a gigabyte of pinned memory for a
    // game that may present at 1080p.
    return true;
}

static uint32_t FindMemoryType(VkCtx& c, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    PFN_vkGetPhysicalDeviceMemoryProperties getMP =
        (PFN_vkGetPhysicalDeviceMemoryProperties)g_gipa(c.instance, "vkGetPhysicalDeviceMemoryProperties");
    getMP(c.physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static uint32_t FindHostMemoryType(VkCtx& c, uint32_t bits, bool preferCached) {
    VkPhysicalDeviceMemoryProperties mp{};
    PFN_vkGetPhysicalDeviceMemoryProperties getMP =
        (PFN_vkGetPhysicalDeviceMemoryProperties)g_gipa(c.instance, "vkGetPhysicalDeviceMemoryProperties");
    getMP(c.physical, &mp);
    const VkMemoryPropertyFlags required =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int best = -1, bestScore = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & required) != required) continue;
        int score = 0;
        if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) score += preferCached ? 100 : 20;
        if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) score += 10;
        if (f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) score -= 50;
        if (score > bestScore) { bestScore = score; best = (int)i; }
    }
    return best >= 0 ? (uint32_t)best : UINT32_MAX;
}

static bool CreateStaging(VkCtx& c, size_t bytes) {
    if (bytes <= c.stagingSize && c.uploadMap && c.readMap) return true;
    if (c.device) vkDeviceWaitIdle(c.device);
    auto destroy = [&]() {
        if (c.uploadStaging) vkDestroyBuffer(c.device, c.uploadStaging, nullptr);
        if (c.readStaging) vkDestroyBuffer(c.device, c.readStaging, nullptr);
        if (c.uploadMem) vkFreeMemory(c.device, c.uploadMem, nullptr);
        if (c.readMem) vkFreeMemory(c.device, c.readMem, nullptr);
        c.uploadStaging = c.readStaging = nullptr;
        c.uploadMem = c.readMem = nullptr;
        c.uploadMap = c.readMap = nullptr;
        c.stagingSize = 0;
    };
    destroy();

    auto make = [&](VkBuffer& buf, VkDeviceMemory& mem, void** map) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(c.device, &bci, nullptr, &buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(c.device, buf, &req);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = FindHostMemoryType(c, req.memoryTypeBits, true);
        if (mai.memoryTypeIndex == UINT32_MAX) {
            destroy();
            return false;
        }
        if (vkAllocateMemory(c.device, &mai, nullptr, &mem) != VK_SUCCESS ||
            vkBindBufferMemory(c.device, buf, mem, 0) != VK_SUCCESS ||
            vkMapMemory(c.device, mem, 0, VK_WHOLE_SIZE, 0, map) != VK_SUCCESS) {
            destroy();
            return false;
        }
        return true;
    };

    if (!make(c.uploadStaging, c.uploadMem, &c.uploadMap) ||
        !make(c.readStaging, c.readMem, &c.readMap)) {
        destroy();
        return false;
    }
    c.stagingSize = bytes;
    return true;
}

// Import one shared-memory region as a buffer (VK_EXT_external_memory_host). The driver names the
// memory type that may back the pointer, so the type is taken from that intersection rather than
// scored on property flags like ordinary host-visible memory.
static bool ImportTransportOne(VkCtx& c, void* ptr, size_t bytes, VkBufferUsageFlags usage,
                               VkBuffer& buf, VkDeviceMemory& mem) {
    VkMemoryHostPointerPropertiesEXT props{};
    props.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
    if (vkGetMemoryHostPointerPropertiesEXT(c.device,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &props) != VK_SUCCESS)
        return false;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkExternalMemoryBufferCreateInfo ext{};
    ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    bci.pNext = &ext;
    if (vkCreateBuffer(c.device, &bci, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(c.device, buf, &req);
    const uint32_t typeBits = req.memoryTypeBits & props.memoryTypeBits;
    if (!typeBits) { vkDestroyBuffer(c.device, buf, nullptr); buf = VK_NULL_HANDLE; return false; }
    uint32_t type = 0;
    while (!(typeBits & (1u << type))) ++type;
    VkImportMemoryHostPointerInfoEXT hpi{};
    hpi.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
    hpi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    hpi.pHostPointer = ptr;
    // The allocation size must be a multiple of the driver's import alignment (64 KiB on NVIDIA);
    // kMaxFrame already is, but the rounding keeps this correct for any region size.
    VkDeviceSize align = 65536;
    if (vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostProps{};
        hostProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &hostProps;
        vkGetPhysicalDeviceProperties2(c.physical, &p2);
        if (hostProps.minImportedHostPointerAlignment) align = hostProps.minImportedHostPointerAlignment;
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &hpi;
    mai.allocationSize = (req.size + align - 1) & ~(align - 1);
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory(c.device, &mai, nullptr, &mem) != VK_SUCCESS ||
        vkBindBufferMemory(c.device, buf, mem, 0) != VK_SUCCESS) {
        vkDestroyBuffer(c.device, buf, nullptr);
        buf = VK_NULL_HANDLE;
        mem = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

// Make the two pixel regions the GPU's own buffers. When this succeeds the proxy upload and the
// answer readback are device-side copies into and out of the file's pages -- no staging buffer and
// no host memcpy in the frame. When it fails (no extension, misaligned view, driver refuses) the
// staging paths below carry on exactly as before.
static bool ImportTransport(VkCtx& c, void* in, void* out, size_t bytes) {
    if (c.transportIn && c.transportInPtr == in && c.transportOutPtr == out && c.transportBytes == bytes)
        return true;
    if (c.transportIn) vkDestroyBuffer(c.device, c.transportIn, nullptr);
    if (c.transportOut) vkDestroyBuffer(c.device, c.transportOut, nullptr);
    if (c.transportInMem) vkFreeMemory(c.device, c.transportInMem, nullptr);
    if (c.transportOutMem) vkFreeMemory(c.device, c.transportOutMem, nullptr);
    c.transportIn = c.transportOut = VK_NULL_HANDLE;
    c.transportInMem = c.transportOutMem = VK_NULL_HANDLE;
    c.transportInPtr = c.transportOutPtr = nullptr;
    c.transportBytes = 0;
    if (!vkGetMemoryHostPointerPropertiesEXT || !in || !out || !bytes) return false;

    VkDeviceSize align = 0;
    if (vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostProps{};
        hostProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &hostProps;
        vkGetPhysicalDeviceProperties2(c.physical, &props2);
        align = hostProps.minImportedHostPointerAlignment;
    }
    if (!align) align = 1;
    if ((reinterpret_cast<uintptr_t>(in) | reinterpret_cast<uintptr_t>(out)) % align) {
        Log("[helper] view is not %llu-byte aligned; keeping staging transport",
            (unsigned long long)align);
        return false;
    }
    if (!ImportTransportOne(c, in, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            c.transportIn, c.transportInMem))
        return false;
    if (!ImportTransportOne(c, out, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            c.transportOut, c.transportOutMem)) {
        vkDestroyBuffer(c.device, c.transportIn, nullptr);
        vkFreeMemory(c.device, c.transportInMem, nullptr);
        c.transportIn = VK_NULL_HANDLE;
        c.transportInMem = VK_NULL_HANDLE;
        return false;
    }
    c.transportInPtr = in;
    c.transportOutPtr = out;
    c.transportBytes = bytes;
    Log("[helper] transport imported: the shared-memory regions are the GPU's buffers");
    return true;
}

// ---------------------------------------------------------------------------
// Phase 5: dma-buf transport
// ---------------------------------------------------------------------------
// The proxy arrives as a file descriptor over the socket and becomes an image of this device over
// the proxy it reads and the answer it writes. Both are optional -- without the channel, the
// extension, or a successful export, the shared-memory transport above carries the frame. The
// images are CONCURRENT and cross the boundary through FOREIGN_EXT: the layer acquires the proxy
// from FOREIGN before its first write and releases it back before this process reads it, and the
// answer is released to FOREIGN before the answer number moves.

// Native Windows (WINDOWS_PORT.md stage 2): the same exchange with NT handles to opaque driver memory
// instead of dma-bufs. The handle value rides in the same int and the same header fields; the layer
// duplicates it into the game with OpenProcess + DuplicateHandle where Linux uses pidfd_getfd.
static bool Win32Exchange() { return !dlssnr::IsWine(); }

static VkExternalMemoryHandleTypeFlagBits XferHandleType() {
    return Win32Exchange() ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
                           : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
}

// The other process's driver: an external queue family on Windows, FOREIGN_EXT for a dma-buf.
static uint32_t XferQueueFamily() {
    return Win32Exchange() ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_FOREIGN_EXT;
}

static void CloseExport(int& fd) {
    if (fd < 0) return;
    if (Win32Exchange()) CloseHandle(reinterpret_cast<HANDLE>(static_cast<intptr_t>(fd)));
    else close(fd);
    fd = -1;
}

// The first export sequence of this helper run. Every run used to start at 1, so a helper started
// after another found "seq 1" already in the header, skipped restating its pid and handles, and the
// layer kept trying the old helper's (Windows error 87: no such process). Starting from a number
// unique to the run makes a stale header never match.
static uint32_t NextExportSeq(uint32_t seq) {
    if (seq != 0) return seq + 1 ? seq + 1 : 1;
    static const uint32_t base = [] {
#ifdef _WIN32
        const uint32_t pid = uint32_t(GetCurrentProcessId());
#else
        const uint32_t pid = uint32_t(getpid());
#endif
        const uint32_t t = uint32_t(std::chrono::steady_clock::now().time_since_epoch().count());
        const uint32_t b = (pid << 16) ^ t;
        return b ? b : 1u;
    }();
    return base;
}

// Build an RGBA8 image in memory that can leave this process as a dma-buf, and hand out the fd.
// The fd stays open here: the layer opens its own reference through /proc, and the number must
// stay meaningful until the image is rebuilt.
static bool CreateExportable(VkCtx& c, GpuImage& img, int& exportFd, uint32_t w, uint32_t h,
                             VkFormat fmt, const char* what) {
    if (img.image && img.width == w && img.height == h && img.format == fmt && exportFd >= 0)
        return true;
    DestroyImage2D(c, img);
    CloseExport(exportFd);
    const bool win32 = Win32Exchange();
    if ((win32 ? !vkGetMemoryWin32HandleKHR : !vkGetMemoryFdKHR) || !w || !h) {
        Log("[fd] %s: no export entry point or empty size", what);
        return false;
    }

    VkExternalMemoryImageCreateInfo ext{};
    ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext.handleTypes = XferHandleType();
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = { w, h, 1 };
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT;
    // Windows: EXCLUSIVE, as the layer creates its side; opaque memory is only promised to import into
    // an image made the same way. (CONCURRENT without a family list is what the dma-buf path has
    // always used, and is left alone there.)
    ci.sharingMode = win32 ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(c.device, &ci, nullptr, &img.image) != VK_SUCCESS) {
        Log("[fd] %s: vkCreateImage failed (%ux%u format %d)", what, w, h, int(fmt));
        return false;
    }
    img.format = fmt;
    img.width = w;
    img.height = h;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(c.device, img.image, &req);
    uint32_t type = FindMemoryType(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) { DestroyImage2D(c, img); return false; }
    VkExportMemoryAllocateInfo exp{};
    exp.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exp.handleTypes = XferHandleType();
    // Windows: one allocation per image, which the layer's import matches.
    VkMemoryDedicatedAllocateInfo ded{};
    ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    ded.image = img.image;
    if (win32) exp.pNext = &ded;
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &exp;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory(c.device, &mai, nullptr, &img.memory) != VK_SUCCESS ||
        vkBindImageMemory(c.device, img.image, img.memory, 0) != VK_SUCCESS) {
        Log("[fd] %s: exportable memory could not be allocated or bound", what);
        DestroyImage2D(c, img);
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(c.device, &vi, nullptr, &img.view) != VK_SUCCESS) {
        DestroyImage2D(c, img);
        return false;
    }
    if (win32) {
        VkMemoryGetWin32HandleInfoKHR ghi{};
        ghi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
        ghi.memory = img.memory;
        ghi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE handle = nullptr;
        if (vkGetMemoryWin32HandleKHR(c.device, &ghi, &handle) != VK_SUCCESS || !handle) {
            DestroyImage2D(c, img);
            exportFd = -1;
            return false;
        }
        exportFd = static_cast<int>(reinterpret_cast<intptr_t>(handle));
    } else {
        VkMemoryGetFdInfoKHR gfi{};
        gfi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        gfi.memory = img.memory;
        gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        if (vkGetMemoryFdKHR(c.device, &gfi, &exportFd) != VK_SUCCESS) {
            DestroyImage2D(c, img);
            exportFd = -1;
            return false;
        }
    }
    Log("[fd] %s exportable %ux%u fd=%d", what, w, h, exportFd);
    return true;
}

// Keep the proxy image at the current raster and publish its descriptor. The layer writes this
// image; this process reads it. Returns true when the image exists at this size.
static bool EnsureProxyOut(VkCtx& c, ShmHeader* hdr, uint32_t w, uint32_t h, VkFormat fmt) {
    const bool sizeChanged = c.proxyIn.image &&
                             (c.proxyIn.width != w || c.proxyIn.height != h || c.proxyIn.format != fmt);
    if (!CreateExportable(c, c.proxyIn, c.proxyExportFd, w, h, fmt, "proxy")) {
        c.proxyW = c.proxyH = 0;
        return false;
    }
    c.proxyW = w;
    c.proxyH = h;
    if (sizeChanged || c.proxySeq == 0) {
        ++c.proxyGen;
        c.proxySeq = NextExportSeq(c.proxySeq);
    }
    // Restate the descriptor whenever the header does not carry this sequence -- first frame,
    // rebuild, or a header re-initialised by another process under us.
    if (hdr->proxyExportSeq.load() != c.proxySeq || hdr->proxyPid.load() != c.linuxPid) {
        hdr->proxyPid.store(c.linuxPid);
        hdr->proxyFd.store(uint32_t(c.proxyExportFd));
        hdr->proxyGen.store(c.proxyGen);
        std::atomic_thread_fence(std::memory_order_release);
        hdr->proxyExportSeq.store(c.proxySeq);
    }
    return true;
}

static bool EnsureAnswerOut(VkCtx& c, ShmHeader* hdr, uint32_t w, uint32_t h, VkFormat fmt) {
    const bool sizeChanged = c.answerOut.image &&
                             (c.answerOut.width != w || c.answerOut.height != h || c.answerOut.format != fmt);
    if (!CreateExportable(c, c.answerOut, c.answerExportFd, w, h, fmt, "answer")) {
        if (c.answerOut.image == VK_NULL_HANDLE && hdr->answerExportSeq.load()) {
            ++c.answerGen;
            hdr->answerExportSeq.store(0);  // withdrawn: the layer must not open a stale number
        }
        return false;
    }
    if (sizeChanged || c.answerSeq == 0) {
        ++c.answerGen;
        c.answerSeq = NextExportSeq(c.answerSeq);
    }
    if (hdr->answerExportSeq.load() != c.answerSeq || hdr->answerPid.load() != c.linuxPid) {
        hdr->answerPid.store(c.linuxPid);
        hdr->answerFd.store(uint32_t(c.answerExportFd));
        hdr->answerGen.store(c.answerGen);
        std::atomic_thread_fence(std::memory_order_release);
        hdr->answerExportSeq.store(c.answerSeq);
    }
    return true;
}

// The generated frame's crossing image, kept and published exactly like the answer's.
static bool EnsureGenOut(VkCtx& c, ShmHeader* hdr, uint32_t w, uint32_t h, VkFormat fmt) {
    const bool sizeChanged = c.genOut.image &&
                             (c.genOut.width != w || c.genOut.height != h || c.genOut.format != fmt);
    if (!CreateExportable(c, c.genOut, c.genExportFd, w, h, fmt, "generated")) {
        if (c.genOut.image == VK_NULL_HANDLE && hdr->genExportSeq.load()) {
            ++c.genGen;
            hdr->genExportSeq.store(0);
        }
        return false;
    }
    if (sizeChanged || c.genSeq == 0) {
        ++c.genGen;
        c.genSeq = NextExportSeq(c.genSeq);
    }
    if (hdr->genExportSeq.load() != c.genSeq || hdr->genPid.load() != c.linuxPid) {
        hdr->genPid.store(c.linuxPid);
        hdr->genFd.store(uint32_t(c.genExportFd));
        hdr->genGen.store(c.genGen);
        std::atomic_thread_fence(std::memory_order_release);
        hdr->genExportSeq.store(c.genSeq);
    }
    return true;
}

// The buffer a colorIn upload should read from: the imported mapping when there is one, the
// staging copy otherwise. Callers that upload something other than the proxy pass uploadStaging
// explicitly.
static VkBuffer UploadSource(VkCtx& c) {
    return c.transportIn ? c.transportIn : c.uploadStaging;
}

static bool CreateImage2DUsage(VkCtx& c, VkFormat fmt, uint32_t w, uint32_t h,
                               VkImageUsageFlags usage, GpuImage& out) {
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = { w, h, 1 };
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    const uint32_t queueFamilies[] = { c.queueFamily, c.opticalQueueFamily };
    const bool crossQueue = c.opticalFlow && c.opticalQueueFamily != UINT32_MAX &&
                            c.opticalQueueFamily != c.queueFamily;
    ci.sharingMode = crossQueue ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    ci.queueFamilyIndexCount = crossQueue ? 2u : 0u;
    ci.pQueueFamilyIndices = crossQueue ? queueFamilies : nullptr;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(c.device, &ci, nullptr, &out.image) != VK_SUCCESS) return false;
    out.format = fmt; out.width = w; out.height = h; out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(c.device, out.image, &req);
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = FindMemoryType(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX) { DestroyImage2D(c, out); return false; }
    if (vkAllocateMemory(c.device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    if (vkBindImageMemory(c.device, out.image, out.memory, 0) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = { out.aspect(), 0, 1, 0, 1 };
    if (vkCreateImageView(c.device, &vi, nullptr, &out.view) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    return true;
}

static bool CreateImage2D(VkCtx& c, VkFormat fmt, uint32_t w, uint32_t h, GpuImage& out) {
    return CreateImage2DUsage(c, fmt, w, h,
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, out);
}

static bool CreateImage2DOpticalFlow(VkCtx& c, VkFormat fmt, uint32_t w, uint32_t h,
                                     VkOpticalFlowUsageFlagsNV ofUsage, GpuImage& out) {
    VkOpticalFlowImageFormatInfoNV ofInfo{};
    ofInfo.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV;
    ofInfo.usage = ofUsage;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.pNext = &ofInfo;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = { w, h, 1 };
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    // STORAGE: the MVec deadzone compute pass reads the raw flow texels through
    // a size-compatible R16G16_UINT view (no image->image copy out of the
    // optical-flow output, which the driver cannot sample/copy as bits).
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    const uint32_t queueFamilies[] = { c.queueFamily, c.opticalQueueFamily };
    const bool crossQueue = c.opticalFlow && c.opticalQueueFamily != UINT32_MAX &&
                            c.opticalQueueFamily != c.queueFamily;
    ci.sharingMode = crossQueue ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    ci.queueFamilyIndexCount = crossQueue ? 2u : 0u;
    ci.pQueueFamilyIndices = crossQueue ? queueFamilies : nullptr;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(c.device, &ci, nullptr, &out.image) != VK_SUCCESS) return false;
    out.format = fmt; out.width = w; out.height = h; out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(c.device, out.image, &req);
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = FindMemoryType(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX) { DestroyImage2D(c, out); return false; }
    if (vkAllocateMemory(c.device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    if (vkBindImageMemory(c.device, out.image, out.memory, 0) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = { out.aspect(), 0, 1, 0, 1 };
    if (vkCreateImageView(c.device, &vi, nullptr, &out.view) != VK_SUCCESS) {
        DestroyImage2D(c, out);
        return false;
    }
    return true;
}

static void DestroyImage2D(VkCtx& c, GpuImage& img) {
    if (img.view) vkDestroyImageView(c.device, img.view, nullptr);
    if (img.image) vkDestroyImage(c.device, img.image, nullptr);
    if (img.memory) vkFreeMemory(c.device, img.memory, nullptr);
    img = {};
}

static size_t ImageSizeBytes(VkCtx& c, GpuImage& img) {
    if (vkGetImageSubresourceLayout) {
        VkSubresourceLayout sl{};
        VkImageSubresource sub{};
        sub.aspectMask = img.aspect();
        vkGetImageSubresourceLayout(c.device, img.image, &sub, &sl);
        if (sl.size) return sl.size;
    }
    switch (img.format) {
        case VK_FORMAT_R16G16_SFLOAT: return size_t(img.width) * img.height * 4;
        case VK_FORMAT_R16G16_SFIXED5_NV: return size_t(img.width) * img.height * 4;
        case VK_FORMAT_R32_SFLOAT: return size_t(img.width) * img.height * 4;
        default: return size_t(img.width) * img.height * 4;
    }
}

static void TransitionImage(VkCtx& c, VkCommandBuffer cb, GpuImage& img, VkImageLayout dst,
                            VkAccessFlags srcA, VkAccessFlags dstA,
                            VkPipelineStageFlags ss, VkPipelineStageFlags ds);

static void TransitionImage2(VkCtx& c, VkCommandBuffer cb, GpuImage& img, VkImageLayout dst,
                             VkAccessFlags2 srcA, VkAccessFlags2 dstA,
                             VkPipelineStageFlags2 ss, VkPipelineStageFlags2 ds) {
    if (img.layout == dst) return;
    if (c.sync2 && vkCmdPipelineBarrier2) {
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = ss;
        b.srcAccessMask = srcA;
        b.dstStageMask = ds;
        b.dstAccessMask = dstA;
        b.oldLayout = img.layout;
        b.newLayout = dst;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange = { img.aspect(), 0, 1, 0, 1 };
        VkDependencyInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
        img.layout = dst;
        return;
    }
    TransitionImage(c, cb, img, dst,
                    VkAccessFlags(srcA & 0xFFFFFFFFu), VkAccessFlags(dstA & 0xFFFFFFFFu),
                    VkPipelineStageFlags(ss & 0xFFFFFFFFu), VkPipelineStageFlags(ds & 0xFFFFFFFFu));
}

static void TransitionImage(VkCtx& c, VkCommandBuffer cb, GpuImage& img, VkImageLayout dst,
                            VkAccessFlags srcA, VkAccessFlags dstA,
                            VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    if (img.layout == dst) return;
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = img.layout; b.newLayout = dst;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = { img.aspect(), 0, 1, 0, 1 };
    b.srcAccessMask = srcA; b.dstAccessMask = dstA;
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
    img.layout = dst;
}

static bool BeginCmd(VkCommandBuffer cb) {
    if (vkResetCommandBuffer) vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS;
}

// Submits asynchronously onto the fence ring; returns the fence index (or -1).
// The caller waits only when it actually needs the result, so the CPU never
// blocks on intermediate stages (upload, NVOF prep, flow post).
static int SubmitAsync(VkCtx& c, VkCommandBuffer cb, VkQueue queue,
                       uint32_t waitCount, const VkSemaphore* waits,
                       VkPipelineStageFlags2 waitStage, VkSemaphore signal) {
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) return -1;
    if ((waitCount || signal) && (!c.sync2 || !vkQueueSubmit2)) return -1;
    if (waitCount || signal) {
        VkCommandBufferSubmitInfo cbi{};
        cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cbi.commandBuffer = cb;
        VkSemaphoreSubmitInfo wsi{};
        if (waitCount) {
            wsi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wsi.semaphore = waits[0];
            wsi.stageMask = waitStage;
        }
        VkSemaphoreSubmitInfo ssi{};
        if (signal) {
            ssi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            ssi.semaphore = signal;
            ssi.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        }
        VkSubmitInfo2 si2{};
        si2.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si2.waitSemaphoreInfoCount = waitCount;
        si2.pWaitSemaphoreInfos = waitCount ? &wsi : nullptr;
        si2.commandBufferInfoCount = 1;
        si2.pCommandBufferInfos = &cbi;
        si2.signalSemaphoreInfoCount = signal ? 1u : 0u;
        si2.pSignalSemaphoreInfos = signal ? &ssi : nullptr;
        const uint32_t idx = c.fenceCursor;
        const VkResult sr = vkQueueSubmit2(queue, 1, &si2, c.fences[idx]);
        if (sr != VK_SUCCESS) { Log("[vk] queue submit2 failed: %d", (int)sr); return -1; }
        c.fenceCursor = (c.fenceCursor + 1) % VkCtx::kFenceRing;
        return (int)idx;
    }
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    const uint32_t idx = c.fenceCursor;
    const VkResult sr = vkQueueSubmit(queue, 1, &si, c.fences[idx]);
    if (sr != VK_SUCCESS) { Log("[vk] queue submit failed: %d", (int)sr); return -1; }
    c.fenceCursor = (c.fenceCursor + 1) % VkCtx::kFenceRing;
    return (int)idx;
}

static bool WaitFence(VkCtx& c, int idx) {
    if (idx < 0) return false;
    if (vkWaitForFences(c.device, 1, &c.fences[idx], VK_TRUE, UINT64_MAX) != VK_SUCCESS) return false;
    vkResetFences(c.device, 1, &c.fences[idx]);
    return true;
}

static bool SubmitAndWaitQueue(VkCtx& c, VkCommandBuffer cb, VkQueue queue) {
    const int idx = SubmitAsync(c, cb, queue, 0, nullptr, 0, nullptr);
    return idx >= 0 && WaitFence(c, idx);
}

static bool SubmitAndWait(VkCtx& c, VkCommandBuffer cb) {
    return SubmitAndWaitQueue(c, cb, c.queue);
}

static bool UploadMappedPixels(VkCtx& c, GpuImage& img, size_t bytes,
                               VkBuffer srcOverride = VK_NULL_HANDLE) {
    const VkBuffer src = srcOverride ? srcOverride : c.uploadStaging;
    if (!src) return false;
    if (!srcOverride && (!c.uploadMap || bytes > c.stagingSize)) return false;
    if (!BeginCmd(c.cmdScratch)) return false;
    TransitionImage(c, c.cmdScratch, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = { img.aspect(), 0, 0, 1 };
    region.imageExtent = { img.width, img.height, 1 };
    vkCmdCopyBufferToImage(c.cmdScratch, src, img.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    return SubmitAndWait(c, c.cmdScratch);
}

static bool ReadbackPixels(VkCtx& c, GpuImage& img, size_t bytes) {
    if (c.transportOut) {
        // The answer lands in the shared-memory region itself; the layer's acquire fence on
        // seq_resp is the only ordering the bytes need beyond this submit.
        if (!BeginCmd(c.cmdEval)) return false;
        TransitionImage(c, c.cmdEval, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = { img.aspect(), 0, 0, 1 };
        region.imageExtent = { img.width, img.height, 1 };
        vkCmdCopyImageToBuffer(c.cmdEval, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               c.transportOut, 1, &region);
        return SubmitAndWait(c, c.cmdEval);
    }
    if (bytes > c.stagingSize && !CreateStaging(c, bytes)) return false;
    if (!c.readMap) return false;
    if (!BeginCmd(c.cmdEval)) return false;
    TransitionImage(c, c.cmdEval, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = { img.aspect(), 0, 0, 1 };
    region.imageExtent = { img.width, img.height, 1 };
    vkCmdCopyImageToBuffer(c.cmdEval, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c.readStaging, 1, &region);
    return SubmitAndWait(c, c.cmdEval);
}

static bool UploadPixels(VkCtx& c, GpuImage& img, const void* pixels, size_t bytes) {
    if (bytes > c.stagingSize && !CreateStaging(c, bytes)) return false;
    if (!c.uploadMap) return false;
    if (pixels != c.uploadMap) std::memcpy(c.uploadMap, pixels, bytes);
    return UploadMappedPixels(c, img, bytes);
}

// ---------------------------------------------------------------------------
// Per-size neural pipeline state
// ---------------------------------------------------------------------------
struct OpticalFlowState {
    bool enabled = false;
    VkOpticalFlowSessionNV session = nullptr;
    VkFormat inputFormat = VK_FORMAT_UNDEFINED;
    VkFormat flowFormat = VK_FORMAT_UNDEFINED;
    uint32_t grid = 1;
    uint32_t quality = kMVecBalanced;
    uint32_t attemptedQuality = 0;
    uint32_t attemptedPixelSize = kMVecPixels4;
    bool userDisabled = false;
    bool hasPrev = false;
    bool currentToPrevious = true;
    bool flowTransferSrc = false;
    bool gpuConvertChecked = false;
    bool loggedFirstFlow = false;
    // Fully-GPU post pass: raw flow texels -> decode -> deadzone -> upscale -> MVec.
    bool gpuCompute = false;
    VkImageView outBitsView = nullptr;  // R16G16_UINT view of the NVOF output
    VkPipeline mvPipeline = nullptr;
    VkDescriptorPool mvPool = nullptr;
    VkDescriptorSet mvSet = nullptr;
    GpuImage prev{}, curr{}, out{};
};

static float ClampF(float v, float lo, float hi) {
    if (!(v >= lo)) return lo;
    if (v > hi) return hi;
    return v;
}

struct NeuralState {
    VkCtx vk{};
    NgxSnippet ngx{};

    // The proxy the layer sent (8-bit display-referred, or float16 normalised linear light when the
    // HDR path is on), and two surfaces the chain alternates between. Two, not one, because
    // a pass must read the previous pass's answer while writing its own: with a single surface the
    // model would be reading and writing the same image.
    GpuImage colorIn{}, workA{}, workB{}, mv{}, depth{};
    // Where the chain lands before it leaves. The passes run at higher precision than the
    // transport, so the last one is brought down to the transport's format here, once.
    GpuImage colorOut{};
    // Phase 5: set every frame the imported proxy covers this raster, so the upload reads the
    // layer's exported memory instead of the shared-memory region.
    bool proxyActive = false;

    uint32_t w = 0, h = 0;
    bool ready = false;
    // The HDR proxy state this process has actually built: 1 when the crossing images, the chain
    // surfaces and the model's feature contract are all float16. It switches only between frames,
    // and the frame that switches is failed on purpose -- its bytes are still the old width.
    uint32_t hdrBuilt = 0;
    bool sdr16Built = true;
    // The model refused the float contract. Stay 8-bit until HDR is switched off and back on.
    bool hdrRejected = false;

    // Per-pass state. A pass owns a feature, the tuning that feature was built with, and whether it
    // still owes the model a history reset.
    NgxTuning tuning[kMaxPasses] = {};
    bool passNeedsReset[kMaxPasses] = {};
    uint32_t livePasses = 0;

    // A pass is dirty when the header's tuning for it no longer matches what its feature was built
    // with. It keeps answering with the old tuning until the replacement is ready, so a retune is a
    // swap inside one frame rather than a gap in the chain.
    bool passDirty[kMaxPasses] = {};
    NgxTuning lastSeenTuning[kMaxPasses] = {};

    // Rebuilds are spaced rather than done at once: back-to-back NGX creation exhausts the driver's
    // latches and the model stops answering until the process restarts. The spacing is wall-clock
    // milliseconds from the header (0 = no spacing) rather than frames, because a frame-counted wait
    // crawls on a 30 fps game and races on a 144 fps one.
    double buildAfterMs = 0;
    double tuningChangedMs = 0;

    uint64_t evaluates = 0;

    // Motion vectors, from bmitch87's work. The layer hands over a finished swapchain image and
    // nothing else, so the field is estimated here with the optical-flow engine rather than read
    // from a game that has one.
    OpticalFlowState flow{};
    bool firstFrame = true;
    uint32_t mvecEnabled = 1;
    uint32_t mvecScaleMode = kMVecPixels;
    uint32_t mvecQuality = kMVecBalanced;
    uint32_t mvecPixelSize = kMVecPixels4;
    uint32_t appliedMvecScaleMode = 0xFFFFFFFFu;
    std::vector<uint8_t> prevLuma;
    uint32_t lumaW = 0, lumaH = 0;
    uint32_t sceneCutStreak = 0;
    // A running level for the frame-to-frame difference this scene normally shows, so a cut can be
    // judged against the scene's own motion instead of against a constant. Negative until seeded.
    // (From DLSS5VKLayer-Plus.)
    float cutBaseline = -1.0f;
    uint32_t lastResetLogged = 0xFFFFFFFFu;
    bool mvecResetPending = false;
    bool pendingMvClear = false;  // scene cut: zero MVec inside the prep cmd

    // Frame generation test (DLSSNR_MFG=1): NVIDIA's frame generation model run between consecutive
    // answers, its output checked and sampled to disk. Nothing it produces is shown yet.
    NgxSnippet fg{};
    GpuImage fgInterp{}, fgReal{};
    // 3x-6x: every generated frame of one real frame, copied out of fgInterp after its evaluate and
    // stacked top to bottom (frame k at row k * h), so all of them cross to the layer (v30).
    GpuImage fgStack{};
    uint32_t fgStacked = 0;  // how many frames this real frame left in fgStack (0: one, in fgInterp)
    // v32, frame generation after the answer (the layer's genLater): the frame it starts from, kept by
    // ProcessFrame for FinishLateGen, and the last request whose generated frames went to the layer.
    bool lateGen = false;
    GpuImage* lateFrame = nullptr;
    uint32_t lateW = 0, lateH = 0;
    uint32_t lastOffered = 0;
    // Full-size inputs: frame generation is built large and never released, and every image it is given
    // has to be that size (a smaller one was refused with InvalidParameter), and so does the subrect
    // ("input color extent size doesn't match the dimensions used to create the feature"). Each frame and
    // its motion field are copied into the top-left corner over black; depth stays zero; the output is
    // cropped back to the frame.
    GpuImage fgBack{}, fgMv{}, fgDepth{};
    bool fgReady = false;
    bool fgFailed = false;
    bool fgClear = false;            // the frame size changed: blank the inputs before the next copy
    bool fgStale = false;            // NGX was initialised again under it: never evaluated or released again
    uint32_t fgW = 0, fgH = 0;       // the size frame generation was built at
    uint32_t fgInW = 0, fgInH = 0;   // the size of the frames going into it
    uint32_t fgFrames = 0;
    VkBuffer fgDumpBuf = VK_NULL_HANDLE;
    VkDeviceMemory fgDumpMem = VK_NULL_HANDLE;
    void* fgDumpMap = nullptr;
    size_t fgDumpSize = 0;
};

// How long to wait after a change before rebuilding, and between one rebuild and the next, is now
// the header's rebuildSettleMs -- wall-clock milliseconds, user-adjustable, 0 meaning no spacing.

static void SrcAccessForLayout(VkImageLayout layout, VkAccessFlags* a, VkPipelineStageFlags* s) {
    *a = 0; *s = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    switch (layout) {
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            *a = VK_ACCESS_TRANSFER_WRITE_BIT; *s = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            *a = VK_ACCESS_TRANSFER_READ_BIT; *s = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            *a = VK_ACCESS_SHADER_READ_BIT; *s = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; break;
        case VK_IMAGE_LAYOUT_GENERAL:
            *a = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            *s = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; break;
        default: break;
    }
}

static uint32_t FlowGridBitsToFactor(VkOpticalFlowGridSizeFlagsNV bit) {
    if (bit == VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV) return 1;
    if (bit == VK_OPTICAL_FLOW_GRID_SIZE_2X2_BIT_NV) return 2;
    if (bit == VK_OPTICAL_FLOW_GRID_SIZE_4X4_BIT_NV) return 4;
    if (bit == VK_OPTICAL_FLOW_GRID_SIZE_8X8_BIT_NV) return 8;
    return 0;
}

static VkOpticalFlowGridSizeFlagsNV ChooseFlowGrid(VkOpticalFlowGridSizeFlagsNV supported,
                                                   uint32_t w, uint32_t h, uint32_t requested) {
    const VkOpticalFlowGridSizeFlagsNV sizes[] = {
        VK_OPTICAL_FLOW_GRID_SIZE_4X4_BIT_NV,
        VK_OPTICAL_FLOW_GRID_SIZE_8X8_BIT_NV,
        VK_OPTICAL_FLOW_GRID_SIZE_2X2_BIT_NV,
        VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV,
    };
    const uint32_t wanted = 1u << requested;
    for (uint32_t i = 0; i < 4; ++i) {
        VkOpticalFlowGridSizeFlagsNV bit = sizes[i];
        uint32_t g = FlowGridBitsToFactor(bit);
        if (g == wanted && (supported & bit) && (w % g) == 0 && (h % g) == 0) return bit;
    }
    VkOpticalFlowGridSizeFlagsNV fallback = VK_OPTICAL_FLOW_GRID_SIZE_UNKNOWN_NV;
    uint32_t fallbackDistance = UINT32_MAX;
    for (uint32_t i = 0; i < 4; ++i) {
        VkOpticalFlowGridSizeFlagsNV bit = sizes[i];
        uint32_t g = FlowGridBitsToFactor(bit);
        if ((supported & bit) && g && (w % g) == 0 && (h % g) == 0) {
            const uint32_t distance = g > wanted ? g - wanted : wanted - g;
            if (distance < fallbackDistance) {
                fallback = bit;
                fallbackDistance = distance;
            }
        }
    }
    return fallback;
}

static bool QueryOpticalFlowFormat(VkCtx& c, VkOpticalFlowUsageFlagsNV usage,
                                   const VkFormat* preferred, uint32_t preferredCount,
                                   VkFormat& out) {
    out = VK_FORMAT_UNDEFINED;
    if (!vkGetPhysicalDeviceOpticalFlowImageFormatsNV) return false;
    VkOpticalFlowImageFormatInfoNV info{};
    info.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV;
    info.usage = usage;
    uint32_t count = 0;
    if (vkGetPhysicalDeviceOpticalFlowImageFormatsNV(c.physical, &info, &count, nullptr) != VK_SUCCESS || !count)
        return false;
    std::vector<VkOpticalFlowImageFormatPropertiesNV> props(count);
    if (vkGetPhysicalDeviceOpticalFlowImageFormatsNV(c.physical, &info, &count, props.data()) != VK_SUCCESS)
        return false;
    for (uint32_t i = 0; i < preferredCount; ++i) {
        for (auto& p : props) if (p.format == preferred[i]) { out = preferred[i]; return true; }
    }
    return false;
}

// ---------------------------------------------------------------------------
// GPU MVec post pass (decode + deadzone + upscale), zero host readback
// ---------------------------------------------------------------------------
static float MVecDeadzone() {
    static const float v = [] {
        const char* p = getenv("DLSSNR_MVEC_DEADZONE");
        float f = p && *p ? (float)atof(p) : 0.5f;
        if (!(f >= 0.0f)) f = 0.0f;
        if (f > 8.0f) f = 8.0f;
        return f;
    }();
    return v;
}

static bool EnsureMVecComputeObjects(VkCtx& c) {
    if (c.mvPipeLayout) return true;
    if (!c.mvComputeSupported) return false;
    auto makeModule = [&](const uint32_t* code, size_t len, VkShaderModule& out) {
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = len * sizeof(uint32_t);
        smci.pCode = code;
        return vkCreateShaderModule(c.device, &smci, nullptr, &out) == VK_SUCCESS;
    };
    // Two modules from one source, one per flow format. The format branch is compile-time because a
    // spec-constant branch mispredicted on this driver and wrote NaN into MVec.
    if (!makeModule(kMVecDeadzoneSpvFixed5, kMVecDeadzoneSpvFixed5Len, c.mvShaderFixed5)) return false;
    if (!makeModule(kMVecDeadzoneSpvFloat, kMVecDeadzoneSpvFloatLen, c.mvShaderFloat)) {
        vkDestroyShaderModule(c.device, c.mvShaderFixed5, nullptr);
        c.mvShaderFixed5 = nullptr;
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dli{};
    dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dli.bindingCount = 2; dli.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(c.device, &dli, nullptr, &c.mvDescLayout) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo pli{};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1; pli.pSetLayouts = &c.mvDescLayout;
    if (vkCreatePipelineLayout(c.device, &pli, nullptr, &c.mvPipeLayout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(c.device, c.mvDescLayout, nullptr);
        c.mvDescLayout = nullptr;
        vkDestroyShaderModule(c.device, c.mvShaderFixed5, nullptr);
        vkDestroyShaderModule(c.device, c.mvShaderFloat, nullptr);
        c.mvShaderFixed5 = c.mvShaderFloat = nullptr;
        return false;
    }
    return true;
}

static void DestroyMVecComputePass(VkCtx& c, OpticalFlowState& f) {
    if (f.mvPipeline && vkDestroyPipeline) vkDestroyPipeline(c.device, f.mvPipeline, nullptr);
    f.mvPipeline = nullptr;
    if (f.mvPool && vkDestroyDescriptorPool) vkDestroyDescriptorPool(c.device, f.mvPool, nullptr);
    f.mvPool = nullptr;
    f.mvSet = nullptr;  // freed with the pool
    if (f.outBitsView && vkDestroyImageView) vkDestroyImageView(c.device, f.outBitsView, nullptr);
    f.outBitsView = nullptr;
    f.gpuCompute = false;
}

// Builds the per-size compute pipeline + descriptor set. The compute pass reads
// the raw NVOF texels through a size-compatible R16G16_UINT view of the session
// output image and writes filtered vectors straight into the MVec resource.
static bool BuildMVecComputePass(NeuralState& ns, uint32_t ow, uint32_t oh) {
    VkCtx& c = ns.vk;
    OpticalFlowState& f = ns.flow;
    DestroyMVecComputePass(c, f);
    if (!c.mvComputeSupported || !ns.mv.image || !f.out.image || !EnsureMVecComputeObjects(c)) return false;
    const bool fixed5 = f.flowFormat == VK_FORMAT_R16G16_SFIXED5_NV;
    if (!fixed5 && f.flowFormat != VK_FORMAT_R16G16_SFLOAT) return false;  // two modules, two formats
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = f.out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R16G16_UINT;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (vkCreateImageView(c.device, &vi, nullptr, &f.outBitsView) != VK_SUCCESS) {
        Log("[mvec] R16G16_UINT view on NVOF output failed");
        return false;
    }
    struct SpecData {
        uint32_t grid, srcW, srcH, dstW, dstH;
        float deadzone;
        uint32_t bilinear;
    } data{};
    data.grid = f.grid ? f.grid : 1u;
    data.srcW = ow; data.srcH = oh;
    data.dstW = ns.mv.width; data.dstH = ns.mv.height;
    data.deadzone = MVecDeadzone();
    data.bilinear = 1u;
    // Constants 0-4, 6, 7; there is no constant 5 any more -- the format moved from a
    // specialization constant to the choice of module.
    VkSpecializationMapEntry entries[7] = {
        {0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4},
        {4, 16, 4}, {6, 20, 4}, {7, 24, 4},
    };
    VkSpecializationInfo sp{};
    sp.mapEntryCount = 7; sp.pMapEntries = entries;
    sp.dataSize = sizeof(data); sp.pData = &data;
    VkComputePipelineCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = fixed5 ? c.mvShaderFixed5 : c.mvShaderFloat;
    cpi.stage.pName = "main";
    cpi.stage.pSpecializationInfo = &sp;
    cpi.layout = c.mvPipeLayout;
    if (vkCreateComputePipelines(c.device, nullptr, 1, &cpi, nullptr, &f.mvPipeline) != VK_SUCCESS) {
        Log("[mvec] deadzone compute pipeline creation failed");
        DestroyMVecComputePass(c, f);
        return false;
    }
    VkDescriptorPoolSize poolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 };
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &poolSize;
    if (vkCreateDescriptorPool(c.device, &dpci, nullptr, &f.mvPool) != VK_SUCCESS) {
        DestroyMVecComputePass(c, f);
        return false;
    }
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = f.mvPool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &c.mvDescLayout;
    if (vkAllocateDescriptorSets(c.device, &dsai, &f.mvSet) != VK_SUCCESS) {
        DestroyMVecComputePass(c, f);
        return false;
    }
    VkDescriptorImageInfo srcInfo{ nullptr, f.outBitsView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo dstInfo{ nullptr, ns.mv.view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet writes[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = f.mvSet;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = i == 0 ? &srcInfo : &dstInfo;
    }
    vkUpdateDescriptorSets(c.device, 2, writes, 0, nullptr);
    f.gpuCompute = true;
    Log("[mvec] GPU deadzone pass ready grid=%u flow=%ux%u mvec=%ux%u fixed5=%u deadzone=%.3f",
        data.grid, ow, oh, data.dstW, data.dstH, fixed5 ? 1u : 0u, data.deadzone);
    return true;
}

static void DestroyOpticalFlow(VkCtx& c, OpticalFlowState& f) {
    if (f.session && vkDestroyOpticalFlowSessionNV) {
        vkDestroyOpticalFlowSessionNV(c.device, f.session, nullptr);
        f.session = nullptr;
    }
    DestroyMVecComputePass(c, f);
    DestroyImage2D(c, f.prev);
    DestroyImage2D(c, f.curr);
    DestroyImage2D(c, f.out);
    f.enabled = false;
    f.inputFormat = f.flowFormat = VK_FORMAT_UNDEFINED;
    f.grid = 1;
    f.quality = kMVecBalanced;
    f.attemptedQuality = 0;
    f.attemptedPixelSize = kMVecPixels4;
    f.userDisabled = false;
    f.hasPrev = false;
    f.currentToPrevious = true;
    f.flowTransferSrc = false;
    f.gpuConvertChecked = false;
    f.loggedFirstFlow = false;
}

static bool SetupOpticalFlow(VkCtx& c, NeuralState& ns, uint32_t w, uint32_t h, uint32_t quality,
                             uint32_t pixelSize) {
    OpticalFlowState& f = ns.flow;
    DestroyOpticalFlow(c, f);
    f.attemptedQuality = quality;
    f.attemptedPixelSize = pixelSize;
    if (!c.opticalFlow || !c.opticalQueue || !c.cmdFlow || !vkCreateOpticalFlowSessionNV ||
        !vkBindOpticalFlowSessionImageNV || !vkCmdOpticalFlowExecuteNV ||
        !vkGetPhysicalDeviceOpticalFlowImageFormatsNV) {
        Log("[mvec] NV optical flow unavailable ext=%d queue=%p cmd=%p create=%p bind=%p exec=%p formats=%p",
            int(c.opticalFlow), (void*)c.opticalQueue, (void*)c.cmdFlow,
            (void*)vkCreateOpticalFlowSessionNV, (void*)vkBindOpticalFlowSessionImageNV,
            (void*)vkCmdOpticalFlowExecuteNV, (void*)vkGetPhysicalDeviceOpticalFlowImageFormatsNV);
        return false;
    }

    VkOpticalFlowGridSizeFlagsNV supported = VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV;
    if (vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceOpticalFlowPropertiesNV props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_PROPERTIES_NV;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &props;
        vkGetPhysicalDeviceProperties2(c.physical, &props2);
        if (props.supportedOutputGridSizes) supported = props.supportedOutputGridSizes;
        if (w < props.minWidth || h < props.minHeight || w > props.maxWidth || h > props.maxHeight) {
            Log("[mvec] size %ux%u outside NVOF limits %ux%u..%ux%u",
                w, h, props.minWidth, props.minHeight, props.maxWidth, props.maxHeight);
            return false;
        }
    }

    VkOpticalFlowGridSizeFlagsNV gridBit = ChooseFlowGrid(supported, w, h, pixelSize);
    f.grid = FlowGridBitsToFactor(gridBit);
    f.quality = quality;
    if (!f.grid) { Log("[mvec] no supported flow grid for %ux%u", w, h); return false; }

    const VkFormat inputPreferred[] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM };
    const VkFormat flowPreferred[] = { VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_SFIXED5_NV };
    if (!QueryOpticalFlowFormat(c, VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV, inputPreferred,
                                uint32_t(sizeof(inputPreferred) / sizeof(inputPreferred[0])), f.inputFormat) ||
        !QueryOpticalFlowFormat(c, VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV, flowPreferred,
                                uint32_t(sizeof(flowPreferred) / sizeof(flowPreferred[0])), f.flowFormat)) {
        Log("[mvec] NVOF format query failed");
        return false;
    }
    if (f.flowFormat != VK_FORMAT_R16G16_SFLOAT && f.flowFormat != VK_FORMAT_R16G16_SFIXED5_NV) {
        Log("[mvec] unsupported flow format %d, falling back to zero MVec", (int)f.flowFormat);
        return false;
    }

    f.flowTransferSrc = false;
    if (vkGetPhysicalDeviceFormatProperties) {
        VkFormatProperties src{};
        vkGetPhysicalDeviceFormatProperties(c.physical, f.flowFormat, &src);
        f.flowTransferSrc = (src.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0;
    }
    const char* dirEnv = getenv("DLSSNR_MVEC_DIRECTION");
    f.currentToPrevious = !(dirEnv && dirEnv[0] == '0');

    const uint32_t ow = w / f.grid;
    const uint32_t oh = h / f.grid;
    if (!CreateImage2DOpticalFlow(c, f.inputFormat, w, h, VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV, f.prev) ||
        !CreateImage2DOpticalFlow(c, f.inputFormat, w, h, VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV, f.curr) ||
        !CreateImage2DOpticalFlow(c, f.flowFormat, ow, oh, VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV, f.out)) {
        Log("[mvec] NVOF image creation failed");
        DestroyOpticalFlow(c, f);
        return false;
    }
    const size_t outBytes = ImageSizeBytes(c, f.out);
    std::vector<uint8_t> zeros(outBytes, 0);
    if (!UploadPixels(c, f.out, zeros.data(), zeros.size())) {
        Log("[mvec] failed to clear NVOF output");
        DestroyOpticalFlow(c, f);
        return false;
    }

    VkOpticalFlowSessionCreateInfoNV sci{};
    sci.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_SESSION_CREATE_INFO_NV;
    sci.width = w;
    sci.height = h;
    sci.imageFormat = f.inputFormat;
    sci.flowVectorFormat = f.flowFormat;
    sci.costFormat = VK_FORMAT_UNDEFINED;
    sci.outputGridSize = gridBit;
    sci.hintGridSize = VK_OPTICAL_FLOW_GRID_SIZE_UNKNOWN_NV;
    sci.performanceLevel = quality == kMVecFast ? VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_FAST_NV
        : quality == kMVecQuality ? VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_SLOW_NV
                                          : VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM_NV;
    sci.flags = 0;
    if (vkCreateOpticalFlowSessionNV(c.device, &sci, nullptr, &f.session) != VK_SUCCESS) {
        Log("[mvec] vkCreateOpticalFlowSessionNV failed");
        DestroyOpticalFlow(c, f);
        return false;
    }

    GpuImage& refImg = f.currentToPrevious ? f.prev : f.curr;
    GpuImage& inImg = f.currentToPrevious ? f.curr : f.prev;
    VkResult bindRef = vkBindOpticalFlowSessionImageNV(c.device, f.session,
        VK_OPTICAL_FLOW_SESSION_BINDING_POINT_REFERENCE_NV, refImg.view, VK_IMAGE_LAYOUT_GENERAL);
    VkResult bindIn = vkBindOpticalFlowSessionImageNV(c.device, f.session,
        VK_OPTICAL_FLOW_SESSION_BINDING_POINT_INPUT_NV, inImg.view, VK_IMAGE_LAYOUT_GENERAL);
    VkResult bindOut = vkBindOpticalFlowSessionImageNV(c.device, f.session,
        VK_OPTICAL_FLOW_SESSION_BINDING_POINT_FLOW_VECTOR_NV, f.out.view, VK_IMAGE_LAYOUT_GENERAL);
    if (bindRef != VK_SUCCESS || bindIn != VK_SUCCESS || bindOut != VK_SUCCESS) {
        Log("[mvec] failed to bind NVOF session images ref=%d input=%d out=%d",
            (int)bindRef, (int)bindIn, (int)bindOut);
        DestroyOpticalFlow(c, f);
        return false;
    }

    // The deadzone compute pass is the only flow conversion: it runs entirely on the GPU for both
    // flow formats, so there is no host readback path to fall back to. If it cannot be built,
    // estimated motion vectors are unavailable -- the model runs with zeroed vectors.
    const char* compEnv = getenv("DLSSNR_MVEC_COMPUTE");
    if (compEnv && compEnv[0] == '0') {
        Log("[mvec] GPU deadzone pass disabled by env; estimated motion vectors unavailable");
        DestroyOpticalFlow(c, f);
        return false;
    }
    if (!BuildMVecComputePass(ns, ow, oh)) {
        Log("[mvec] GPU deadzone pass unavailable; estimated motion vectors unavailable");
        DestroyOpticalFlow(c, f);
        return false;
    }

    f.enabled = true;
    Log("[mvec] NV optical flow enabled size=%ux%u grid=%u quality=%u input=%d flow=%d dir=%d xfer=%d",
        w, h, f.grid, quality, (int)f.inputFormat, (int)f.flowFormat,
        int(f.currentToPrevious), int(f.flowTransferSrc));
    Log("[mvec] session grid=%u perf=%u cost=off hints=off flags=%u",
        f.grid, (unsigned)sci.performanceLevel, (unsigned)sci.flags);
    return true;
}

static bool DebugMVecEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_MVEC_DEBUG");
        return p && p[0] == '1';
    }();
    return v;
}

static void LogFlowStats(NeuralState& ns) {
    OpticalFlowState& f = ns.flow;
    if (!f.enabled || !f.flowTransferSrc || !ns.vk.readMap || !ns.vk.readStaging) return;
    const uint32_t rw = f.out.width < 16u ? f.out.width : 16u;
    const uint32_t rh = f.out.height < 16u ? f.out.height : 16u;
    if (!rw || !rh) return;
    if (!BeginCmd(ns.vk.cmdScratch)) return;
    VkBufferImageCopy region{};
    region.imageSubresource = { f.out.aspect(), 0, 0, 1 };
    region.imageOffset = { int32_t(f.out.width / 2 - rw / 2), int32_t(f.out.height / 2 - rh / 2), 0 };
    region.imageExtent = { rw, rh, 1 };
    vkCmdCopyImageToBuffer(ns.vk.cmdScratch, f.out.image, f.out.layout,
                           ns.vk.readStaging, 1, &region);
    if (!SubmitAndWait(ns.vk, ns.vk.cmdScratch)) return;
    const size_t count = size_t(rw) * rh;
    double maxMag = 0.0, sumMag = 0.0;
    size_t nonzero = 0;
    if (f.flowFormat == VK_FORMAT_R16G16_SFIXED5_NV) {
        const uint16_t* src = (const uint16_t*)ns.vk.readMap;
        for (size_t i = 0; i < count; ++i) {
            float x = float(int16_t(src[i * 2 + 0])) / 32.0f;
            float y = float(int16_t(src[i * 2 + 1])) / 32.0f;
            double mag = std::sqrt(double(x) * x + double(y) * y);
            if (mag > maxMag) maxMag = mag;
            sumMag += mag;
            if (mag > 0.01) ++nonzero;
        }
    } else if (f.flowFormat == VK_FORMAT_R16G16_SFLOAT) {
        const float* src = (const float*)ns.vk.readMap;
        for (size_t i = 0; i < count; ++i) {
            float x = src[i * 2 + 0];
            float y = src[i * 2 + 1];
            double mag = std::sqrt(double(x) * x + double(y) * y);
            if (mag > maxMag) maxMag = mag;
            sumMag += mag;
            if (mag > 0.01) ++nonzero;
        }
    } else {
        return;
    }
    const uint16_t* raw = (const uint16_t*)ns.vk.readMap;
    Log("[mvec] debug flow center=%ux%u max=%.3f mean=%.3f nonzero=%zu/%zu raw=%u,%u,%u,%u",
        rw, rh, maxMag, count ? sumMag / double(count) : 0.0, nonzero, count,
        count > 0 ? raw[0] : 0, count > 0 ? raw[1] : 0,
        count > 1 ? raw[2] : 0, count > 1 ? raw[3] : 0);
}

static void LogMVecStats(NeuralState& ns) {
    if (!DebugMVecEnabled() || !ns.vk.readMap || !ns.vk.readStaging) return;
    const uint32_t rw = ns.mv.width < 16u ? ns.mv.width : 16u;
    const uint32_t rh = ns.mv.height < 16u ? ns.mv.height : 16u;
    if (!rw || !rh) return;
    if (!BeginCmd(ns.vk.cmdScratch)) return;
    VkCommandBuffer cb = ns.vk.cmdScratch;
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = { ns.mv.aspect(), 0, 0, 1 };
    region.imageOffset = { int32_t(ns.mv.width / 2 - rw / 2), int32_t(ns.mv.height / 2 - rh / 2), 0 };
    region.imageExtent = { rw, rh, 1 };
    vkCmdCopyImageToBuffer(cb, ns.mv.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           ns.vk.readStaging, 1, &region);
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (!SubmitAndWait(ns.vk, cb)) return;
    const size_t count = size_t(rw) * rh;
    const uint16_t* raw = (const uint16_t*)ns.vk.readMap;
    double maxMag = 0.0, sumMag = 0.0;
    size_t nonzero = 0;
    for (size_t i = 0; i < count; ++i) {
        float x = HalfToFloat(raw[i * 2 + 0]);
        float y = HalfToFloat(raw[i * 2 + 1]);
        double mag = std::sqrt(double(x) * x + double(y) * y);
        if (mag > maxMag) maxMag = mag;
        sumMag += mag;
        if (mag > 0.01) ++nonzero;
    }
    Log("[mvec] debug MVec center=%ux%u max=%.3f mean=%.3f nonzero=%zu/%zu raw=%.3f,%.3f,%.3f,%.3f",
        rw, rh, maxMag, count ? sumMag / double(count) : 0.0, nonzero, count,
        count > 0 ? HalfToFloat(raw[0]) : 0.0f, count > 0 ? HalfToFloat(raw[1]) : 0.0f,
        count > 1 ? HalfToFloat(raw[2]) : 0.0f, count > 1 ? HalfToFloat(raw[3]) : 0.0f);
}

static bool MVecFiniteCheck(NeuralState& ns) {
    if (!ns.vk.readMap || !ns.vk.readStaging) return false;
    const uint32_t rw = ns.mv.width < 8u ? ns.mv.width : 8u;
    const uint32_t rh = ns.mv.height < 8u ? ns.mv.height : 8u;
    if (!rw || !rh) return false;
    if (!BeginCmd(ns.vk.cmdScratch)) return false;
    VkCommandBuffer cb = ns.vk.cmdScratch;
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = { ns.mv.aspect(), 0, 0, 1 };
    region.imageOffset = { int32_t(ns.mv.width / 2 - rw / 2), int32_t(ns.mv.height / 2 - rh / 2), 0 };
    region.imageExtent = { rw, rh, 1 };
    vkCmdCopyImageToBuffer(cb, ns.mv.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           ns.vk.readStaging, 1, &region);
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (!SubmitAndWait(ns.vk, cb)) return false;
    const size_t count = size_t(rw) * rh;
    const uint16_t* src = (const uint16_t*)ns.vk.readMap;
    for (size_t i = 0; i < count * 2; ++i) {
        float v = HalfToFloat(src[i]);
        if (!std::isfinite(v)) {
            Log("[mvec] GPU MVec check invalid idx=%zu raw=%u decoded=%.3f first=%.3f,%.3f",
                i, src[i], v, HalfToFloat(src[0]), HalfToFloat(src[1]));
            return false;
        }
    }
    return true;
}

static void ResetFlowTimestampQueries(VkCtx& c, VkCommandBuffer cb) {
    if (c.flowQueryAvailable && vkCmdResetQueryPool) {
        vkCmdResetQueryPool(cb, c.flowQuery, 0, 2);
    }
}

static void WriteFlowTimestampBegin(VkCtx& c, VkCommandBuffer cb) {
    if (!c.flowQueryAvailable) return;
    if (vkCmdWriteTimestamp) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, c.flowQuery, 0);
    } else if (c.sync2 && vkCmdWriteTimestamp2) {
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV, c.flowQuery, 0);
    }
}

static void WriteFlowTimestampEnd(VkCtx& c, VkCommandBuffer cb) {
    if (!c.flowQueryAvailable) return;
    if (vkCmdWriteTimestamp) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, c.flowQuery, 1);
    } else if (c.sync2 && vkCmdWriteTimestamp2) {
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV, c.flowQuery, 1);
    }
}

static void CopyFlowTimestampResults(VkCtx& c, VkCommandBuffer cb) {
    if (!c.flowQueryAvailable) return;
    vkCmdCopyQueryPoolResults(cb, c.flowQuery, 0, 2, c.queryStaging, 0, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

static double ReadFlowTimestampMs(VkCtx& c) {
    if (!c.flowQueryAvailable || !c.queryMap) return -1.0;
    const uint64_t* q = (const uint64_t*)c.queryMap;
    if (q[0] == 0 || q[1] == 0 || q[1] < q[0]) return -1.0;
    return double(q[1] - q[0]) * double(c.timestampPeriod) / 1000000.0;
}

static bool ForceMvShaderRead(NeuralState& ns);

// The proxy arrives in the layer's exported memory, released to FOREIGN with the request. Acquire
// it from there into a transfer source and copy it into colorIn, all inside the caller's command
// buffer -- the same submit the upload used to ride along in. The image's own layout tracking is
// reset to GENERAL afterwards because the producer rewrites it in that layout next frame.
static void RecordProxyToColorIn(NeuralState& ns, VkCommandBuffer cb) {
    VkImageMemoryBarrier acq{};
    acq.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    acq.srcAccessMask = 0;
    acq.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    acq.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    acq.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    acq.srcQueueFamilyIndex = XferQueueFamily();
    acq.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    acq.image = ns.vk.proxyIn.image;
    acq.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &acq);
    ns.vk.proxyIn.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    TransitionImage(ns.vk, cb, ns.colorIn, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = { ns.vk.proxyIn.aspect(), 0, 0, 1 };
    cp.dstSubresource = { ns.colorIn.aspect(), 0, 0, 1 };
    cp.extent = { ns.colorIn.width, ns.colorIn.height, 1 };
    vkCmdCopyImage(cb, ns.vk.proxyIn.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.colorIn.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    // Hand the proxy back before the producer's next write touches it.
    VkImageMemoryBarrier prel{};
    prel.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    prel.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    prel.dstAccessMask = 0;
    prel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    prel.newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    prel.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    prel.dstQueueFamilyIndex = XferQueueFamily();
    prel.image = ns.vk.proxyIn.image;
    prel.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &prel);
    ns.vk.proxyIn.layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

static bool RunOpticalFlow(NeuralState& ns) {
    OpticalFlowState& f = ns.flow;
    if (!f.enabled) return true;

    const bool async = ns.vk.semPrep && ns.vk.semFlow;
    if (!f.gpuCompute || !f.outBitsView || !f.mvPipeline || !async) {
        // The deadzone compute pass is the only conversion now; without it (or without the
        // semaphores that chain the three submits) there is nothing to run this frame. The caller
        // disables estimated motion vectors on failure and the model runs with zeroed vectors.
        Log("[mvec] GPU deadzone pass unavailable at run time");
        return false;
    }

    // ---- cmdPrep (graphics): upload colorIn, feed NVOF inputs ----
    // The proxy comes from the imported mapping when there is one, from staging otherwise; either
    // way this submit also carries the scene-cut MVec clear so no extra host round-trip is needed.
    if (!BeginCmd(ns.vk.cmdScratch)) return false;
    VkCommandBuffer cb = ns.vk.cmdScratch;
    if (ns.proxyActive) {
        RecordProxyToColorIn(ns, cb);
    } else {
        TransitionImage(ns.vk, cb, ns.colorIn, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy upRegion{};
        upRegion.imageSubresource = { ns.colorIn.aspect(), 0, 0, 1 };
        upRegion.imageExtent = { ns.colorIn.width, ns.colorIn.height, 1 };
        vkCmdCopyBufferToImage(cb, UploadSource(ns.vk), ns.colorIn.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &upRegion);
    }
    TransitionImage(ns.vk, cb, ns.colorIn, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    if (ns.pendingMvClear) {
        VkAccessFlags mvSrcA; VkPipelineStageFlags mvSrcS;
        SrcAccessForLayout(ns.mv.layout, &mvSrcA, &mvSrcS);
        TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mvSrcA,
                        VK_ACCESS_TRANSFER_WRITE_BIT, mvSrcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range = { ns.mv.aspect(), 0, 1, 0, 1 };
        vkCmdClearColorImage(cb, ns.mv.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &zero, 1, &range);
        TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        ns.pendingMvClear = false;
    }

    if (!f.hasPrev) {
        TransitionImage(ns.vk, cb, f.prev, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy seed{};
        seed.srcSubresource = { ns.colorIn.aspect(), 0, 0, 1 };
        seed.dstSubresource = { f.prev.aspect(), 0, 0, 1 };
        seed.extent = { ns.colorIn.width, ns.colorIn.height, 1 };
        vkCmdCopyImage(cb, ns.colorIn.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       f.prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &seed);
        if (!SubmitAndWait(ns.vk, cb)) return false;
        f.hasPrev = true;
        return true;
    }

    {
        VkAccessFlags currSrcA; VkPipelineStageFlags currSrcS;
        SrcAccessForLayout(f.curr.layout, &currSrcA, &currSrcS);
        TransitionImage(ns.vk, cb, f.curr, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        currSrcA, VK_ACCESS_TRANSFER_WRITE_BIT, currSrcS,
                        VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy copy{};
        copy.srcSubresource = { ns.colorIn.aspect(), 0, 0, 1 };
        copy.dstSubresource = { f.curr.aspect(), 0, 0, 1 };
        copy.extent = { ns.colorIn.width, ns.colorIn.height, 1 };
        vkCmdCopyImage(cb, ns.colorIn.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       f.curr.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }

    ResetFlowTimestampQueries(ns.vk, cb);

    {
        VkAccessFlags prevSrcA; VkPipelineStageFlags prevSrcS;
        SrcAccessForLayout(f.prev.layout, &prevSrcA, &prevSrcS);
        TransitionImage2(ns.vk, cb, f.prev, VK_IMAGE_LAYOUT_GENERAL,
                         prevSrcA, VK_ACCESS_2_OPTICAL_FLOW_READ_BIT_NV,
                         prevSrcS, VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV);
    }
    TransitionImage2(ns.vk, cb, f.curr, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_OPTICAL_FLOW_READ_BIT_NV,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV);
    TransitionImage2(ns.vk, cb, f.out, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_ACCESS_2_OPTICAL_FLOW_WRITE_BIT_NV,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV);

    WriteFlowTimestampBegin(ns.vk, cb);
    const int prepFence = SubmitAsync(ns.vk, cb, ns.vk.queue, 0, nullptr,
                                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                      async ? ns.vk.semPrep : nullptr);
    if (prepFence < 0) return false;
    if (!async && !WaitFence(ns.vk, prepFence)) return false;

    // ---- NVOF execute on the dedicated optical-flow queue (no CPU wait) ----
    if (!BeginCmd(ns.vk.cmdFlow)) { WaitFence(ns.vk, prepFence); return false; }
    VkCommandBuffer fcb = ns.vk.cmdFlow;
    VkOpticalFlowExecuteInfoNV exec{};
    exec.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_EXECUTE_INFO_NV;
    vkCmdOpticalFlowExecuteNV(fcb, f.session, &exec);
    // TOP_OF_PIPE: the wait must cover every command in this buffer (the NVOF
    // session reads its inputs through driver-private stages). ALL_COMMANDS is
    // invalid in pWaitDstStageMask on the optical-flow-only queue (VUID-00066)
    // and the driver silently drops it; TOP_OF_PIPE releases only after the
    // signaling submit's full first sync scope, ordering everything.
    const int flowFence = SubmitAsync(ns.vk, fcb, ns.vk.opticalQueue,
                                      async ? 1u : 0u, async ? &ns.vk.semPrep : nullptr,
                                      VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV,
                                      async ? ns.vk.semFlow : nullptr);
    if (flowFence < 0) { WaitFence(ns.vk, prepFence); return false; }
    if (!async && !WaitFence(ns.vk, flowFence)) { WaitFence(ns.vk, prepFence); return false; }

    // ---- cmdPost (graphics): harvest flow + GPU deadzone pass ----
    if (!BeginCmd(ns.vk.cmdFlowPost)) {
        WaitFence(ns.vk, prepFence); WaitFence(ns.vk, flowFence);
        return false;
    }
    cb = ns.vk.cmdFlowPost;
    WriteFlowTimestampEnd(ns.vk, cb);
    CopyFlowTimestampResults(ns.vk, cb);

    // The compute pass reads the raw NVOF texels in-place through the
    // R16G16_UINT view, decodes, deadzone-clamps and upscales straight into
    // the MVec resource. No host readback, no image->image bit copy.
    TransitionImage2(ns.vk, cb, f.out, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_2_OPTICAL_FLOW_WRITE_BIT_NV, VK_ACCESS_2_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    TransitionImage2(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_2_SHADER_READ_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, f.mvPipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ns.vk.mvPipeLayout,
                            0, 1, &f.mvSet, 0, nullptr);
    vkCmdDispatch(cb, (ns.mv.width + 7) / 8, (ns.mv.height + 7) / 8, 1);
    TransitionImage2(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);

    TransitionImage2(ns.vk, cb, f.curr, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_2_OPTICAL_FLOW_READ_BIT_NV, VK_ACCESS_2_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV, VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    TransitionImage2(ns.vk, cb, f.prev, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_ACCESS_2_OPTICAL_FLOW_READ_BIT_NV, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_OPTICAL_FLOW_BIT_NV, VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    {
        VkImageCopy copy{};
        copy.srcSubresource = { f.curr.aspect(), 0, 0, 1 };
        copy.dstSubresource = { f.prev.aspect(), 0, 0, 1 };
        copy.extent = { f.curr.width, f.curr.height, 1 };
        vkCmdCopyImage(cb, f.curr.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       f.prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }

    const int postFence = SubmitAsync(ns.vk, cb, ns.vk.queue,
                                      async ? 1u : 0u, async ? &ns.vk.semFlow : nullptr,
                                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, nullptr);
    if (postFence < 0) {
        WaitFence(ns.vk, prepFence); WaitFence(ns.vk, flowFence);
        return false;
    }
    // Single host stall for the whole flow stage: prep/flow/post are chained by
    // semaphores, so waiting on the last fence covers all three. The prep/flow
    // fences must still be reset here: the ring reuses slots, and an unreset
    // signaled fence would make a later WaitFence return before its work ran.
    if (!WaitFence(ns.vk, postFence)) { WaitFence(ns.vk, prepFence); WaitFence(ns.vk, flowFence); return false; }
    if (async) { WaitFence(ns.vk, prepFence); WaitFence(ns.vk, flowFence); }

    if (!f.loggedFirstFlow) {
        f.loggedFirstFlow = true;
        Log("[mvec] first optical-flow pass completed");
    }
    if (TimeEnabled()) {
        const double flowMs = ReadFlowTimestampMs(ns.vk);
        static int flowFrame = 0;
        if (++flowFrame % TimeInterval() == 0) {
            if (flowMs >= 0.0) {
                Log("[time] flow_gpu=%.2f ms", flowMs);
                if (flowMs > 2.0) Log("[mvec] warning flow_gpu=%.2f ms exceeds 2ms target", flowMs);
            } else if (ns.vk.flowQueryAvailable && ns.vk.queryMap) {
                const uint64_t* q = (const uint64_t*)ns.vk.queryMap;
                Log("[time] flow_gpu unavailable q0=%llu q1=%llu period=%.3f",
                    (unsigned long long)q[0], (unsigned long long)q[1], ns.vk.timestampPeriod);
            }
        }
    }
    if (DebugMVecEnabled()) {
        static int dbgFrame = 0;
        if (dbgFrame < 5) {
            ++dbgFrame;
            LogFlowStats(ns);
        }
    }

    if (!f.gpuConvertChecked) {
        f.gpuConvertChecked = true;
        if (DebugMVecEnabled() && !MVecFiniteCheck(ns)) {
            Log("[mvec] GPU deadzone pass produced invalid MVec, disabling compute path");
            f.gpuCompute = false;
            if (!ForceMvShaderRead(ns)) return false;
            ns.mvecResetPending = true;
        }
    }
    if (DebugMVecEnabled()) {
        static int dbgMVec = 0;
        if (dbgMVec < 5) {
            ++dbgMVec;
            LogMVecStats(ns);
        }
    }

    return true;
}

static bool ForceMvShaderRead(NeuralState& ns) {
    if (ns.mv.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return true;
    if (!BeginCmd(ns.vk.cmdScratch)) return false;
    TransitionImage(ns.vk, ns.vk.cmdScratch, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    return SubmitAndWait(ns.vk, ns.vk.cmdScratch);
}

static bool ClearMotionVectors(NeuralState& ns) {
    if (!BeginCmd(ns.vk.cmdScratch)) return false;
    VkCommandBuffer cb = ns.vk.cmdScratch;
    VkAccessFlags srcA; VkPipelineStageFlags srcS;
    SrcAccessForLayout(ns.mv.layout, &srcA, &srcS);
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcA,
                    VK_ACCESS_TRANSFER_WRITE_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range = { ns.mv.aspect(), 0, 1, 0, 1 };
    vkCmdClearColorImage(cb, ns.mv.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    TransitionImage(ns.vk, cb, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    return SubmitAndWait(ns.vk, cb);
}

static int ReactivateMotionVectors(NeuralState& ns, uint32_t w, uint32_t h, uint32_t quality) {
    if (vkDeviceWaitIdle && vkDeviceWaitIdle(ns.vk.device) != VK_SUCCESS) {
        Log("[mvec] device wait failed during reactivation");
        return -1;
    }
    DestroyOpticalFlow(ns.vk, ns.flow);
    ns.flow.userDisabled = false;
    if (!ClearMotionVectors(ns)) {
        Log("[mvec] clear MVec failed during reactivation");
        return -1;
    }
    ns.firstFrame = true;
    ns.mvecResetPending = true;
    ns.prevLuma.clear();
    ns.lumaW = ns.lumaH = 0;
    ns.sceneCutStreak = 0;
    ns.lastResetLogged = 0xFFFFFFFFu;
    if (!SetupOpticalFlow(ns.vk, ns, w, h, quality, ns.mvecPixelSize)) {
        ns.flow.attemptedQuality = quality;
        ns.flow.userDisabled = false;
        Log("[mvec] reactivation setup failed, using zero MVec");
        return 0;
    }
    Log("[mvec] reactivated quality=%u grid=%u", quality, ns.flow.grid);
    return 1;
}

static bool DetectSceneCut(NeuralState& ns, const uint8_t* in, uint32_t w, uint32_t h, uint32_t fmt,
                           bool pipelined) {
    static const bool enabled = [] {
        const char* p = getenv("DLSSNR_SCENE_CUT");
        return !p || p[0] != '0';
    }();
    static const int threshold = [] {
        const char* p = getenv("DLSSNR_SCENE_CUT_THRESHOLD");
        int v = p && *p ? atoi(p) : 55;
        return v > 0 ? v : 55;
    }();
    if (!enabled || !in || !w || !h) return false;

    const uint32_t gw = w < 64 ? w : 64;
    const uint32_t gh = h < 36 ? h : 36;
    const size_t n = size_t(gw) * gh;
    bool sizeChanged = ns.prevLuma.size() != n || ns.lumaW != gw || ns.lumaH != gh;
    if (sizeChanged) {
        ns.prevLuma.assign(n, 0);
        ns.lumaW = gw; ns.lumaH = gh;
        ns.sceneCutStreak = 0;
    }

    uint64_t sum = 0;
    for (uint32_t y = 0; y < gh; ++y) {
        uint32_t py = uint32_t((uint64_t(y) * h + gh / 2) / gh);
        for (uint32_t x = 0; x < gw; ++x) {
            uint32_t px = uint32_t((uint64_t(x) * w + gw / 2) / gw);
            const uint8_t* p = in + (size_t(py) * w + px) * 4;
            uint32_t r = fmt == 0 ? p[2] : p[0];
            uint32_t g = fmt == 0 ? p[1] : p[1];
            uint32_t b = fmt == 0 ? p[0] : p[2];
            uint8_t luma = uint8_t((r * 77 + g * 150 + b * 29) >> 8);
            size_t idx = size_t(y) * gw + x;
            uint8_t prev = ns.prevLuma[idx];
            sum += luma > prev ? luma - prev : prev - luma;
            ns.prevLuma[idx] = luma;
        }
    }
    if (sizeChanged) return false;
    int mean = int(sum / n);

    // A cut is a frame that does not follow from the last one, not "a big difference" -- and the
    // two frames compared here need not be adjacent. Running alongside the frame, the helper sees
    // one frame per round trip, and a fast pan across that gap differs by more than the fixed
    // threshold on every frame: the detector then called a cut several times a second and each one
    // threw away the motion field and the model's history. So compare against what this scene has
    // recently been doing. A steady pan settles into a high but steady baseline and never trips; a
    // real cut is several times whatever the baseline is. The fixed threshold stays as a floor so a
    // cut in a nearly static scene is not judged against nothing. (From DLSS5VKLayer-Plus.)
    // Waiting for the model (the default), consecutive requests are consecutive frames and the
    // original fixed-threshold detector is the right one -- kept exactly as it was, so this mode
    // behaves like the original build.
    if (!pipelined) {
        if (mean >= threshold) ++ns.sceneCutStreak;
        else ns.sceneCutStreak = 0;
        const bool fixedCut = ns.sceneCutStreak >= 2;
        if (fixedCut)
            Log("[mvec] scene cut detected mean=%d threshold=%d streak=%u", mean, threshold, ns.sceneCutStreak);
        ns.cutBaseline = -1.0f;   // re-seeded if the pipelined path is turned on
        return fixedCut;
    }
    bool cut = false;
    if (ns.cutBaseline < 0.0f) {
        ns.cutBaseline = float(mean);
    } else {
        const float floorLevel = float(threshold) * 0.35f;
        const float baseline = ns.cutBaseline < floorLevel ? floorLevel : ns.cutBaseline;
        const bool over = float(mean) >= baseline * 2.5f && mean >= threshold / 2;
        if (over) ++ns.sceneCutStreak;
        else ns.sceneCutStreak = 0;
        cut = ns.sceneCutStreak >= 2;
        // The baseline follows the scene either way, more slowly while something looks like a cut,
        // so a real cut cannot raise it enough to hide the next one.
        ns.cutBaseline += (float(mean) - ns.cutBaseline) * (over ? 0.02f : 0.1f);
    }
    if (cut)
        Log("[mvec] scene cut detected mean=%d baseline=%.1f streak=%u", mean, ns.cutBaseline,
            ns.sceneCutStreak);
    return cut;
}

static NgxTuning TuningFor(const ShmHeader* h, uint32_t pass) {
    const PassTuning p = ShmResolvePass(h, pass);
    NgxTuning t;
    t.intensity = ClampF(p.intensity, 0.0f, 4.0f);
    t.localTone = ClampF(p.localTone, 0.0f, 4.0f);
    t.localStructure = ClampF(p.localStructure, 0.0f, 4.0f);
    t.skinStructure = ClampF(p.skinStructure, -1.0f, 4.0f);
    t.style = p.style;
    t.preset = p.preset;
    t.autoMask = p.autoMask ? 1u : 0u;
    return t;
}

// The helper's own video memory, for the window's "Helper VRAM" row: DXGI's per-process figure on the
// largest adapter. dxgi.dll is loaded at run time, and any failure just leaves the row empty. At most
// once a second.
static void PublishVram(ShmMap& shm) {
    if (!shm.hdr) return;
    static IDXGIAdapter3* adapter = nullptr;
    static bool tried = false;
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (tried && !adapter) return;
    if (tried && now - last < std::chrono::seconds(1)) return;
    last = now;
    if (!tried) {
        tried = true;
        HMODULE dxgi = LoadLibraryA("dxgi.dll");
        using CreateFn = HRESULT(WINAPI*)(REFIID, void**);
        auto create = dxgi ? reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")))
                           : nullptr;
        IDXGIFactory1* factory = nullptr;
        if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) return;
        SIZE_T best = 0;
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            IDXGIAdapter3* a3 = nullptr;
            if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory > best &&
                SUCCEEDED(a->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3)))) {
                if (adapter) adapter->Release();
                adapter = a3;
                best = d.DedicatedVideoMemory;
            }
            a->Release();
        }
        factory->Release();
        if (!adapter) return;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        shm.hdr->helperVramMB.store(uint32_t(info.CurrentUsage / (1024 * 1024)));
}

static void PublishStatus(ShmMap& shm, NeuralState& ns, uint32_t state) {
    if (!shm.hdr) return;
    shm.hdr->helperState.store(state);
    shm.hdr->modelUp.store(ns.ngx.ready && !ns.ngx.disabled ? 1u : 0u);
    shm.hdr->helperFeatures.store(ns.livePasses);
    ShmStore64(shm.hdr->helperFramesLo, shm.hdr->helperFramesHi, ns.evaluates);
    PublishVram(shm);
}

static float HalfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (!mant) {
            bits = sign;
        } else {
            exp = 1;
            while (!(mant & 0x400u)) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FFu;
            bits = sign | ((exp + 112u) << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

// What the model is told the motion field's numbers mean.
static void ApplyMotionScale(NgxSnippet& ngx, uint32_t mode, uint32_t w, uint32_t h) {
    float sx = 2.0f / float(w), sy = 2.0f / float(h);
    if (mode == kMVecPixels) { sx = 1.0f; sy = 1.0f; }
    else if (mode == kMVecUv01) { sx = 1.0f / float(w); sy = 1.0f / float(h); }
    NgxSetMotionScale(ngx, sx, sy);
}

static bool EnsureNeural(NeuralState& ns, ShmMap& shm, uint32_t w, uint32_t h) {
    const bool wantSdr16 = !ns.hdrBuilt && shm.hdr->sdr16Multipass.load() != 0;
    if (ns.ready && ns.w == w && ns.h == h && ns.sdr16Built == wantSdr16) return true;
    if (ns.ngx.disabled) return false;

    // Frame generation was built on the NGX session this rebuild is about to initialise again. Its next
    // evaluate after that never returns (seen twice: a stall "in frame generation: evaluate" right after
    // "neural ready" at a new size), and releasing or re-creating it hangs too. So it stops here for this
    // helper run -- the model keeps working -- and comes back when the helper is started again.
    if (ns.fgReady && !ns.fgFailed) {
        ns.fgFailed = true;
        ns.fgReady = false;
        ns.fgStale = true;
        Log("[mfg] the model is rebuilt for %ux%u, which initialises NGX again: frame generation is off until "
            "the helper restarts (it would hang on its next frame)", w, h);
    }
    if (ns.ngx.snippet) NgxReleaseAllPasses(ns.ngx, ns.vk.device);
    DestroyOpticalFlow(ns.vk, ns.flow);
    DestroyImage2D(ns.vk, ns.colorIn);
    DestroyImage2D(ns.vk, ns.colorOut);
    DestroyImage2D(ns.vk, ns.workA);
    DestroyImage2D(ns.vk, ns.workB);
    DestroyImage2D(ns.vk, ns.mv);
    DestroyImage2D(ns.vk, ns.depth);
    ns.livePasses = 0;
    std::memset(ns.passDirty, 0, sizeof(ns.passDirty));

    const VkFormat chainFmt = ns.hdrBuilt ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;

    // The passes run between these two at sixteen bits, not eight.
    //
    // BindPass ping-pongs workA and workB, so with more than one pass the picture is written and read
    // back once per pass. At eight bits that is a fresh rounding of all three channels every time,
    // and the three round independently -- so a smooth surface picks up a small hue error that the
    // next pass cannot tell from detail and therefore enhances. Three passes compounds it into
    // coloured speckle, which is why the fault appears at two passes and above and never at one, why
    // it sits on flat ground rather than edges, and why it moves colour without moving brightness.
    //
    // Sixteen-bit unorm, not float: the same [0,1] range and the same interpretation, so nothing
    // downstream has to be told about it, and the model is handed the same numbers it always was with
    // eight times the room between them. The transport stays eight-bit; the chain is brought down to
    // it once, at the end, instead of once per pass.
    const VkFormat workFmt = ns.hdrBuilt ? VK_FORMAT_R16G16B16A16_SFLOAT
                                         : wantSdr16 ? VK_FORMAT_R16G16B16A16_UNORM
                                                     : VK_FORMAT_R8G8B8A8_UNORM;
    ns.ngx.hdrActive = ns.hdrBuilt != 0;
    ns.sdr16Built = wantSdr16;
    if (!CreateImage2D(ns.vk, chainFmt, w, h, ns.colorIn) ||
        !CreateImage2D(ns.vk, chainFmt, w, h, ns.colorOut) ||
        !CreateImage2D(ns.vk, workFmt, w, h, ns.workA) ||
        !CreateImage2D(ns.vk, workFmt, w, h, ns.workB) ||
        !CreateImage2D(ns.vk, VK_FORMAT_R16G16_SFLOAT, w, h, ns.mv) ||
        !CreateImage2D(ns.vk, VK_FORMAT_R32_SFLOAT, w, h, ns.depth)) {
        Log("[helper] image creation failed at %ux%u", w, h);
        ShmStoreString(shm.hdr->helperReasonSeq, shm.hdr->helperReason, kReasonBytes,
                       "could not allocate the model's surfaces");
        return false;
    }

    // Depth stays zero: a present-time layer has none, and the model treats a flat depth buffer as
    // "no parallax to reason about" rather than as a lie about the scene.
    //
    // Motion is initialized after the first successful model frame. Some games create transient
    // probe swapchains during startup; creating an NVOF session for those rasters can race the
    // game's own Vulkan initialization on Proton-GE. The first frame already has a valid zero field,
    // and ProcessFrame enables NVOF on the following frame once this raster has proved stable.
    ns.flow.attemptedQuality = UINT32_MAX;

    std::vector<uint8_t> zeros(size_t(w) * h * 4, 0);
    if (!UploadPixels(ns.vk, ns.mv, zeros.data(), zeros.size()) ||
        !UploadPixels(ns.vk, ns.depth, zeros.data(), zeros.size())) return false;

    if (!BeginCmd(ns.vk.cmdScratch)) return false;
    TransitionImage(ns.vk, ns.vk.cmdScratch, ns.mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (ns.depth.image) {
        TransitionImage(ns.vk, ns.vk.cmdScratch, ns.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    TransitionImage(ns.vk, ns.vk.cmdScratch, ns.workA, VK_IMAGE_LAYOUT_GENERAL, 0,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    TransitionImage(ns.vk, ns.vk.cmdScratch, ns.workB, VK_IMAGE_LAYOUT_GENERAL, 0,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (!SubmitAndWait(ns.vk, ns.vk.cmdScratch)) return false;

    // Pass 0's feature is built with pass 0's tuning, here, because the model reads it at create.
    // Pass 0 is created inside NgxLoadAndInit, so its tuning has to be in the parameter block before
    // that call rather than recorded after it. Setting it afterwards is what made pass 0 always come
    // up with defaults while this side believed it had the user's values.
    NgxTuning first = TuningFor(shm.hdr, 0);

    if (!BeginCmd(ns.vk.cmdCreate)) return false;
    bool ok = NgxLoadAndInit(ns.ngx, ns.vk.instance, ns.vk.physical, ns.vk.device, w, h, ns.vk.cmdCreate, first);
    if (!SubmitAndWait(ns.vk, ns.vk.cmdCreate) || !ok) {
        if (ns.hdrBuilt) {
            // The float contract was refused. That is the model saying no, not the model being
            // dead: drop back to 8-bit and let the next frame rebuild everything the SDR way.
            Log("[helper] model refused the float16 contract at %ux%u; falling back to 8-bit", w, h);
            ns.hdrRejected = true;
            ns.hdrBuilt = 0;
            ns.ngx.hdrActive = false;
            if (ns.vk.dmaBuf) {
                EnsureProxyOut(ns.vk, shm.hdr, w, h, VK_FORMAT_R8G8B8A8_UNORM);
                EnsureAnswerOut(ns.vk, shm.hdr, w, h, VK_FORMAT_R8G8B8A8_UNORM);
            }
            shm.hdr->proxyFormat.store(kProxyRgba8);
            ShmStoreString(shm.hdr->helperReasonSeq, shm.hdr->helperReason, kReasonBytes,
                           "model refused float input; 8-bit proxy in use");
            return false;
        }
        Log("[helper] snippet init/create failed at %ux%u", w, h);
        ShmStoreString(shm.hdr->helperReasonSeq, shm.hdr->helperReason, kReasonBytes,
                       "the model would not initialise; see the helper log");
        ns.ngx.disabled = true;
        PublishStatus(shm, ns, kHelperModelFailed);
        return false;
    }

    ns.tuning[0] = first;
    ns.lastSeenTuning[0] = first;
    ns.passNeedsReset[0] = true;
    ns.livePasses = 1;
    ns.w = w;
    ns.h = h;
    ns.ready = true;
    ns.tuningChangedMs = NowMs();
    ns.buildAfterMs = NowMs() + shm.hdr->rebuildSettleMs.load();

    // The motion field's units go with the field, so they are set as soon as there is a feature to
    // tell. The per-pass resource binding happens in BindPass; this is the part that does not change
    // between passes.
    ApplyMotionScale(ns.ngx, ns.mvecScaleMode, w, h);
    ns.appliedMvecScaleMode = ns.mvecScaleMode;
    ns.firstFrame = true;
    ns.prevLuma.clear();
    ns.lumaW = ns.lumaH = 0;
    Log("[helper] neural ready %ux%u", w, h);
    ShmStoreString(shm.hdr->helperReasonSeq, shm.hdr->helperReason, kReasonBytes, "");
    PublishStatus(shm, ns, kHelperRunning);
    return true;
}

// Bind one pass's input and output. The proxy the layer sent is read by pass 0 and never written by
// the chain, so what the composition later differences against is the whole chain's edit rather than
// the last pass's edit against the one before it.
static void BindPass(NeuralState& ns, uint32_t pass, GpuImage*& in, GpuImage*& out) {
    if (pass == 0) {
        in = &ns.colorIn;
        out = &ns.workA;
    } else if (pass % 2 == 1) {
        in = &ns.workA;
        out = &ns.workB;
    } else {
        in = &ns.workB;
        out = &ns.workA;
    }
}

static void FillResource(NVSDK_NGX_Resource_VK& r, GpuImage& img, bool rw) {
    r = {};
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGE_VIEW;
    r.ReadWrite = rw;
    r.Resource.ImageViewInfo.ImageView = img.view;
    r.Resource.ImageViewInfo.Image = img.image;
    r.Resource.ImageViewInfo.SubresourceRange = { img.aspect(), 0, 1, 0, 1 };
    r.Resource.ImageViewInfo.Format = img.format;
    r.Resource.ImageViewInfo.Width = img.width;
    r.Resource.ImageViewInfo.Height = img.height;
}

// ---------------------------------------------------------------------------
// Frame warp: NVIDIA Latewarp (Reflex 2 Frame Warp) on each answer -- the window's Frame Warp switch, or
// DLSSNR_LATEWARP=1 at the helper's start
// ---------------------------------------------------------------------------
// Each answer is warped with the user's own nvngx_latewarp.dll by the mouse turn since the game read the mouse
// for that frame: the layer stamps the mouse totals of that moment with the frame, its mouse thread keeps the
// newest totals in the header, and the difference is a yaw and a pitch. The game's camera is not known, so the
// drawn camera is the identity, the target is it turned, the projection comes from an assumed field of view
// (DLSSNR_LATEWARP_FOV, default 90 degrees across), and the depth is flat (far): a pure turn moves every pixel
// the same way whatever its depth, so for turns that is exact. Moving sideways is not corrected.
// The turn per mouse count is Frame Warp's "pixels per mouse count" (at 1920 wide; DLSSNR_LATEWARP_GAIN
// overrides), the field of view its own row (DLSSNR_LATEWARP_FOV overrides). The HUD corners it keeps still go
// in as NVIDIA's no-warp mask (DLSSNR_LATEWARP_HUD=0 warps them too).
struct LatewarpRun {
    NgxSnippet s;
    GpuImage out, depth, mask;
    VkBuffer maskBuf = VK_NULL_HANDLE;
    VkDeviceMemory maskMem = VK_NULL_HANDLE;
    void* maskMap = nullptr;
    uint32_t w = 0, h = 0, maskKey = 0xFFFFFFFFu, frameId = 0, fails = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    bool built = false, failed = false, hasMask = false;
    double logMs = 0.0, msSum = 0.0, degMax = 0.0;
    uint32_t n = 0, still = 0, cut = 0, paused = 0;
};
static LatewarpRun g_lw;

static double LwEnv(const char* name, double def, double lo, double hi) {
    const char* e = getenv(name);
    if (!e || !*e) return def;
    const double v = atof(e);
    return v >= lo && v <= hi ? v : def;
}

static bool LatewarpForced() {
    static const bool v = [] {
        const char* e = getenv("DLSSNR_LATEWARP");
        return e && e[0] == '1';
    }();
    return v;
}

// On: the window's switch, or DLSSNR_LATEWARP=1.
static bool LatewarpWanted(ShmHeader* hdr) { return LatewarpForced() || (hdr && hdr->warpOn.load() != 0); }

// The field of view: the window's row, else 90; DLSSNR_LATEWARP_FOV overrides.
static double LatewarpFov(ShmHeader* hdr) {
    const uint32_t set = hdr ? hdr->warpFovDeg.load() : 0u;
    return LwEnv("DLSSNR_LATEWARP_FOV", set >= 20 && set <= 170 ? double(set) : 90.0, 20.0, 170.0);
}

// Row-major 4x4, row vectors (p' = p * M), as the add-on passes them.
static void LwMul(const float a[16], const float b[16], float o[16]) {
    float t[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float v = 0.0f;
            for (int k = 0; k < 4; ++k) v += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = v;
        }
    std::memcpy(o, t, sizeof(t));
}

static bool LwInvert(const float m[16], float o[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        if (p != c)
            for (int k = 0; k < 8; ++k) std::swap(a[p][k], a[c][k]);
        const double d = a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] /= d;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) o[r * 4 + c] = float(a[r][c + 4]);
    return true;
}

// The no-warp mask from Frame Warp's HUD corners: R8, 255 inside a kept corner. Rebuilt when they change.
static void LatewarpMask(NeuralState& ns, ShmHeader* hdr, VkCommandBuffer cb) {
    LatewarpRun& L = g_lw;
    const bool on = LwEnv("DLSSNR_LATEWARP_HUD", 1.0, 0.0, 1.0) != 0.0;
    const uint32_t tl = hdr->warpHudTopLeft.load(), tr = hdr->warpHudTopRight.load();
    const uint32_t bl = hdr->warpHudBottomLeft.load(), br = hdr->warpHudBottomRight.load();
    const uint32_t wp = std::min(50u, std::max(1u, hdr->warpHudWidthPct.load()));
    const uint32_t hp = std::min(50u, std::max(1u, hdr->warpHudHeightPct.load()));
    const uint32_t key = on ? (tl | tr << 1 | bl << 2 | br << 3 | wp << 4 | hp << 12) : 0u;
    if (key == L.maskKey) return;
    L.maskKey = key;
    L.hasMask = key != 0 && (tl | tr | bl | br) != 0 && L.maskMap && L.mask.image;
    if (!L.hasMask) return;
    auto* px = static_cast<uint8_t*>(L.maskMap);
    std::memset(px, 0, size_t(L.w) * L.h);
    const uint32_t cw = L.w * wp / 100, ch = L.h * hp / 100;
    auto fill = [&](bool want, uint32_t x0, uint32_t y0) {
        if (!want) return;
        for (uint32_t y = y0; y < y0 + ch && y < L.h; ++y) std::memset(px + size_t(y) * L.w + x0, 255, cw);
    };
    fill(tl, 0, 0);
    fill(tr, L.w - cw, 0);
    fill(bl, 0, L.h - ch);
    fill(br, L.w - cw, L.h - ch);
    TransitionImage(ns.vk, cb, L.mask, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {L.w, L.h, 1};
    vkCmdCopyBufferToImage(cb, L.maskBuf, L.mask.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    Log("[latewarp] HUD mask: corners %s%s%s%s, %u%% x %u%%", tl ? "TL " : "", tr ? "TR " : "", bl ? "BL " : "",
        br ? "BR " : "", wp, hp);
}

static void LatewarpFree(NeuralState& ns) {
    LatewarpRun& L = g_lw;
    for (GpuImage* img : {&L.out, &L.depth, &L.mask})
        if (img->image) DestroyImage2D(ns.vk, *img);
    if (L.maskBuf) vkDestroyBuffer(ns.vk.device, L.maskBuf, nullptr);
    if (L.maskMem) vkFreeMemory(ns.vk.device, L.maskMem, nullptr);
    L.maskBuf = VK_NULL_HANDLE;
    L.maskMem = VK_NULL_HANDLE;
    L.maskMap = nullptr;
}

// Builds (or rebuilds at a new size) the feature and its images. False = latewarp is off for this run.
static bool LatewarpBuild(NeuralState& ns, ShmHeader* hdr, uint32_t w, uint32_t h, VkFormat fmt) {
    LatewarpRun& L = g_lw;
    if (L.built && L.w == w && L.h == h && L.fmt == fmt) return true;
    vkDeviceWaitIdle(ns.vk.device);
    LatewarpFree(ns);
    L.w = w;
    L.h = h;
    L.fmt = fmt;
    L.maskKey = 0xFFFFFFFFu;
    bool ok = CreateImage2D(ns.vk, fmt, w, h, L.out) && CreateImage2D(ns.vk, VK_FORMAT_R32_SFLOAT, w, h, L.depth);
    if (ok && CreateImage2DUsage(ns.vk, VK_FORMAT_R8_UNORM, w, h,
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_STORAGE_BIT,
                                 L.mask)) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = VkDeviceSize(w) * h;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VkMemoryRequirements req{};
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        if (vkCreateBuffer(ns.vk.device, &bci, nullptr, &L.maskBuf) == VK_SUCCESS) {
            vkGetBufferMemoryRequirements(ns.vk.device, L.maskBuf, &req);
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = FindHostMemoryType(ns.vk, req.memoryTypeBits, true);
            if (mai.memoryTypeIndex == UINT32_MAX ||
                vkAllocateMemory(ns.vk.device, &mai, nullptr, &L.maskMem) != VK_SUCCESS ||
                vkBindBufferMemory(ns.vk.device, L.maskBuf, L.maskMem, 0) != VK_SUCCESS ||
                vkMapMemory(ns.vk.device, L.maskMem, 0, VK_WHOLE_SIZE, 0, &L.maskMap) != VK_SUCCESS)
                L.maskMap = nullptr;
        }
    }
    if (!ok || !BeginCmd(ns.vk.cmdCreate)) {
        Log("[latewarp] could not make its images at %ux%u; off for this run", w, h);
        L.failed = true;
        return false;
    }
    // The flat depth: the far plane (1.0, not inverted).
    const VkClearColorValue farDepth{{1.0f, 0.0f, 0.0f, 0.0f}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    TransitionImage(ns.vk, ns.vk.cmdCreate, L.depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdClearColorImage(ns.vk.cmdCreate, L.depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &farDepth, 1, &range);
    TransitionImage(ns.vk, ns.vk.cmdCreate, L.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (L.mask.image) {
        const VkClearColorValue zero{};
        TransitionImage(ns.vk, ns.vk.cmdCreate, L.mask, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdClearColorImage(ns.vk.cmdCreate, L.mask.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    }
    bool made;
    if (!L.s.snippet) {
        L.s.snippetName = L"nvngx_latewarp.dll";
        L.s.featureId = 15;
        NgxTuning t{};
        made = NgxLoadAndInit(L.s, ns.vk.instance, ns.vk.physical, ns.vk.device, w, h, ns.vk.cmdCreate, t);
    } else {
        NgxReleasePass(L.s, 0, ns.vk.device);
        L.s.disabled = false;
        made = NgxCreatePass(L.s, 0, w, h, ns.vk.cmdCreate);
    }
    const bool submitted = SubmitAndWait(ns.vk, ns.vk.cmdCreate);
    L.built = made && submitted && L.s.features[0];
    Log("[latewarp] %s at %ux%u (format %d, field of view %.0f deg, gain from %s)",
        L.built ? "ready" : "could not be built; off for this run", w, h, int(fmt),
        LatewarpFov(hdr),
        getenv("DLSSNR_LATEWARP_GAIN") ? "DLSSNR_LATEWARP_GAIN" : "Frame Warp's pixels per mouse count");
    if (!L.built) L.failed = true;
    return L.built;
}

// Warps `frame` (the finished answer, w x h) in place. Never fails the frame: anything wrong leaves it as it is.
static void LatewarpStep(NeuralState& ns, ShmHeader* hdr, GpuImage& frame, uint32_t w, uint32_t h) {
    LatewarpRun& L = g_lw;
    if (L.failed) {
        hdr->latewarpState.store(2);
        return;
    }
    if (hdr->frameMouseValid.load() != 1) {
        hdr->latewarpState.store(4);
        return;
    }
    if (hdr->mouseCursorShown.load() == 1) {
        hdr->latewarpState.store(3);
        ++L.paused;
        return;
    }
    if (!LatewarpBuild(ns, hdr, w, h, frame.format)) {
        hdr->latewarpState.store(2);
        return;
    }
    const double t0 = NowMs();
    // The turn since the game read the mouse for this frame, in counts (the totals are x16 and wrap).
    const double cx = double(int32_t(hdr->mouseX16.load() - hdr->frameMouseX16.load())) / 16.0;
    const double cy = double(int32_t(hdr->mouseY16.load() - hdr->frameMouseY16.load())) / 16.0;
    float gainBits = BitsToFloat(hdr->warpGainBits.load());
    const double gain = LwEnv("DLSSNR_LATEWARP_GAIN", gainBits > 0.0f && gainBits <= 100.0f ? gainBits : 0.25, 0.001, 100.0);
    const double fov = LatewarpFov(hdr) * 3.14159265358979 / 180.0;
    const double invY = LwEnv("DLSSNR_WARP_INVERT_Y", 0.0, 0.0, 1.0) != 0.0 ? -1.0 : 1.0;
    const double focal = 960.0 / std::tan(fov * 0.5);  // pixels, at 1920 wide
    const double yaw = std::atan(cx * gain / focal);   // right: positive
    const double pitch = std::atan(cy * gain * invY / focal);  // down: positive
    hdr->latewarpState.store(1);
    hdr->latewarpYawBits.store(FloatToBits(float(yaw * 180.0 / 3.14159265358979)));
    if (std::fabs(yaw) < 1e-5 && std::fabs(pitch) < 1e-5) {
        ++L.still;
        hdr->latewarpMsBits.store(FloatToBits(0.0f));
        return;
    }
    if (std::hypot(yaw, pitch) > 0.6) {  // a cut or a flick: not something to warp
        ++L.cut;
        return;
    }

    // The camera. Left-handed view space (x right, y up, z ahead), row vectors.
    const float xs = float(1.0 / std::tan(fov * 0.5)), ys = xs * float(w) / float(h);
    const float zn = 0.1f, zf = 1000.0f;
    const float proj[16] = {xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, zf / (zf - zn), 1, 0, 0, -zn * zf / (zf - zn), 0};
    const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // The turned camera's axes in world space: yaw about up, then pitch about its right.
    const double sy = std::sin(yaw), cyw = std::cos(yaw), sp = std::sin(pitch), cp = std::cos(pitch);
    const double r[3] = {cyw, 0.0, -sy};
    const double f0[3] = {sy, 0.0, cyw};
    const double u0[3] = {0.0, 1.0, 0.0};
    double f[3], u[3];
    for (int i = 0; i < 3; ++i) {
        f[i] = f0[i] * cp - u0[i] * sp;
        u[i] = u0[i] * cp + f0[i] * sp;
    }
    // World to view: the axes as columns.
    float view[16] = {};
    for (int i = 0; i < 3; ++i) {
        view[i * 4 + 0] = float(r[i]);
        view[i * 4 + 1] = float(u[i]);
        view[i * 4 + 2] = float(f[i]);
    }
    view[15] = 1.0f;
    // Target clip -> drawn clip: inverse(P) * inverse(target view) * drawn view (identity) * P; and its inverse.
    float block[32], invP[16], invV[16], m[16];
    if (!LwInvert(proj, invP) || !LwInvert(view, invV)) return;
    LwMul(invP, invV, m);
    LwMul(m, proj, block);
    if (!LwInvert(block, block + 16)) return;

    VkCommandBuffer cb = ns.vk.cmdEval;
    if (!BeginCmd(cb)) return;
    LatewarpMask(ns, hdr, cb);
    VkAccessFlags srcA;
    VkPipelineStageFlags srcS;
    SrcAccessForLayout(frame.layout, &srcA, &srcS);
    TransitionImage(ns.vk, cb, frame, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, srcA, VK_ACCESS_SHADER_READ_BIT, srcS,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    TransitionImage(ns.vk, cb, L.out, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (L.hasMask)
        TransitionImage(ns.vk, cb, L.mask, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    NVSDK_NGX_Resource_VK rc{}, rd{}, ro{}, rm{};
    FillResource(rc, frame, false);
    FillResource(rd, L.depth, false);
    FillResource(ro, L.out, true);
    if (L.hasMask) FillResource(rm, L.mask, false);
    const bool ok = NgxLatewarpEvaluate(L.s, cb, rc, rd, ro, L.hasMask ? &rm : nullptr, ident, proj, view, proj, block,
                                        false, w, h, ++L.frameId);
    if (ok) {
        // The warped picture back into the answer.
        TransitionImage(ns.vk, cb, L.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        TransitionImage(ns.vk, cb, frame, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {w, h, 1};
        vkCmdCopyImage(cb, L.out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }
    // Submitted either way: the layout changes above are recorded and must happen.
    const bool done = SubmitAndWait(ns.vk, cb);
    const double ms = NowMs() - t0;
    if (!ok || !done) {
        if (++L.fails >= 3) {
            Log("[latewarp] evaluate refused %u times in a row; off for this run", L.fails);
            L.failed = true;
            hdr->latewarpState.store(2);
        }
        return;
    }
    L.fails = 0;
    hdr->latewarpMsBits.store(FloatToBits(float(ms)));
    ++L.n;
    L.msSum += ms;
    L.degMax = std::max(L.degMax, std::hypot(yaw, pitch) * 180.0 / 3.14159265358979);
    const double now = NowMs();
    if (L.logMs == 0.0) L.logMs = now;
    if (now - L.logMs >= 5000.0) {
        Log("[latewarp] last %.0f s: %u warped (avg %.2f ms, largest turn %.2f deg), %u still, %u cuts, %u paused",
            (now - L.logMs) / 1000.0, L.n, L.n ? L.msSum / L.n : 0.0, L.degMax, L.still, L.cut, L.paused);
        L.logMs = now;
        L.n = L.still = L.cut = L.paused = 0;
        L.msSum = L.degMax = 0.0;
    }
}

// Bring the built features into line with what the header asks for.
//
// A retuned pass is replaced on its own -- retuning pass 2 no longer tears down passes 0 and 1 --
// and it keeps answering with the tuning it was built with until the replacement is ready, so a
// slider change is a swap inside one frame rather than a gap in the chain. Builds are spaced by the
// header's rebuildSettleMs rather than done back to back: NGX creation is expensive and back-to-back
// creation exhausts the driver's latches, after which the model stops answering until the process
// restarts. A spacing of 0 means no wait at all -- everything pending is built within this call.
static void MaintainPasses(NeuralState& ns, ShmMap& shm, uint32_t wanted) {
    if (!ns.ready || ns.ngx.disabled) return;

    const uint32_t spacing = shm.hdr->rebuildSettleMs.load();
    const double now = NowMs();

    // Has anything the model latches at creation changed?
    //
    // Compared by value rather than by watching tuningSeq. The sequence is a hint, not the truth: a
    // header reset returns it to zero while this process still remembers a larger number, and the
    // change that follows then looks like no change at all. Seven atomic loads per live pass per
    // frame is nothing next to a control that silently stops working. Every new value re-arms the
    // wait, so dragging a slider debounces rather than rebuilding at each tick.
    auto scanDirty = [&]() -> int {
        int first = -1;
        for (uint32_t i = 0; i < ns.livePasses; ++i) {
            const NgxTuning t = TuningFor(shm.hdr, i);
            if (!(t == ns.lastSeenTuning[i])) { ns.lastSeenTuning[i] = t; ns.tuningChangedMs = now; }
            ns.passDirty[i] = !(t == ns.tuning[i]);
            if (ns.passDirty[i] && first < 0) first = (int)i;
        }
        return first;
    };

    // With a spacing set, the buildAfterMs gate lets exactly one action through per call; with 0,
    // every pending action runs here in order.
    for (uint32_t guard = 0; guard < 2 * kMaxPasses; ++guard) {
        const int dirty = scanDirty();

        if (wanted < ns.livePasses) {
            vkDeviceWaitIdle(ns.vk.device);
            for (uint32_t i = wanted; i < ns.livePasses; ++i) {
                NgxReleasePass(ns.ngx, i, ns.vk.device);
                ns.passDirty[i] = false;
            }
            ns.livePasses = wanted;
            ns.buildAfterMs = now + spacing;
            continue;
        }

        if (now - ns.tuningChangedMs < (double)spacing || now < ns.buildAfterMs) break;

        if (dirty >= 0) {
            const uint32_t pass = (uint32_t)dirty;
            Log("[helper] pass %u retuned; rebuilding it (spacing %u ms)", pass, spacing);
            vkDeviceWaitIdle(ns.vk.device);
            NgxReleasePass(ns.ngx, pass, ns.vk.device);
            const NgxTuning t = TuningFor(shm.hdr, pass);
            NgxSetCreateTuning(ns.ngx, t);
            if (BeginCmd(ns.vk.cmdCreate)) {
                const bool built = NgxCreatePass(ns.ngx, pass, ns.w, ns.h, ns.vk.cmdCreate);
                SubmitAndWait(ns.vk, ns.vk.cmdCreate);
                if (built) {
                    ns.tuning[pass] = t;
                    ns.lastSeenTuning[pass] = t;
                    ns.passDirty[pass] = false;
                    ns.passNeedsReset[pass] = true;
                } else {
                    // The chain skips the hole and the next settle retries the build.
                    Log("[helper] pass %u rebuild failed; skipping it until it builds", pass);
                }
            }
            ns.buildAfterMs = now + spacing;
            continue;
        }

        // Frames where nothing is built fail open: the layer presents the game's own frame, which is
        // the right answer while the model has no feature to answer with.
        if (wanted > ns.livePasses) {
            const uint32_t pass = ns.livePasses;
            const NgxTuning t = TuningFor(shm.hdr, pass);
            NgxSetCreateTuning(ns.ngx, t);
            if (!BeginCmd(ns.vk.cmdCreate)) return;
            const bool built = NgxCreatePass(ns.ngx, pass, ns.w, ns.h, ns.vk.cmdCreate);
            SubmitAndWait(ns.vk, ns.vk.cmdCreate);
            if (built) {
                ns.tuning[pass] = t;
                ns.lastSeenTuning[pass] = t;
                ns.passNeedsReset[pass] = true;
                ns.livePasses = pass + 1;
            } else {
                // A later pass failing is a ceiling, not a fault: the chain simply runs at what fits.
                Log("[helper] pass %u would not build; holding the chain at %u", pass, ns.livePasses);
                shm.hdr->helperPassCeiling.store(ns.livePasses);
                ns.buildAfterMs = now + spacing;
                break;
            }
            ns.buildAfterMs = now + spacing;
            continue;
        }

        break;
    }
}

// The first field of /proc/self/stat is the kernel's pid for this process -- the number /proc is
// keyed by, which is what the layer needs to open an exported fd. Wine's Z: drive is the host's
// root, so the file is reachable through the ordinary file API.
static uint32_t ReadLinuxPid() {
    HANDLE h = CreateFileA("Z:\\proc\\self\\stat", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[256];
    DWORD got = 0;
    const bool ok = ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr) && got > 0;
    CloseHandle(h);
    if (!ok) return 0;
    buf[got] = '\0';
    return (uint32_t)strtoul(buf, nullptr, 10);
}

// ── frame generation test ──────────────────────────────────────────────────────────────────────
// DLSSNR_MFG=1 runs NVIDIA's frame generation model (nvngx_dlssg.dll, feature 11) between each answer
// and the one before it, then checks what came out: the log says how much of the generated picture is
// non-zero, and three samples are written next to the helper log (two real frames and the generated
// one between them) as binary PPM, which any image viewer opens. Nothing generated is presented yet;
// this is the step that says whether the model produces frames at all through this helper.
// The header, for the user's frame generation switch (fgMode). Set once the mapping is open.
static ShmHeader* g_fgHdr = nullptr;

static bool MfgEnvOn() {
    static const bool on = [] {
        const char* v = getenv("DLSSNR_MFG");
        return v && *v == '1';
    }();
    return on;
}

// DLSSNR_MFG=1 at start, or fgMode set later (GUI / dlssnr-shmctl set fgmode 1).
static bool MfgEnabled() {
    return MfgEnvOn() || (g_fgHdr && g_fgHdr->fgMode.load() >= 1);
}

// The highest frame generation mode: 5 generated frames per real one (6x), NVIDIA's own ceiling.
static constexpr uint32_t kMaxFgMode = 5;

// Generated frames per real pair the user asks for: fgMode (1 = 2x ... 5 = 6x), at least 1.
// With frame generation off: the last mode that was on (fgLastOn), so turning it on later needs no restart.
static uint32_t MfgWantedFrames() {
    if (!g_fgHdr) return 1u;
    uint32_t m = g_fgHdr->fgMode.load();
    if (m >= 1 && m <= kMaxFgMode && g_fgHdr->fgLastOn.load() != m) g_fgHdr->fgLastOn.store(m);
    if (m < 1) m = g_fgHdr->fgLastOn.load();
    // A streaming app: no more than the monitor shows (the layer's fgCap).
    const uint32_t cap = g_fgHdr->fgCap.load();
    if (cap >= 1 && m > cap) m = cap;
    return m < 1 ? 1u : (m > kMaxFgMode ? kMaxFgMode : m);
}

// Where the samples go: the helper log's folder, as the Wine path of the Linux one.
static std::string MfgDumpPath(const char* name) {
    const char* log = getenv("DLSSNR_LOG");
    std::string dir = (log && *log) ? std::string(log) : std::string();
    // Native Windows: the log's own folder, or %LOCALAPPDATA%\dlssnr where the log goes by default.
    if (!dlssnr::IsWine()) {
        const size_t bs = dir.find_last_of("\\/");
        if (bs != std::string::npos) return dir.substr(0, bs) + "\\" + name;
        const char* local = getenv("LOCALAPPDATA");
        return std::string(local ? local : ".") + "\\dlssnr\\" + name;
    }
    const size_t slash = dir.find_last_of('/');
    dir = slash == std::string::npos ? std::string("/tmp") : dir.substr(0, slash);
    std::string out = "Z:";
    for (char c : dir) out += (c == '/') ? '\\' : c;
    return out + "\\" + name;
}

// Copies an RGBA8 image into a host buffer of its own (never the transport's staging or the shared
// region the layer reads), and returns a pointer to the pixels, tightly packed.
static const uint8_t* MfgReadback(NeuralState& ns, GpuImage& img, uint32_t w, uint32_t h) {
    w = std::min(w, img.width);
    h = std::min(h, img.height);
    const size_t bytes = size_t(w) * h * 4;
    if (bytes > ns.fgDumpSize) {
        if (ns.fgDumpBuf) vkDestroyBuffer(ns.vk.device, ns.fgDumpBuf, nullptr);
        if (ns.fgDumpMem) vkFreeMemory(ns.vk.device, ns.fgDumpMem, nullptr);
        ns.fgDumpBuf = VK_NULL_HANDLE;
        ns.fgDumpMem = VK_NULL_HANDLE;
        ns.fgDumpMap = nullptr;
        ns.fgDumpSize = 0;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(ns.vk.device, &bci, nullptr, &ns.fgDumpBuf) != VK_SUCCESS) return nullptr;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(ns.vk.device, ns.fgDumpBuf, &req);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = FindHostMemoryType(ns.vk, req.memoryTypeBits, true);
        if (mai.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(ns.vk.device, &mai, nullptr, &ns.fgDumpMem) != VK_SUCCESS ||
            vkBindBufferMemory(ns.vk.device, ns.fgDumpBuf, ns.fgDumpMem, 0) != VK_SUCCESS ||
            vkMapMemory(ns.vk.device, ns.fgDumpMem, 0, VK_WHOLE_SIZE, 0, &ns.fgDumpMap) != VK_SUCCESS) {
            Log("[mfg] could not make a readback buffer");
            return nullptr;
        }
        ns.fgDumpSize = bytes;
    }
    if (!BeginCmd(ns.vk.cmdEval)) return nullptr;
    VkAccessFlags srcA;
    VkPipelineStageFlags srcS;
    SrcAccessForLayout(img.layout, &srcA, &srcS);
    TransitionImage(ns.vk, ns.vk.cmdEval, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcA,
                    VK_ACCESS_TRANSFER_READ_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = { img.aspect(), 0, 0, 1 };
    region.imageExtent = { w, h, 1 };  // the frame-sized corner; tightly packed in the buffer
    vkCmdCopyImageToBuffer(ns.vk.cmdEval, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.fgDumpBuf, 1,
                           &region);
    if (!SubmitAndWait(ns.vk, ns.vk.cmdEval)) return nullptr;
    return static_cast<const uint8_t*>(ns.fgDumpMap);  // host-coherent memory: nothing to invalidate
}

// How much of a picture is there: the share of pixels that are not black, and the mean channel.
static void MfgStats(const uint8_t* px, uint32_t w, uint32_t h, double* nonZeroPct, double* mean) {
    unsigned long long sum = 0, nonzero = 0;
    const size_t pixels = size_t(w) * h;
    for (size_t i = 0; i < pixels; ++i) {
        const unsigned v = px[i * 4] + px[i * 4 + 1] + px[i * 4 + 2];
        sum += v;
        if (v) ++nonzero;
    }
    *nonZeroPct = pixels ? 100.0 * double(nonzero) / double(pixels) : 0.0;
    *mean = pixels ? double(sum) / double(pixels) / 3.0 : 0.0;
}

static void MfgWritePpm(const char* name, const uint8_t* px, uint32_t w, uint32_t h) {
    const std::string path = MfgDumpPath(name);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        Log("[mfg] could not write %s", path.c_str());
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> row(size_t(w) * 3);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* src = px + size_t(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            row[x * 3] = src[x * 4];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    Log("[mfg] wrote %s", path.c_str());
}

// One frame generation step: `frame` is this answer (the transport's format), the model keeps the
// previous one itself. Off the presented path's critical work as far as it can be: it runs after the
// answer is final, and any failure stops the test for this run rather than touching the answer.
// True when this frame left a generated frame in fgInterp worth showing: the evaluate ran and was not
// the history reset after a (re)build or a size change.
static bool MfgStep(NeuralState& ns, GpuImage& frame) {
    if (!MfgEnabled() || ns.fgFailed) return false;
    if (frame.format != VK_FORMAT_R8G8B8A8_UNORM) {
        static bool said = false;
        if (!said) {
            said = true;
            Log("[mfg] frame generation test is for the 8-bit transport; this frame is format %d", int(frame.format));
        }
        return false;
    }
    const uint32_t w = frame.width, h = frame.height;
    const double t0 = NowMs();

    // One feature for the whole run, never released. Releasing frame generation hung inside NGX's core
    // ("frame generation: release"), and so did building a second one while the first existed
    // ("frame generation: create") -- both when chiaki-ng went from its start screen (1920x1172) to the
    // stream (1920x1080). So it is built once at a size big enough for any frame. The core will not take
    // a subrect smaller than that size, so each frame goes into the top-left corner of full-size inputs
    // over black, and a new size is a clear and a history reset.
    // DLSSNR_MFG_MAX=WxH sets that size (default 1920x1200, or the first frame if larger).
    if (ns.fgReady && (w > ns.fgW || h > ns.fgH)) {
        Log("[mfg] frame %ux%u is larger than the %ux%u frame generation was built at: test stops for this run "
            "(set DLSSNR_MFG_MAX)", w, h, ns.fgW, ns.fgH);
        ns.fgFailed = true;
        return false;
    }
    if (ns.fgReady && (w != ns.fgInW || h != ns.fgInH)) {
        Log("[mfg] frame size %ux%u -> %ux%u: same frame generation (%ux%u), inputs cleared, history reset",
            ns.fgInW, ns.fgInH, w, h, ns.fgW, ns.fgH);
        ns.fgInW = w;
        ns.fgInH = h;
        ns.fgClear = true;
        ns.fgFrames = 0;  // the next evaluate resets the history
    }
    // A streaming app: built once the layer has measured the stream and published what fits the display
    // (fgCap), so it is built for that mode at once. Built for the chosen mode first, it was rebuilt by a
    // helper restart three seconds in: a freeze, then five seconds with the layer off. Not past six
    // seconds of frames, for a layer that cannot measure (no refresh rate known).
    if (!ns.fgReady && g_fgHdr && g_fgHdr->layerStream.load() == 1 && g_fgHdr->fgCap.load() == 0) {
        static double since = 0.0;
        if (since == 0.0) {
            since = NowMs();
            Log("[mfg] a streaming app: frame generation waits for the layer's measure of the stream");
        }
        if (NowMs() - since < 6000.0) return false;
    }
    if (!ns.fgReady) {
        static const std::pair<uint32_t, uint32_t> maxSize = [] {
            unsigned mw = 1920, mh = 1200;
            const char* v = getenv("DLSSNR_MFG_MAX");
            if (v && *v) sscanf(v, "%ux%u", &mw, &mh);
            return std::make_pair(uint32_t(mw), uint32_t(mh));
        }();
        const uint32_t fw = std::max(w, maxSize.first), fh = std::max(h, maxSize.second);
        Stage("frame generation: create surfaces");
        if (!CreateImage2D(ns.vk, VK_FORMAT_R8G8B8A8_UNORM, fw, fh, ns.fgInterp) ||
            !CreateImage2D(ns.vk, VK_FORMAT_R8G8B8A8_UNORM, fw, fh, ns.fgReal) ||
            !CreateImage2D(ns.vk, VK_FORMAT_R8G8B8A8_UNORM, fw, fh, ns.fgBack) ||
            !CreateImage2D(ns.vk, ns.mv.format ? ns.mv.format : VK_FORMAT_R16G16_SFLOAT, fw, fh, ns.fgMv) ||
            !CreateImage2D(ns.vk, ns.depth.format ? ns.depth.format : VK_FORMAT_R32_SFLOAT, fw, fh, ns.fgDepth) ||
            !BeginCmd(ns.vk.cmdCreate)) {
            Log("[mfg] could not make the frame generation surfaces");
            ns.fgFailed = true;
            return false;
        }
        // Everything starts at zero: depth stays so, and the unused part of the other inputs is black.
        {
            const VkClearColorValue zero{};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            for (GpuImage* img : {&ns.fgBack, &ns.fgMv, &ns.fgDepth}) {
                TransitionImage(ns.vk, ns.vk.cmdCreate, *img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT);
                vkCmdClearColorImage(ns.vk.cmdCreate, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
                                     &range);
            }
        }
        ns.fg.snippetName = L"nvngx_dlssg.dll";
        ns.fg.featureId = 11;
        // Fixed for the run: the feature is built once and never released (see above).
        ns.fg.fgFrameCount = MfgWantedFrames();
        ns.fg.fgSwapchainFormat = uint32_t(VK_FORMAT_R8G8B8A8_UNORM);
        // The whole surface: the core checks the subrect against the size it was built at.
        ns.fg.fgSubW = fw;
        ns.fg.fgSubH = fh;
        ns.fgInW = w;
        ns.fgInH = h;
        bool ok = false;
        if (ns.fg.fgFrameCount > 1 &&
            !CreateImage2DUsage(ns.vk, VK_FORMAT_R8G8B8A8_UNORM, fw, fh * ns.fg.fgFrameCount,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, ns.fgStack)) {
            Log("[mfg] could not make the image for %u generated frames; only one is shown", ns.fg.fgFrameCount);
        }
        Stage("frame generation: create feature");
        if (!ns.fg.snippet) {
            NgxTuning t{};
            ok = NgxLoadAndInit(ns.fg, ns.vk.instance, ns.vk.physical, ns.vk.device, fw, fh, ns.vk.cmdCreate, t);
        } else {
            ok = NgxCreatePass(ns.fg, 0, fw, fh, ns.vk.cmdCreate);
        }
        Stage("frame generation: create, waiting for the GPU");
        SubmitAndWait(ns.vk, ns.vk.cmdCreate);
        ns.fgReady = ok && ns.fg.features[0];
        ns.fgW = fw;
        ns.fgH = fh;
        Log("[mfg] frame generation %s, built at %ux%u, frame %ux%u, %u generated per real frame (%ux)",
            ns.fgReady ? "ready" : "unavailable", fw, fh, w, h, NgxDlssgFrameCount(ns.fg),
            NgxDlssgFrameCount(ns.fg) + 1);
        if (g_fgHdr) g_fgHdr->fgBuilt.store(ns.fgReady ? NgxDlssgFrameCount(ns.fg) : 0u);
        if (!ns.fgReady) {
            ns.fgFailed = true;
            return false;
        }
    }

    Stage("frame generation: record");
    if (!BeginCmd(ns.vk.cmdEval)) return false;
    for (GpuImage* img : {&ns.fgInterp, &ns.fgReal})
        TransitionImage(ns.vk, ns.vk.cmdEval, *img, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_READ_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    // This frame and its motion field into the top-left corner of the full-size inputs.
    if (ns.fgClear) {
        ns.fgClear = false;
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (GpuImage* img : {&ns.fgBack, &ns.fgMv}) {
            VkAccessFlags srcA;
            VkPipelineStageFlags srcS;
            SrcAccessForLayout(img->layout, &srcA, &srcS);
            TransitionImage(ns.vk, ns.vk.cmdEval, *img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcA,
                            VK_ACCESS_TRANSFER_WRITE_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
            vkCmdClearColorImage(ns.vk.cmdEval, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        }
        // The copy below writes the same images in the same layout, so no transition orders it.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(ns.vk.cmdEval, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }
    {
        const auto copyIn = [&](GpuImage& src, GpuImage& dst) {
            VkAccessFlags srcA;
            VkPipelineStageFlags srcS;
            SrcAccessForLayout(src.layout, &srcA, &srcS);
            TransitionImage(ns.vk, ns.vk.cmdEval, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcA,
                            VK_ACCESS_TRANSFER_READ_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
            SrcAccessForLayout(dst.layout, &srcA, &srcS);
            TransitionImage(ns.vk, ns.vk.cmdEval, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, srcA,
                            VK_ACCESS_TRANSFER_WRITE_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {std::min(src.width, dst.width), std::min(src.height, dst.height), 1};
            vkCmdCopyImage(ns.vk.cmdEval, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            TransitionImage(ns.vk, ns.vk.cmdEval, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        };
        copyIn(frame, ns.fgBack);
        if (ns.mv.image && ns.mv.format == ns.fgMv.format) copyIn(ns.mv, ns.fgMv);
        VkAccessFlags srcA;
        VkPipelineStageFlags srcS;
        SrcAccessForLayout(ns.fgDepth.layout, &srcA, &srcS);
        TransitionImage(ns.vk, ns.vk.cmdEval, ns.fgDepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, srcA,
                        VK_ACCESS_SHADER_READ_BIT, srcS, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }
    NVSDK_NGX_Resource_VK rBack{}, rMv{}, rDepth{}, rInterp{}, rReal{};
    FillResource(rBack, ns.fgBack, false);
    FillResource(rMv, ns.fgMv, false);
    FillResource(rDepth, ns.fgDepth, false);
    FillResource(rInterp, ns.fgInterp, true);
    FillResource(rReal, ns.fgReal, true);
    // Reset only on the first frame: after that the history is the point.
    const bool resetEval = ns.fgFrames == 0;
    static const unsigned int targetFps = [] {
        const char* v = getenv("DLSSNR_MFG_TARGET_FPS");
        return (unsigned int)(v && *v ? atoi(v) : 120);
    }();

    // 3x and up: the feature makes several frames between the same two real ones, one evaluate each,
    // told which by DLSSG.MultiFrameIndex (1 = nearest the previous real frame). Each is copied out of
    // fgInterp into its row of fgStack right after its evaluate (frame k at row (k - 1) * h), and the
    // stack crosses to the layer, which shows them in order between the real frames. 2x stays as it was:
    // one evaluate, fgInterp crosses.
    const uint32_t count = NgxDlssgFrameCount(ns.fg);
    const bool stacked = count > 1 && ns.fgStack.image != VK_NULL_HANDLE && h * count <= ns.fgStack.height;
    if (MfgWantedFrames() != count && !getenv("DLSSNR_MFG_FRAMES")) {
        static uint32_t saidFor = 0;
        if (saidFor != MfgWantedFrames()) {
            saidFor = MfgWantedFrames();
            Log("[mfg] %ux was chosen, but frame generation was built for %ux this run: restart the helper "
                "(and the game) to change it", saidFor + 1, count + 1);
        }
    }
    const bool sampling = ((ns.fgFrames + 1) % 120) == 0;
    unsigned int must = 0;
    bool ok = true;
    // Without the stack (it could not be made) only the middle one can be shown: it goes last and stays
    // in fgInterp, as in the 3x/4x test.
    const uint32_t middle = (count + 1) / 2;
    for (uint32_t step = 0; step < count && ok; ++step) {
        uint32_t index = step + 1;
        if (!stacked) {
            if (index >= middle) index = index + 1;
            if (step == count - 1) index = middle;
        }
        if (step > 0) {
            if (!BeginCmd(ns.vk.cmdEval)) return false;
            for (GpuImage* img : {&ns.fgInterp, &ns.fgReal})
                TransitionImage(ns.vk, ns.vk.cmdEval, *img, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_READ_BIT,
                                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
        ns.fg.fgSamePair = step > 0;
        NgxSetDlssgEval(ns.fg, resetEval && step == 0, index);
        NgxSetDlssgResources(ns.fg, &rBack, &rMv, &rDepth, &rInterp, &rReal, targetFps);
        Stage("frame generation: settings callback");
        must = NgxDlssgQuerySettings(ns.fg);
        Stage("frame generation: evaluate");
        ok = NgxEvaluatePass(ns.fg, 0, ns.vk.cmdEval);
        if (ok && stacked) {
            // This frame into its row of the stack, on the same command buffer behind the evaluate.
            VkAccessFlags sA;
            VkPipelineStageFlags sS;
            SrcAccessForLayout(ns.fgStack.layout, &sA, &sS);
            TransitionImage(ns.vk, ns.vk.cmdEval, ns.fgStack, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, sA,
                            VK_ACCESS_TRANSFER_WRITE_BIT, sS, VK_PIPELINE_STAGE_TRANSFER_BIT);
            TransitionImage(ns.vk, ns.vk.cmdEval, ns.fgInterp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy c{};
            c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            c.dstOffset = { 0, int32_t((index - 1) * h), 0 };
            c.extent = { w, h, 1 };
            vkCmdCopyImage(ns.vk.cmdEval, ns.fgInterp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.fgStack.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        Stage("frame generation: waiting for the GPU");
        SubmitAndWait(ns.vk, ns.vk.cmdEval);
        if (!ok) {
            Log("[mfg] evaluate failed on frame %u, generated frame %u of %u", ns.fgFrames + 1, index, count);
            break;
        }
        if (count > 1 && index != count && (sampling || ns.fgFrames < 3))
            if (const uint8_t* g = MfgReadback(ns, ns.fgInterp, w, h)) {
                double nz = 0, mean = 0;
                MfgStats(g, w, h, &nz, &mean);
                Log("[mfg] frame %u: generated frame %u of %u: %.1f%% non-black, mean %.1f, MustCallEval=%u",
                    ns.fgFrames + 1, index, count, nz, mean, must);
                if (ns.fgFrames + 1 == 900) {
                    char nm[64];
                    snprintf(nm, sizeof(nm), "mfg-b-2-generated-%u-of-%u.ppm", index, count);
                    MfgWritePpm(nm, g, w, h);
                }
            }
    }
    ns.fgStacked = ok && stacked ? count : 0;
    Stage("frame generation: samples");
    ++ns.fgFrames;
    const double ms = NowMs() - t0;
    if (count > 1 && (ns.fgFrames % 600) == 0)
        Log("[mfg] %ux: %u frames per real pair, %.2f ms in all, %s", count + 1, count, ms,
            stacked ? "all of them to the layer" : "only the middle one to the layer (no stack image)");
    if (!ok) {
        if (ns.fgFrames > 30) ns.fgFailed = true;  // not a one-off: stop trying for this run
        return false;
    }

    // Is anything coming out? Every 120 frames, and at the samples: three sets, the first early and
    // two mid-session (about 15 s and 30 s in at 60 fps) so at least one catches real movement.
    // DLSSNR_MFG_SAMPLE_AT=N moves the first set to frame N.
    static const uint32_t firstAt = [] {
        const char* v = getenv("DLSSNR_MFG_SAMPLE_AT");
        const int n = v && *v ? atoi(v) : 60;
        return uint32_t(n < 2 ? 2 : n);
    }();
    const uint32_t sampleAt[3] = {firstAt, 900, 1800};
    int set = -1;
    bool second = false;
    for (int k = 0; k < 3; ++k) {
        if (ns.fgFrames == sampleAt[k]) set = k;
        if (ns.fgFrames == sampleAt[k] + 1) { set = k; second = true; }
    }
    const char tag = char('a' + (set < 0 ? 0 : set));
    char name[64];
    if (set >= 0 || (ns.fgFrames % 120) == 0) {
        if (set >= 0 && !second)
            if (const uint8_t* a = MfgReadback(ns, frame, w, h)) {
                snprintf(name, sizeof(name), "mfg-%c-1-real-before.ppm", tag);
                MfgWritePpm(name, a, w, h);
            }
        if (const uint8_t* g = MfgReadback(ns, ns.fgInterp, w, h)) {
            double nz = 0, mean = 0;
            MfgStats(g, w, h, &nz, &mean);
            Log("[mfg] frame %u: generated %.1f%% non-black, mean %.1f; MustCallEval=%u, %.2f ms",
                ns.fgFrames, nz, mean, must, ms);
            if (set >= 0 && second) {
                snprintf(name, sizeof(name), "mfg-%c-2-generated.ppm", tag);
                MfgWritePpm(name, g, w, h);
            }
        }
        if (set >= 0 && second)
            if (const uint8_t* b = MfgReadback(ns, frame, w, h)) {
                snprintf(name, sizeof(name), "mfg-%c-3-real-after.ppm", tag);
                MfgWritePpm(name, b, w, h);
            }
        if (const uint8_t* r = MfgReadback(ns, ns.fgReal, w, h)) {
            double nz = 0, mean = 0;
            MfgStats(r, w, h, &nz, &mean);
            Log("[mfg] frame %u: 'real' output %.1f%% non-black, mean %.1f", ns.fgFrames, nz, mean);
        }
    }
    return !resetEval;
}

// The generated frames (genSrc: w x h*genCount) into the image the layer imported, recorded on cb, when the
// layer holds the image the helper exported. False: they take the shared-memory route instead.
static bool RecordGenExport(NeuralState& ns, ShmMap& shm, VkCommandBuffer cb, GpuImage& genSrc, uint32_t w,
                            uint32_t h, uint32_t genCount) {
    // Its corner of the frame generation surface is this frame's size.
    // Windows: in the swapchain's usual channel order (BGRA), so the layer can put it on screen with a
    // plain copy. A blit on the game's queue, into its swapchain, froze Doom Eternal; the conversion
    // is done here, on this process's own queue, instead.
    const VkFormat genFmt = Win32Exchange() ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    // 3x-6x: the whole stack, genCount frames of w x h, top to bottom (published before the image,
    // whose size depends on it).
    shm.hdr->genCount.store(genCount);
    const bool genOutOk = EnsureGenOut(ns.vk, shm.hdr, w, h * genCount, genFmt);
    {
        // Once per change: why a generated frame does or does not take the GPU-to-GPU path.
        static uint32_t lastState = ~0u;
        const uint32_t layerSeq = shm.hdr->layerGenSeq.load();
        const uint32_t state = 1u | (genOutOk ? 2u : 0u) |
                               (layerSeq == ns.vk.genSeq ? 4u : 0u) | (layerSeq ? 8u : 0u);
        if (state != lastState) {
            lastState = state;
            Log("[mfg] generated frame path: image %s, layer holds seq %u, helper seq %u -> %s",
                genOutOk ? "exported" : "NOT exported", layerSeq, ns.vk.genSeq,
                genOutOk && layerSeq == ns.vk.genSeq ? "GPU to GPU" : "shared memory");
        }
    }
    if (genOutOk && shm.hdr->layerGenSeq.load() == ns.vk.genSeq) {
        VkAccessFlags gA;
        VkPipelineStageFlags gS;
        SrcAccessForLayout(genSrc.layout, &gA, &gS);
        TransitionImage(ns.vk, cb, genSrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, gA,
                        VK_ACCESS_TRANSFER_READ_BIT, gS, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageMemoryBarrier gacq{};
        gacq.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        gacq.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        gacq.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        gacq.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        gacq.srcQueueFamilyIndex = XferQueueFamily();
        gacq.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        gacq.image = ns.vk.genOut.image;
        gacq.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &gacq);
        if (ns.vk.genOut.format == genSrc.format) {
            VkImageCopy gcp{};
            gcp.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            gcp.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            gcp.extent = { w, h * genCount, 1 };
            vkCmdCopyImage(cb, genSrc.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.vk.genOut.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &gcp);
        } else {
            // Same size, other channel order: a blit converts it.
            VkImageBlit gb{};
            gb.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            gb.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            gb.srcOffsets[1] = { int32_t(w), int32_t(h * genCount), 1 };
            gb.dstOffsets[1] = { int32_t(w), int32_t(h * genCount), 1 };
            vkCmdBlitImage(cb, genSrc.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.vk.genOut.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &gb, VK_FILTER_NEAREST);
        }
        VkImageMemoryBarrier grel{};
        grel.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        grel.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        grel.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        grel.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        grel.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        grel.dstQueueFamilyIndex = XferQueueFamily();
        grel.image = ns.vk.genOut.image;
        grel.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &grel);
        ns.vk.genOut.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
    }
    return false;
}

// v32: frame generation for request `req`, after its answer went back (ProcessFrame left the frame in
// ns.lateFrame). The same two routes as with the answer -- the image the layer imported, or the shared-memory
// region -- then genReq and, last, genResp, which the layer's present thread is waiting for.
static void FinishLateGen(NeuralState& ns, ShmMap& shm, uint32_t req) {
    GpuImage* frame = ns.lateFrame;
    ns.lateGen = false;
    ns.lateFrame = nullptr;
    const uint32_t w = ns.lateW, h = ns.lateH;
    bool generated = false;
    if (frame && MfgEnabled()) {
        Stage("frame generation (after the answer)");
        generated = MfgStep(ns, *frame);
    }
    const uint32_t genCount = generated && ns.fgStacked > 1 ? std::min<uint32_t>(ns.fgStacked, kMaxGenFrames) : 1u;
    GpuImage& genSrc = genCount > 1 ? ns.fgStack : ns.fgInterp;
    // The layer may still be copying the previous ones out of the same image or region.
    if (generated && ns.lastOffered) {
        Stage("frame generation: waiting for the layer to take the previous frames");
        const double until = NowMs() + 40.0;
        while (shm.hdr->layerGenUsed.load() != ns.lastOffered && NowMs() < until && !shm.hdr->quit.load())
            Sleep(0);
        static int late = 0;
        if (shm.hdr->layerGenUsed.load() != ns.lastOffered && late++ < 5)
            Log("[mfg] the layer had not taken request %u's generated frames after 40 ms (it says %u); writing "
                "over them", ns.lastOffered, shm.hdr->layerGenUsed.load());
    }
    bool genReady = false;
    uint32_t genWhere = 0;
    const bool fdPath = ns.vk.answerSeq != 0 && shm.hdr->layerAnswerSeq.load() == ns.vk.answerSeq;
    if (generated && fdPath && BeginCmd(ns.vk.cmdScratch)) {
        Stage("frame generation: generated frames to the layer's image");
        const bool recorded = RecordGenExport(ns, shm, ns.vk.cmdScratch, genSrc, w, h, genCount);
        if (SubmitAndWait(ns.vk, ns.vk.cmdScratch) && recorded) {
            genReady = true;
            genWhere = 1;
        }
    }
    if (generated && !genReady && shm.hdr->layerGenShm.load() && shm.genPixels &&
        size_t(w) * h * genCount * 4 <= kGenRegion) {
        Stage("frame generation: generated frames to shared memory");
        if (const uint8_t* g = MfgReadback(ns, genSrc, w, h * genCount)) {
            std::memcpy(shm.genPixels, g, size_t(w) * h * genCount * 4);
            genReady = true;
            genWhere = 2;
        }
    }
    shm.hdr->genWhere.store(genWhere);
    shm.hdr->genW.store(w);
    shm.hdr->genH.store(h);
    shm.hdr->genCount.store(genCount);
    shm.hdr->genReq.store(genReady ? req : 0u);
    if (genReady) ns.lastOffered = req;
    // The frames (written by the GPU into the imported image, or by the memcpy) before the number that
    // announces them; pairs with the layer's acquire on genResp.
    std::atomic_thread_fence(std::memory_order_release);
    shm.hdr->genResp.store(req);
}

static bool ProcessFrame(NeuralState& ns, ShmMap& shm) {
    uint32_t w = shm.hdr->width.load(), h = shm.hdr->height.load();
    if (!w || !h || w > kMaxW || h > kMaxH) return false;
    // Echo the raster this call answers before seq_resp announces it, so a swapchain waiting on a
    // different request (another swapchain's, or its own before a resize) can refuse an answer that
    // was not made for it instead of copying the wrong number of bytes.
    shm.hdr->answeredW.store(w);
    shm.hdr->answeredH.store(h);

    const size_t px = size_t(w) * h;

    // The HDR decision, read from the same header statement that announced this frame's bytes.
    // hdrActive is the layer's intent (and the echo that lets this process build float surfaces at
    // all); hdrEncode is the width of the pixels already sitting in the region -- the two differ by
    // the frames it takes to switch, and every copy below sizes itself by hdrEncode, never by hope.
    const uint32_t hdrActive = shm.hdr->hdrActive.load() ? 1u : 0u;
    const uint32_t hdrEncode = shm.hdr->hdrEncode.load() ? 1u : 0u;
    const bool wantHdr = hdrActive && !ns.hdrRejected &&
                         (!ns.ngx.snippet || ns.ngx.hdrCapable);
    const size_t bytes = px * (hdrEncode ? 8 : 4);

    // The switch. One frame's worth of refusal, and every surface -- crossing, chain and feature
    // contract -- moves together on the next. Refusing the frame that switches is what keeps a
    // half-moved pipeline from ever reading bytes as the wrong width: the layer presents its own
    // frame for that one, and the log says why.
    const bool hdrSwitching = wantHdr != (ns.hdrBuilt != 0);
    if (hdrSwitching) {
        Stage("hdr switch: waiting for the GPU to go idle");
        if (vkDeviceWaitIdle) vkDeviceWaitIdle(ns.vk.device);
        NgxReleaseAllPasses(ns.ngx, ns.vk.device);
        ns.livePasses = 0;
        std::memset(ns.passDirty, 0, sizeof(ns.passDirty));
        DestroyImage2D(ns.vk, ns.colorIn);
        DestroyImage2D(ns.vk, ns.workA);
        DestroyImage2D(ns.vk, ns.workB);
        ns.hdrBuilt = wantHdr ? 1u : 0u;
        ns.ready = false;
        if (!wantHdr) ns.hdrRejected = false;  // re-arm the attempt for the next time it is asked
    }
    const VkFormat xferFmt = ns.hdrBuilt ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;

    // Phase 5: the proxy image is this process's own memory, exported so the layer can write it.
    // Publishing it is unconditional while the channel is up; reading it through the fd path is
    // not -- that needs the layer's flag, which says the layer has imported the descriptor and is
    // writing through it on exactly this frame.
    // Both images are published while the channel is up -- the answer as much as the proxy,
    // because the layer can only import what has been named, and importing is what makes it ask
    // for the fd path. The echo below is what turns the fd path on: the layer restates the
    // sequence it has taken a reference at, and reading or writing through the fd requires this
    // process's current sequence to be the one echoed back.
    Stage("dma-buf surfaces");
    if (ns.vk.dmaBuf) {
        EnsureProxyOut(ns.vk, shm.hdr, w, h, xferFmt);
        EnsureAnswerOut(ns.vk, shm.hdr, w, h, xferFmt);
    }
    ns.proxyActive = ns.vk.dmaBuf && ns.vk.proxyIn.image && ns.vk.proxyW == w && ns.vk.proxyH == h &&
                     ns.vk.proxySeq != 0 && shm.hdr->layerProxySeq.load() == ns.vk.proxySeq;

    // The crossing images now carry the new format and their export sequences have moved, so the
    // name published here is the name of what the layer will actually import. The frame that
    // switches is still refused: its bytes are the old width, and presenting the game's own frame
    // for one frame beats reading them wrong.
    if (hdrSwitching) {
        shm.hdr->proxyFormat.store(ns.hdrBuilt ? kProxyRgba16F : kProxyRgba8);
        Log("[helper] hdr %s at %ux%u (encoding %s); this frame passes through",
            ns.hdrBuilt ? "on: float16" : "off: 8-bit", w, h, hdrEncode ? "float16" : "8-bit");
        return false;
    }

    if (!ShmNeuralEnabled(shm.hdr)) {
        // The pass-through answer is a copy of the shared-memory proxy -- which the dma-buf path
        // leaves unwritten. Failing the frame gives the same result the bypass intends: the game's
        // own frame, presented as it is.
        if (ns.proxyActive) return false;
        std::memcpy(shm.outPixels, shm.inPixels, bytes);
        return true;
    }

    const uint32_t wanted = ShmPasses(shm.hdr);
    const bool time = TimeEnabled();
    const double t0 = NowMs();

    // What the header asks of the motion field, before the feature is built, because a change to the
    // quality has to be answered by rebuilding the flow session rather than by writing a parameter.
    const uint32_t prevMvecEnabled = ns.mvecEnabled;
    ns.mvecEnabled = ShmMVecEnabled(shm.hdr) ? 1u : 0u;
    ns.mvecScaleMode = ShmMVecScaleMode(shm.hdr);
    ns.mvecQuality = ShmMVecQuality(shm.hdr);
    ns.mvecPixelSize = ShmMVecPixelSize(shm.hdr);
    const bool mvecJustDisabled = prevMvecEnabled && !ns.mvecEnabled;
    const bool mvecJustEnabled = !prevMvecEnabled && ns.mvecEnabled;

    Stage("building the model (EnsureNeural)");
    if (!EnsureNeural(ns, shm, w, h)) return false;
    Stage("rebuilding passes (MaintainPasses)");
    MaintainPasses(ns, shm, wanted);
    Stage("motion vector setup");
    if (!ns.ready || ns.livePasses == 0) return false;
    shm.hdr->proxyFormat.store(ns.hdrBuilt ? kProxyRgba16F : kProxyRgba8);

    // Every pass failed to build under the float contract: the model said no after all. Drop back;
    // the switch block rebuilds the whole chain 8-bit on the next frame.
    if (ns.hdrBuilt && wanted > 0) {
        bool anyBuilt = false;
        for (uint32_t i = 0; i < kMaxPasses; ++i) if (ns.ngx.features[i]) anyBuilt = true;
        if (!anyBuilt) {
            Log("[helper] no pass built under the float contract; falling back to 8-bit");
            ns.hdrRejected = true;
            return false;
        }
    }

    if (ns.appliedMvecScaleMode != ns.mvecScaleMode) {
        ApplyMotionScale(ns.ngx, ns.mvecScaleMode, w, h);
        ns.appliedMvecScaleMode = ns.mvecScaleMode;
    }
    if (!ns.mvecEnabled && (ns.flow.enabled || mvecJustDisabled)) {
        if (vkDeviceWaitIdle && vkDeviceWaitIdle(ns.vk.device) != VK_SUCCESS) {
            Log("[mvec] device wait failed during disable");
            return false;
        }
        DestroyOpticalFlow(ns.vk, ns.flow);
        ns.flow.userDisabled = true;
        if (!ClearMotionVectors(ns)) { Log("[frame] clear MVec failed"); return false; }
        ns.mvecResetPending = true;
        ns.lastResetLogged = 0xFFFFFFFFu;
        if (mvecJustDisabled) Log("[mvec] disabled by the header");
    }
    if (mvecJustEnabled) {
        if (ReactivateMotionVectors(ns, w, h, ns.mvecQuality) < 0) return false;
    } else if (ns.mvecEnabled && !ns.firstFrame && !ns.flow.enabled &&
               (ns.flow.userDisabled || ns.flow.attemptedQuality != ns.mvecQuality)) {
        ns.flow.userDisabled = false;
        if (!SetupOpticalFlow(ns.vk, ns, w, h, ns.mvecQuality, ns.mvecPixelSize)) {
            Log("[helper] estimated motion vectors unavailable");
        } else {
            ns.firstFrame = true;
            ns.mvecResetPending = true;
            ns.lastResetLogged = 0xFFFFFFFFu;
        }
    }
    if (ns.flow.enabled && (ns.flow.quality != ns.mvecQuality ||
                            ns.flow.attemptedPixelSize != ns.mvecPixelSize)) {
        const int rc = ReactivateMotionVectors(ns, w, h, ns.mvecQuality);
        if (rc < 0) return false;
        if (rc == 0) Log("[helper] estimated motion vectors disabled after a quality change");
    }

    // The proxy the layer encoded. It is already in the chain's own format -- 8-bit display-referred,
    // or float16 normalised linear light under the HDR path -- so there is nothing to swizzle and
    // nothing to convert.
    //
    // When the transport is imported, the proxy is already in the GPU's buffer -- the region this
    // process maps and the region the layer's GPU wrote are the same pages. Without the import the
    // frame is copied into staging first, as before.
    if (!ns.proxyActive && !ns.vk.transportIn) {
        if (bytes > ns.vk.stagingSize && !CreateStaging(ns.vk, bytes)) return false;
        std::memcpy(ns.vk.uploadMap, shm.inPixels, bytes);
    }

    // A cut is not motion. Carrying a flow field across one hands the model a field describing a
    // scene that is no longer on screen, which is worse than handing it nothing. The CPU detector
    // reads the shared-memory region, which the dma-buf path leaves unwritten, so it stands down
    // while the fd path is live -- one frame of stale flow across a cut is the price of the copy.
    const bool sceneCut = !ns.proxyActive && !hdrEncode &&
                          DetectSceneCut(ns, shm.inPixels, w, h, 1, shm.hdr->pipeline.load() != 0);
    if (sceneCut && !ns.firstFrame && ns.flow.enabled) {
        ns.flow.hasPrev = false;
        ns.pendingMvClear = true;  // zeroed inside the flow prep submit, GPU-side
    }

    // Always measured: the model's time goes to the window and the in-game OSD, not only to the timing log.
    const double tUpload = NowMs();
    Stage(ns.flow.enabled ? "optical flow" : "proxy upload");
    if (ns.flow.enabled) {
        // The colorIn upload is merged into the flow prep command buffer.
        if (!RunOpticalFlow(ns)) {
            Log("[mvec] disabling estimated motion vectors after a flow failure");
            DestroyOpticalFlow(ns.vk, ns.flow);
            ns.flow.attemptedQuality = ns.mvecQuality;
            ns.flow.userDisabled = false;
            if (!ForceMvShaderRead(ns)) { Log("[frame] force MVec layout failed"); return false; }
            ns.mvecResetPending = true;
            ns.lastResetLogged = 0xFFFFFFFFu;
        }
    } else if (ns.proxyActive) {
        if (!BeginCmd(ns.vk.cmdScratch)) return false;
        RecordProxyToColorIn(ns, ns.vk.cmdScratch);
        if (!SubmitAndWait(ns.vk, ns.vk.cmdScratch)) return false;
    } else if (!UploadMappedPixels(ns.vk, ns.colorIn, bytes, UploadSource(ns.vk))) {
        return false;
    }

    const uint32_t passes = std::min(wanted, ns.livePasses);
    GpuImage* last = nullptr;

    for (uint32_t pass = 0; pass < passes; ++pass) {
        // A failed rebuild leaves a hole; the chain runs without that pass rather than losing the
        // frame with it.
        if (!ns.ngx.features[pass]) continue;
        GpuImage *in = nullptr, *out = nullptr;
        BindPass(ns, pass, in, out);

        NVSDK_NGX_Resource_VK rc{}, ro{}, rm{}, rd{};
        FillResource(rc, *in, false);
        FillResource(ro, *out, true);
        FillResource(rm, ns.mv, false);
        FillResource(rd, ns.depth, false);
        NgxSetResources(ns.ngx, rc, ro, rm, rd, w, h);

        // Sharpness is the one strength the model reads at evaluate, so it follows the setting
        // without a rebuild; everything else was latched when this pass's feature was built.
        const PassTuning ps = ShmResolvePass(shm.hdr, pass);
        NgxSetSharpness(ns.ngx, ClampF(ps.sharpness, 0.0f, 1.0f));

        if (!BeginCmd(ns.vk.cmdEval)) return false;
        TransitionImage(ns.vk, ns.vk.cmdEval, *in, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        TransitionImage(ns.vk, ns.vk.cmdEval, *out, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        // A pass owes the model a history reset when its feature was just built, and every pass owes
        // one when the motion field changed under it -- a model told to reproject with a field that
        // no longer describes the same thing smears until it is told to start over.
        const bool reset = ns.passNeedsReset[pass] || ns.mvecResetPending || ns.firstFrame;
        NgxSetReset(ns.ngx, reset, reset && ns.lastResetLogged != ns.mvecScaleMode);
        if (reset) ns.lastResetLogged = ns.mvecScaleMode;
        ns.passNeedsReset[pass] = false;

        Stage("model evaluate (NGX)");
        if (!NgxEvaluatePass(ns.ngx, pass, ns.vk.cmdEval)) {
            vkEndCommandBuffer(ns.vk.cmdEval);
            return false;
        }
        Stage("model pass: waiting for the GPU");
        if (!SubmitAndWait(ns.vk, ns.vk.cmdEval)) return false;
        last = out;
    }
    ns.mvecResetPending = false;
    ns.firstFrame = false;
    const double tEval = NowMs();

    if (!last) return false;

    // Down to the transport's format, once, now that the passes are finished.
    //
    // A blit rather than a copy, because the chain is sixteen bits and the transport is eight and
    // vkCmdCopyImage cannot convert. Skipped entirely when the two already match -- one pass on the
    // HDR path, or any build where the work format equals the chain format -- so that case is
    // byte-identical to before and pays nothing.
    if (last->format != ns.colorOut.format) {
        if (!BeginCmd(ns.vk.cmdEval)) return false;
        VkAccessFlags srcA; VkPipelineStageFlags srcS;
        SrcAccessForLayout(last->layout, &srcA, &srcS);
        TransitionImage(ns.vk, ns.vk.cmdEval, *last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcA,
                        VK_ACCESS_TRANSFER_READ_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
        TransitionImage(ns.vk, ns.vk.cmdEval, ns.colorOut, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit bl{};
        bl.srcSubresource = { last->aspect(), 0, 0, 1 };
        bl.dstSubresource = { ns.colorOut.aspect(), 0, 0, 1 };
        bl.srcOffsets[1] = { int32_t(w), int32_t(h), 1 };
        bl.dstOffsets[1] = { int32_t(w), int32_t(h), 1 };
        vkCmdBlitImage(ns.vk.cmdEval, last->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       ns.colorOut.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                       VK_FILTER_NEAREST);
        if (!SubmitAndWait(ns.vk, ns.vk.cmdEval)) return false;
        last = &ns.colorOut;
    }

    // The NVIDIA Latewarp test: the finished answer turned by the mouse since its camera was sampled. Not with
    // frame generation in this test (its history would be built from warped frames).
    if (LatewarpWanted(shm.hdr)) {
        if (shm.hdr->latewarpWant.load() == 0) {
            shm.hdr->latewarpState.store(5);  // no nvngx_latewarp.dll
        } else if (!MfgEnabled()) {
            Stage("frame warp (latewarp)");
            LatewarpStep(ns, shm.hdr, *last, w, h);
        } else {
            static bool said = false;
            if (!said) {
                said = true;
                Log("[latewarp] frame warp is off while frame generation runs");
            }
            shm.hdr->latewarpState.store(6);
        }
    } else if (shm.hdr->latewarpState.load() != 0) {
        shm.hdr->latewarpState.store(0);
    }

    // Frame generation, between this answer and the previous one (DLSSNR_MFG=1 or fgMode 1).
    // v32: when the layer's present thread waits for them (genLater), the generated frames are made after
    // the answer has gone back (FinishLateGen), so the game is not held for them.
    bool generated = false;
    ns.lateGen = MfgEnabled() && shm.hdr->genLater.load() == 1;
    ns.lateFrame = ns.lateGen ? last : nullptr;
    ns.lateW = w;
    ns.lateH = h;
    if (ns.lateGen) {
        static bool said = false;
        if (!said) {
            said = true;
            Log("[mfg] frame generation runs after the answer: the game's present is not held for it");
        }
    } else if (MfgEnabled()) {
        Stage("frame generation");
        generated = MfgStep(ns, *last);
    } else if (ns.fgReady) {
        ns.fgFrames = 0;  // switched off: when it comes back, it starts from a fresh history
    }
    // What crosses to the layer: 2x one frame (fgInterp); 3x-6x all of them, stacked in fgStack. Not more
    // than the protocol carries.
    const uint32_t genCount = generated && ns.fgStacked > 1 ? std::min<uint32_t>(ns.fgStacked, kMaxGenFrames) : 1u;
    GpuImage& genSrc = genCount > 1 ? ns.fgStack : ns.fgInterp;

    // Phase 5: the answer goes back the way the proxy came -- a copy into exportable memory,
    // released to FOREIGN. The shared-memory write stops exactly when the layer's flag says it is
    // reading the fd, and the flag is honoured on the frame it was set for. If the exportable
    // image has gone away while the flag was up, the answer has no destination: fail the frame so
    // the layer presents the raw one, and the withdrawn export clears the flag on the next.
    // The two directions are independent: the answer can ride the fd path on a frame where the
    // proxy still rides shared memory, and the echo says so per direction.
    Stage("returning the answer");
    const bool wantFdAnswer = ns.vk.answerSeq != 0 &&
                              shm.hdr->layerAnswerSeq.load() == ns.vk.answerSeq;
    const bool fdAnswer = wantFdAnswer && EnsureAnswerOut(ns.vk, shm.hdr, w, h, xferFmt);
    bool genReady = false;  // the generated frame went into the layer's image with this answer
    if (wantFdAnswer && !fdAnswer) return false;
    if (generated && !fdAnswer) {
        static bool said = false;
        if (!said) {
            said = true;
            Log("[mfg] the answer is not on the GPU-to-GPU path (layer echo %u, helper seq %u), so neither is the "
                "generated frame", shm.hdr->layerAnswerSeq.load(), ns.vk.answerSeq);
        }
    }
    if (fdAnswer) {
        if (!BeginCmd(ns.vk.cmdScratch)) return false;
        VkCommandBuffer cb = ns.vk.cmdScratch;
        VkAccessFlags srcA;
        VkPipelineStageFlags srcS;
        SrcAccessForLayout(last->layout, &srcA, &srcS);
        TransitionImage(ns.vk, cb, *last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcA,
                        VK_ACCESS_TRANSFER_READ_BIT, srcS, VK_PIPELINE_STAGE_TRANSFER_BIT);
        // Acquire the answer surface from FOREIGN: the layer sampled it last frame and released it
        // back before presenting, so its caches are clean and the layout is whatever the layer left.
        VkImageMemoryBarrier aacq{};
        aacq.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        aacq.srcAccessMask = 0;
        aacq.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        aacq.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        aacq.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        aacq.srcQueueFamilyIndex = XferQueueFamily();
        aacq.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        aacq.image = ns.vk.answerOut.image;
        aacq.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &aacq);
        ns.vk.answerOut.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        VkImageCopy cp{};
        cp.srcSubresource = { last->aspect(), 0, 0, 1 };
        cp.dstSubresource = { ns.vk.answerOut.aspect(), 0, 0, 1 };
        cp.extent = { w, h, 1 };
        vkCmdCopyImage(cb, last->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ns.vk.answerOut.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        TransitionImage(ns.vk, cb, ns.vk.answerOut, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        VkImageMemoryBarrier rel{};
        rel.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        rel.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        rel.dstAccessMask = 0;
        rel.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        rel.newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        rel.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rel.dstQueueFamilyIndex = XferQueueFamily();
        rel.image = ns.vk.answerOut.image;
        rel.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &rel);
        ns.vk.answerOut.layout = VK_IMAGE_LAYOUT_UNDEFINED;

        // The generated frame, in the same submit and handed over the same way, when the layer holds
        // the image it goes into.
        if (generated && RecordGenExport(ns, shm, cb, genSrc, w, h, genCount)) genReady = true;
        if (!SubmitAndWait(ns.vk, cb)) return false;
    } else {
        if (!ReadbackPixels(ns.vk, *last, bytes)) return false;
        if (!ns.vk.transportOut) std::memcpy(shm.outPixels, ns.vk.readMap, bytes);
    }
    const double tDone = time ? NowMs() : 0.0;

    // No dma-buf on the layer's side (it could not open ours -- a program in the Steam Runtime
    // container cannot): the generated frame goes through the shared-memory file instead, read back
    // and copied into its region. A millisecond or two for a 1080p frame.
    uint32_t genWhere = genReady ? 1u : 0u;
    if (generated && !genReady && shm.hdr->layerGenShm.load() && shm.genPixels &&
        size_t(w) * h * genCount * 4 <= kGenRegion) {
        Stage("frame generation: generated frame to shared memory");
        if (const uint8_t* g = MfgReadback(ns, genSrc, w, h * genCount)) {
            std::memcpy(shm.genPixels, g, size_t(w) * h * genCount * 4);
            genReady = true;
            genWhere = 2;
            static bool said = false;
            if (!said) {
                said = true;
                Log("[mfg] stage 2: the layer has no dma-buf; generated frames go through shared memory");
            }
        }
    }
    shm.hdr->genWhere.store(genWhere);
    shm.hdr->genW.store(w);
    shm.hdr->genH.store(h);
    shm.hdr->genCount.store(genCount);
    // Which answer the generated frame belongs to; stored before seq_resp, which announces both.
    shm.hdr->genReq.store(genReady ? gStageReq.load() : 0u);
    if (genReady) {
        static uint32_t sent = 0;
        if (sent++ == 0) Log("[mfg] stage 2: generated frames are going to the layer (request %u)", gStageReq.load());
    }

    ++ns.evaluates;
    if (shm.hdr) {
        ShmStore64(shm.hdr->helperFramesLo, shm.hdr->helperFramesHi, ns.evaluates);
        shm.hdr->helperEvalMsBits.store(FloatToBits(float(tEval - tUpload)));
        shm.hdr->helperFeatures.store(ns.livePasses);
        shm.hdr->modelUp.store(1);
        PublishVram(shm);
    }

    if (time) {
        static int frameNo = 0;
        if (++frameNo % TimeInterval() == 0) {
            Log("[time] passes=%u/%u flow=%s upload=%.2f eval=%.2f readback=%.2f total=%.2f ms",
                passes, wanted, ns.flow.enabled ? "on" : "off",
                tUpload - t0, tEval - tUpload, tDone - tEval, tDone - t0);
        }
    }
    return true;
}

void StartDxBridge();  // dx_bridge.cpp: frames from the dxgi.dll proxy in DX12 games

// DLSSNR_LATEWARP_PROBE=1 (stage 1 of the latewarp test): once the helper's Vulkan device is up, load the
// user's own nvngx_latewarp.dll from the binaries folder, build NVIDIA Latewarp (feature 15) through NGX's
// core on Vulkan, log what every step answered, and release it. Nothing is warped; it only says whether the
// DLL works on Vulkan here. Never runs unless asked, and the DLL is never shipped.
static void LatewarpProbe(NeuralState& ns) {
    const char* v = getenv("DLSSNR_LATEWARP_PROBE");
    if (!v || v[0] != '1') return;
    static NgxSnippet lw;  // kept for the process: unloading NGX's core again is not safe
    lw.snippetName = L"nvngx_latewarp.dll";
    lw.featureId = 15;
    const uint32_t w = 1920, h = 1080;
    Log("[latewarp] probe: building NVIDIA Latewarp (feature 15) on Vulkan at %ux%u", w, h);
    const auto t0 = std::chrono::steady_clock::now();
    if (!BeginCmd(ns.vk.cmdCreate)) {
        Log("[latewarp] probe: could not begin a command buffer");
        return;
    }
    NgxTuning t{};
    const bool ok = NgxLoadAndInit(lw, ns.vk.instance, ns.vk.physical, ns.vk.device, w, h, ns.vk.cmdCreate, t);
    const bool submitted = SubmitAndWait(ns.vk, ns.vk.cmdCreate);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const bool built = ok && submitted && lw.features[0];
    Log("[latewarp] probe RESULT: %s (loaded=%d core=%d created=%d submitted=%d, %.0f ms)",
        built ? "WORKS on Vulkan" : "does NOT work on Vulkan", lw.snippet != nullptr, lw.coreReady ? 1 : 0,
        lw.features[0] != nullptr, submitted ? 1 : 0, ms);
    if (lw.features[0]) NgxReleasePass(lw, 0, ns.vk.device);
}

int main() {
    // Wine delivers OutputDebugString through a debug-print exception. Install the
    // filter before the first log call so that exception can never reach an older or
    // runner-installed handler while the helper is starting.
    InstallGuard();
    Log("=== dlssnr_helper starting === (" DLSSNR_PRODUCT " " DLSSNR_VERSION ")");
    if (HANDLE t = CreateThread(nullptr, 0, StallWatch, nullptr, 0, nullptr)) CloseHandle(t);
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        std::string dir(exePath);
        auto slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            dir.resize(slash);
            SetCurrentDirectoryA(dir.c_str());
        }
    }
    g_layerModule = GetModuleHandleW(nullptr);

    ShmMap shm{};
    if (!ShmOpen(shm)) return 2;
    g_fgHdr = shm.hdr;
    StartDxBridge();
    // DLSSNR_MFG=1 says frame generation is wanted; the header says so to the layer too, which asks
    // for one more swapchain image when it sees it.
    if (MfgEnvOn() && shm.hdr->fgMode.load() < 1) shm.hdr->fgMode.store(1);
    // 1 = 2x ... 5 = 6x (NVIDIA's ceiling); anything above means the highest.
    if (shm.hdr->fgMode.load() > kMaxFgMode) shm.hdr->fgMode.store(kMaxFgMode);

    if (const char* v = getenv("DLSSNR_Passes"); v && *v) {
        uint32_t p = uint32_t(atoi(v));
        if (p >= 1 && p <= kMaxPasses) {
            shm.hdr->passes.store(p);
            shm.hdr->controlSeq.fetch_add(1);
        }
    } else if (const char* v = getenv("DLSSNR_PASSES"); v && *v) {
        uint32_t p = uint32_t(atoi(v));
        if (p >= 1 && p <= kMaxPasses) {
            shm.hdr->passes.store(p);
            shm.hdr->controlSeq.fetch_add(1);
        }
    }

    NeuralState ns{};
    if (!CreateContext(ns.vk)) {
        shm.hdr->helperState.store(kHelperNoVulkan);
        ShmStoreString(shm.hdr->helperReasonSeq, shm.hdr->helperReason, kReasonBytes,
                       "no NVIDIA device with the NVX extensions");
        return 3;
    }
    // Best-effort: if the view landed aligned and the driver accepts the import, the frame carries
    // no host copies. Otherwise the staging paths are used and everything still works.
    ImportTransport(ns.vk, shm.inPixels, shm.outPixels, kMaxFrame);

    // Phase 5: the dma-buf exchange, if the driver can carry it. The layer takes a reference on
    // exported memory by duplicating descriptors out of this process, so it needs the real Linux pid --
    // GetCurrentProcessId answers with the Win32 one, which means nothing to procfs. The kernel's
    // own record of the process says otherwise, and Wine can read it like any file.
    {
        const char* env = getenv("DLSSNR_DMABUF");
        // A dma-buf of a tiled image cannot be assumed to import into another card, and the helper
        // does not know which card the game is on. With a card picked by hand, frames cross through
        // shared memory; DLSSNR_DMABUF=1 says it is the game's own card and keeps the fast path.
        const bool forced = env && !strcmp(env, "1");
        const bool want = !(env && !_stricmp(env, "0")) && (!ns.vk.gpuChosen || forced);
        if (ns.vk.gpuChosen && !forced)
            Log("[fd] DLSSNR_GPU is set: dma-buf off, shared memory transport");
        if (want && Win32Exchange()) {
            // Native Windows: the layer opens this process by its Windows pid to duplicate handles.
            if (vkGetMemoryWin32HandleKHR && HasDeviceExt(ns.vk.physical, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME)) {
                ns.vk.linuxPid = GetCurrentProcessId();
                ns.vk.dmaBuf = true;
                Log("[fd] Win32 handle exchange ready (pid %u)", ns.vk.linuxPid);
                // A game that is not elevated cannot open an elevated helper to take the handles.
                HANDLE token = nullptr;
                if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
                    TOKEN_ELEVATION el{};
                    DWORD len = 0;
                    if (GetTokenInformation(token, TokenElevation, &el, sizeof(el), &len) && el.TokenIsElevated)
                        Log("[fd] WARNING: the helper is running as Administrator. Games are not, so they cannot "
                            "take its images and every frame goes through slow shared memory. Start the GUI "
                            "normally (not as Administrator).");
                    CloseHandle(token);
                }
            } else {
                Log("[fd] no VK_KHR_external_memory_win32; shared memory transport stays");
            }
        } else if (want && vkGetMemoryFdKHR &&
            HasDeviceExt(ns.vk.physical, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
            HasDeviceExt(ns.vk.physical, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
            ns.vk.linuxPid = ReadLinuxPid();
            if (ns.vk.linuxPid) {
                ns.vk.dmaBuf = true;
                Log("[fd] dma-buf exchange ready (linux pid %u)", ns.vk.linuxPid);
            } else {
                Log("[fd] could not read the linux pid; shared memory transport stays");
            }
        }
    }
    shm.hdr->helperState.store(kHelperRunning);
    LatewarpProbe(ns);
    {
        const bool dll = NgxBinaryPresent(L"nvngx_latewarp.dll");
        Log("[latewarp] frame warp %s (nvngx_latewarp.dll %s)%s", dll ? "available" : "unavailable",
            dll ? "found" : "not in the binaries folder", LatewarpForced() ? "; DLSSNR_LATEWARP=1 forces it on" : "");
        shm.hdr->latewarpState.store(0);
        // 1 = available (the layer sends the mouse while warpOn), 2 = available and forced on.
        shm.hdr->latewarpWant.store(dll ? (LatewarpForced() ? 2u : 1u) : 0u);
    }
    Log("[helper] context ready, waiting for frames");

    uint32_t lastReq = shm.hdr->seq_resp.load();
    while (!shm.hdr->quit.load()) {
        // Restated every pass, not announced once.
        //
        // Four processes can re-initialise this header -- the layer, the interface, the control tool
        // and this one -- and a freshly initialised header says there is no helper. A helper that
        // announced itself only when it attached would be erased by any of them and never correct
        // the record, after which every game passes its frames through while this process sits here
        // waiting for frames that are no longer being sent. One atomic store per pass ends that.
        shm.hdr->helperState.store(ns.ngx.disabled ? kHelperModelFailed : kHelperRunning);

        uint32_t req = shm.hdr->seq_req.load();

        // The counter only ever climbs, so a smaller value than last time means the header was
        // re-initialised under us. Resynchronise rather than treat the difference as a new frame.
        if (req < lastReq) {
            Log("[helper] shared memory was re-initialised; resynchronising at %u", req);
            lastReq = req;
            shm.hdr->seq_resp.store(req);
            continue;
        }
        if (req == lastReq) {
            for (int i = 0; i < 20000; ++i) {
                if (shm.hdr->quit.load() || shm.hdr->seq_req.load() != lastReq) break;
                CpuYield();
            }
            if (!shm.hdr->quit.load() && shm.hdr->seq_req.load() == lastReq) {
                shm.hdr->heartbeat.fetch_add(1);
                Sleep(1);
            }
            continue;
        }
        // The acquire pairs with the layer's release before seq_req: the proxy it wrote (by GPU into the
        // imported region, or by memcpy) is visible here before we read it.
        // When this helper first knew there was work; everything before it is wake-up latency.
        ShmStore64(shm.hdr->dbgDetectLo, shm.hdr->dbgDetectHi, DoubleBits(NowMs()));
        std::atomic_thread_fence(std::memory_order_acquire);
        Stage("start");
        gStageSince.store(DoubleBits(NowMs()));
        gStageReq.store(req);
        bool ok = ProcessFrame(ns, shm);
        gStageReq.store(0);
        if (gStallReported.load() == req) {
            Log("[stall] frame %u finished after %.1f s (ok=%d), last step: %s", req,
                (NowMs() - BitsDouble(gStageSince.load())) / 1000.0, int(ok), gStage.load());
            gStallReported.store(0);
        }
        if (!ok) Log("[helper] frame %u failed (w=%u h=%u)", req, shm.hdr->width.load(), shm.hdr->height.load());
        shm.hdr->seq_ok.store(ok ? req : 0);
        // Stamped before the sequence number, which is what the layer is watching.
        ShmStore64(shm.hdr->dbgWrittenLo, shm.hdr->dbgWrittenHi, DoubleBits(NowMs()));
        // The release pairs with the layer's acquire on seq_resp: the answer -- written by the GPU
        // into the imported region or by the staging memcpy -- is visible before the number that
        // announces it.
        std::atomic_thread_fence(std::memory_order_release);
        shm.hdr->seq_resp.store(req);
        lastReq = req;
        // v32: the game has its answer; now the generated frames its present thread waits for.
        if (ns.lateGen) {
            if (!ok) ns.lateFrame = nullptr;  // none: genResp still says so
            gStageReq.store(req);
            FinishLateGen(ns, shm, req);
            gStageReq.store(0);
        }
        if (ns.ngx.disabled) {
            shm.hdr->quit.store(1);
            break;
        }
    }

    if (shm.hdr->quit.load()) Log("[helper] quit requested");
    else if (ns.ngx.disabled) Log("[helper] neural disabled");
    shm.hdr->helperState.store(kHelperStopped);
    shm.hdr->fgBuilt.store(0);
    Log("[helper] shutting down");
    if (ns.ngx.snippet) NgxTeardown(ns.ngx, ns.vk.device);
    // Not after an NGX re-initialisation (fgStale): releasing the old frame generation then hangs, and the
    // process is exiting anyway.
    if (ns.fg.snippet && !ns.fgStale) NgxTeardown(ns.fg, ns.vk.device);
    vkDeviceWaitIdle(ns.vk.device);
    DestroyImage2D(ns.vk, ns.fgInterp);
    DestroyImage2D(ns.vk, ns.fgStack);
    DestroyImage2D(ns.vk, ns.fgReal);
    DestroyImage2D(ns.vk, ns.fgBack);
    DestroyImage2D(ns.vk, ns.fgMv);
    DestroyImage2D(ns.vk, ns.fgDepth);
    if (ns.fgDumpBuf) vkDestroyBuffer(ns.vk.device, ns.fgDumpBuf, nullptr);
    if (ns.fgDumpMem) vkFreeMemory(ns.vk.device, ns.fgDumpMem, nullptr);
    DestroyImage2D(ns.vk, ns.vk.proxyIn);
    DestroyImage2D(ns.vk, ns.vk.answerOut);
    CloseExport(ns.vk.proxyExportFd);
    CloseExport(ns.vk.answerExportFd);
    shm.hdr->genExportSeq.store(0);
    shm.hdr->genReq.store(0);
    DestroyImage2D(ns.vk, ns.vk.genOut);
    CloseExport(ns.vk.genExportFd);
    DestroyOpticalFlow(ns.vk, ns.flow);
    if (ns.vk.mvPipeLayout && vkDestroyPipelineLayout) vkDestroyPipelineLayout(ns.vk.device, ns.vk.mvPipeLayout, nullptr);
    if (ns.vk.mvDescLayout && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(ns.vk.device, ns.vk.mvDescLayout, nullptr);
    if (ns.vk.mvShaderFixed5 && vkDestroyShaderModule) vkDestroyShaderModule(ns.vk.device, ns.vk.mvShaderFixed5, nullptr);
    if (ns.vk.mvShaderFloat && vkDestroyShaderModule) vkDestroyShaderModule(ns.vk.device, ns.vk.mvShaderFloat, nullptr);
    if (ns.vk.semPrep && vkDestroySemaphore) vkDestroySemaphore(ns.vk.device, ns.vk.semPrep, nullptr);
    if (ns.vk.semFlow && vkDestroySemaphore) vkDestroySemaphore(ns.vk.device, ns.vk.semFlow, nullptr);
    if (ns.vk.cmdPoolFlow) vkDestroyCommandPool(ns.vk.device, ns.vk.cmdPoolFlow, nullptr);
    if (ns.vk.flowQuery) vkDestroyQueryPool(ns.vk.device, ns.vk.flowQuery, nullptr);
    if (ns.vk.queryStaging) vkDestroyBuffer(ns.vk.device, ns.vk.queryStaging, nullptr);
    if (ns.vk.queryMem) vkFreeMemory(ns.vk.device, ns.vk.queryMem, nullptr);
    if (ns.vk.uploadStaging) vkDestroyBuffer(ns.vk.device, ns.vk.uploadStaging, nullptr);
    if (ns.vk.readStaging) vkDestroyBuffer(ns.vk.device, ns.vk.readStaging, nullptr);
    if (ns.vk.uploadMem) vkFreeMemory(ns.vk.device, ns.vk.uploadMem, nullptr);
    if (ns.vk.readMem) vkFreeMemory(ns.vk.device, ns.vk.readMem, nullptr);
    if (vkDestroyFence) {
        for (uint32_t i = 0; i < VkCtx::kFenceRing; ++i)
            if (ns.vk.fences[i]) vkDestroyFence(ns.vk.device, ns.vk.fences[i], nullptr);
    }
    if (ns.vk.device) vkDestroyDevice(ns.vk.device, nullptr);
    if (ns.vk.instance) vkDestroyInstance(ns.vk.instance, nullptr);
    return 0;
}
