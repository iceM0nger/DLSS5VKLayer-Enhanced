// VK_LAYER_NV_dlssnr — Linux-side Vulkan layer (loaded by the host loader,
// including the one inside Wine/winevulkan). Hooks the swapchain lifecycle;
// on present, ships the frame to the Windows DLSSNR helper over shared
// memory and presents the neural-processed result.
//
// Enabled implicitly via enable_environment DLSSNR_ENABLE=1 (winevulkan
// rejects explicitly-named layers, so implicit enable is required under Wine).
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <unordered_map>
#include <vector>

#include "../../common/shm_protocol.h"
#include "composition.h"
#include "../../common/version.h"
#include "log.h"
#include "badge/badge_vk.h"
#include "osd/osd_vk.h"
#include "osd/sysstats.h"
#include "hotkey.h"
#include "pointer.h"
#include "warp/framewarp.h"
#include "warp/mouse.h"

#include <cmath>
#include "vk_table.h"

#include "../../common/platform.h"
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif

// The layer's name has to differ per architecture.
//
// The loader keys implicit layers by name, so two manifests claiming the same name are one layer to
// it: it keeps whichever it read first and then rejects it for the process's word size, reporting
// only "Requested layer VK_LAYER_NV_dlssnr was wrong bit-type" -- with the manifest that would have
// worked sitting unread beside it. Steam hit the same wall and answered it the same way, which is why
// its overlay is VK_LAYER_VALVE_steam_overlay_32 next to _64 rather than one name twice.
#ifdef DLSSNR_LAYER_32
#define VK_LAYER_NAME "VK_LAYER_NV_dlssnr_32"
#else
#define VK_LAYER_NAME "VK_LAYER_NV_dlssnr"
#endif

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
// Whether this program asked for the layer itself: VKLayer_DLSS5=1, as ENV_MOD and launch options set
// it. Without it, the layer was loaded by the auto-inject manifest and starts asleep (see Awake).
static bool EnvRequested() {
    static const bool enabled = [] {
        const char* mixed = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        const char* legacy = getenv("DLSSNR_ENABLE");
        return (mixed && mixed[0] == '1') || (upper && upper[0] == '1') ||
               (legacy && legacy[0] == '1');
    }();
    return enabled;
}

// Awake: doing its work. A program that asked for the layer is awake from its start; one the
// auto-inject manifest loaded passes every frame through untouched until the inject key or the
// window's Inject button wakes it.
static bool Awake() {
    return EnvRequested() || dlssnr::InjectedAwake().load(std::memory_order_relaxed);
}

// A copy that sleeps is in every Vulkan program, so it writes nothing to the log.
static bool LayerRequestedForLogging() { return Awake(); }

static void Log(const char* fmt, ...) {
    if (!LayerRequestedForLogging()) return;
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    // The same sink and lock as the composition's (log.h): one file, lines never interleaved.
    std::lock_guard<std::mutex> lk(dlssnr::LogMutex());
    dlssnr::WriteLogLine(dlssnr::LogSink(), buf);
}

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

static bool VerboseEnabled() {
    static const bool v = [] {
        const char* p = getenv("DLSSNR_VERBOSE");
        return p && p[0] == '1';
    }();
    return v;
}

static inline double NowMs() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Where each kind of call is right now, for the watchdog: a game frozen inside the layer logs nothing
// on its own, so a thread reports any of these that has not moved for two seconds. Off with
// DLSSNR_WATCHDOG=0.
struct StageMark {
    const char* kind;
    std::atomic<const char*> what{nullptr};
    std::atomic<double> since{0.0};
};
static StageMark g_stPresent{"present"}, g_stAcquire{"acquire"}, g_stSubmit{"submit"};
// The application's own waits (GPU idle, fences, timeline semaphores): passed straight on, only marked,
// so a program that hangs in one of them says which.
static StageMark g_stWait{"wait"};
// What the application does once its presents stop: still acquiring (and what it gets back), still
// submitting, or nothing (waiting on its own fence or semaphore, outside the layer).
static std::atomic<uint64_t> g_nAcquire{0}, g_nSubmit{0}, g_nPresent{0};
static std::atomic<int> g_lastAcquire{0};
static std::atomic<double> g_lastPresentAt{0.0};
static std::atomic<uint64_t> g_acqAtPresent{0}, g_subAtPresent{0};
// The application's device extensions that touch presenting or frame pacing, kept at vkCreateDevice
// (usually while the layer sleeps and logs nothing) and logged with the first generated frame.
static std::string g_appPacingExts;
static inline void Stage(StageMark& m, const char* what) {
    m.since.store(NowMs(), std::memory_order_relaxed);
    m.what.store(what, std::memory_order_relaxed);
}
static void StartWatchdog();

// Where a frame's time goes with frame generation on, summed and logged with the generated-frame count:
// the layer's compose (with the helper's round trip), then the generated frame's steps, the pacing hold
// and the real frame's own present.
enum { kTCompose, kTGenWait, kTGenAcquire, kTGenSubmit, kTGenPresent, kTHold, kTRealPresent, kTCount };
static double g_frameT[kTCount] = {};
static uint64_t g_frameTN = 0;

static inline void CpuYield() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

// ---------------------------------------------------------------------------
// Shared memory transport
// ---------------------------------------------------------------------------
struct ShmMap {
    // Three mappings rather than one.
    //
    // The file is a header followed by two pixel regions each large enough for the biggest frame the
    // protocol allows, which is a quarter of a gigabyte in total. Mapping all of it was fine on
    // 64-bit and is not on 32-bit: a 32-bit game has about 3 GB of address space and would be handing
    // a tenth of it to a reservation it never touches. Both region offsets are page-aligned by
    // construction, so each can be mapped on its own at the size actually in use -- a few megabytes
    // for a real frame instead of 265.
    dlssnr::plat::ShmFile file;
    ShmHeader* hdr = nullptr;
    uint8_t* inPixels = nullptr;
    uint8_t* outPixels = nullptr;
    size_t mappedFrameBytes = 0;
    // Frame generation's region (v24), mapped on first use at the size in use.
    uint8_t* genPixels = nullptr;
    size_t genMappedBytes = 0;
    uint32_t seq = 0;
    uint32_t timeouts = 0;

    // Liveness, so a game is never made to wait on a helper that is not there.
    uint32_t firstHeartbeat = 0;
    bool everAnswered = false;
    double retryAfterMs = 0.0;
    uint32_t lastHelperState = 0;  // the helper's state when last looked at (a restart: back to running)
    uint32_t lastControlSeq = 0;
    uint32_t lastHeartbeat = 0;

    // The pipelined transport (from DLSS5VKLayer-Plus): a request published and not waited for.
    // pendingReq is the request the helper has not answered yet, 0 when none is out; the rest is
    // what that request was, so the answer can be checked against it when it lands.
    uint32_t pendingReq = 0;
    uint32_t pendingW = 0, pendingH = 0;
    size_t pendingBytes = 0;
    bool pendingAnswerFd = false;
    double publishMs = 0.0;     // when the request was handed to the helper
    double recordMs = 0.0;      // when its pixels were recorded
    // How old, in presented frames, the answers being composed are.
    uint64_t frames = 0;
    uint64_t publishedAtFrame = 0;
    uint32_t lastAge = 1;
    uint64_t ageSum = 0;
    uint32_t ageCount = 0;
    uint32_t ageMax = 0;
    // Where the round trip goes; see dbgDetectLo in the protocol.
    double rtSum = 0.0, helperSum = 0.0, deferSum = 0.0;
    uint32_t rtCount = 0;
    bool dead = false;
    // The file path, kept so the dma-buf socket can be named beside it.
    std::string path;
};

// The folder the file lives in must really be ours: on Linux it is under /tmp, which anyone can write
// (see EnsurePrivateParent in common/platform.h). Anything else and we refuse rather than create the
// file inside it.
static bool EnsureParentDir(const std::string& path) {
    std::string why;
    if (dlssnr::plat::EnsurePrivateParent(path, &why)) return true;
    Log("[shm] %s", why.c_str());
    return false;
}

// Maps a file range, trying a hint address first (Linux, 64-bit): successive 2 MiB-aligned slots
// until one is free. The hint is 64 KiB-aligned and MAP_FIXED_NOREPLACE either takes that exact
// address or fails, so a success is a pointer the driver will accept for VK_EXT_external_memory_host
// -- NVIDIA demands minImportedHostPointerAlignment, which is 64 KiB. If every slot is taken the
// plain map still works; the composition checks the pointer's alignment and falls back to staging.
// Windows puts every view on a 64 KiB boundary by itself.
static void* ShmMapAligned(const dlssnr::plat::ShmFile& f, uint64_t offset, size_t want, uintptr_t hint) {
    return dlssnr::plat::ShmMapView(f, offset, want, hint);
}

// Maps the two pixel regions at the size this frame needs, remapping when the size changes.
static bool ShmMapFrames(ShmMap& s, size_t bytes) {
    if (s.mappedFrameBytes >= bytes && s.inPixels && s.outPixels) return true;
    if (bytes > kMaxFrame) return false;

    // Round up so a small change in resolution does not remap every frame, and to a 64 KiB multiple so
    // a host-pointer import of the whole region (whose allocation size must be a multiple of the
    // driver's import alignment) stays inside the mapping.
    const size_t kImportAlign = 65536;
    const size_t want = ((bytes + kImportAlign - 1) / kImportAlign) * kImportAlign;

    if (s.inPixels) dlssnr::plat::ShmUnmapView(s.inPixels, s.mappedFrameBytes);
    if (s.outPixels) dlssnr::plat::ShmUnmapView(s.outPixels, s.mappedFrameBytes);
    s.inPixels = s.outPixels = nullptr;
    s.mappedFrameBytes = 0;

    // The file offsets of both regions are already 64 KiB multiples (v7 of the protocol moved the
    // header to 64 KiB and kMaxFrame is an exact multiple); what the kernel adds is the address.
#if UINTPTR_MAX > 0xFFFFFFFFull
    const uintptr_t kHint = UINT64_C(0x200000000000);
    const uintptr_t outHint = kHint + size_t(130) * (2u << 20) + ((want + ((2u << 20) - 1)) & ~size_t((2u << 20) - 1));
#else
    const uintptr_t kHint = 0, outHint = 0;
#endif

    void* in = ShmMapAligned(s.file, kHeaderBytes, want, kHint);
    if (!in) { Log("[shm] could not map the input region (%zu bytes)", want); return false; }

    void* out = ShmMapAligned(s.file, uint64_t(kHeaderBytes) + kMaxFrame, want, outHint);
    if (!out) {
        dlssnr::plat::ShmUnmapView(in, want);
        Log("[shm] could not map the output region (%zu bytes)", want);
        return false;
    }

    s.inPixels = (uint8_t*) in;
    s.outPixels = (uint8_t*) out;
    s.mappedFrameBytes = want;
    return true;
}

// The generated frame's region, read-only in practice, mapped at the size this frame needs.
static bool ShmMapGen(ShmMap& s, size_t bytes) {
    if (s.genPixels && s.genMappedBytes >= bytes) return true;
    if (!s.file.Open() || bytes > kGenRegion) return false;
    const size_t want = ((bytes + 65535) / 65536) * 65536;
    if (s.genPixels) dlssnr::plat::ShmUnmapView(s.genPixels, s.genMappedBytes);
    s.genPixels = nullptr;
    s.genMappedBytes = 0;
    void* p = dlssnr::plat::ShmMapView(s.file, kGenOffset, want);
    if (!p) {
        Log("[shm] could not map the generated frame's region (%zu bytes)", want);
        return false;
    }
    s.genPixels = (uint8_t*) p;
    s.genMappedBytes = want;
    return true;
}

static bool RepaintForced() {
    static const bool forced = [] {
        const char* v = getenv("DLSSNR_IDLE_REPAINT");
        return v && v[0] == '1';
    }();
    return forced;
}

static bool ShmOpen(ShmMap& s) {
    if (s.hdr) return true;
    const char* path = getenv("DLSSNR_SHM");
    std::string p = (path && *path) ? path : ShmDefaultPath();
    if (!EnsureParentDir(p)) return false;
    // The file still spans the whole protocol -- the offsets are fixed and both sides agree on them --
    // but it is sparse, so the size on disk is what has actually been written.
    dlssnr::plat::ShmFile file;
    if (!dlssnr::plat::ShmOpenFile(p, ShmTotalBytes(), &file)) {
        Log("[shm] open %s failed", p.c_str());
        return false;
    }
    void* m = dlssnr::plat::ShmMapView(file, 0, kHeaderBytes);
    if (!m) {
        Log("[shm] mapping the header failed");
        dlssnr::plat::ShmCloseFile(&file);
        return false;
    }
    s.file = file;
    s.hdr = (ShmHeader*)m;
    // A mapping left by an older build has a different magic, a different version, or a header
    // laid out differently; re-initialising is the only safe reading of any of those.
    //
    // But say so, loudly. A live process on the other side of the mismatch keeps re-initialising the
    // other way, and the two then silently reset each other's settings forever -- the layer keeps
    // composing with its old field set and every setting the newer side writes is invisible. That is
    // indistinguishable from "the new feature does nothing", which is how a stale layer reads until
    // someone checks the log.
    if (s.hdr->magic.load() != kShmMagic || s.hdr->version.load() != kShmVersion ||
        s.hdr->passes.load() == 0) {
        if (s.hdr->magic.load() == kShmMagic && s.hdr->version.load() != kShmVersion)
            Log("[shm] header is version %u but this layer is v%u -- another process is out of date, "
                "re-initialising it; update the layer, the helper and the GUI together",
                s.hdr->version.load(), kShmVersion);
        ShmInitDefaults(s.hdr);
    }
    s.lastHeartbeat = s.hdr->heartbeat.load();
    s.firstHeartbeat = s.lastHeartbeat;
    s.path = p;
    Log("[shm] attached %s seq_req=%u seq_resp=%u", p.c_str(),
        s.hdr->seq_req.load(), s.hdr->seq_resp.load());
    return true;
}

static bool ShmNeuralEnabled(ShmMap& s) {
    if (!ShmOpen(s)) return true;
    if (s.hdr->quit.load()) { s.dead = true; return false; }
    const uint32_t ctrl = s.hdr->controlSeq.load();
    if (ctrl != s.lastControlSeq) {
        s.lastControlSeq = ctrl;
        if (s.dead && ::ShmNeuralEnabled(s.hdr)) {
            s.dead = false;
            s.timeouts = 0;
            Log("[shm] control changed, re-enabling");
        }
    }
    // A helper that has just come back (a restart for a new frame generation mode): try again now, not
    // after the 5 s pause, which kept neural rendering off for five seconds after every restart.
    {
        const uint32_t hs = s.hdr->helperState.load();
        if (hs != s.lastHelperState) {
            const bool back = hs == kHelperRunning && s.lastHelperState != kHelperRunning;
            s.lastHelperState = hs;
            if (back && s.dead && ::ShmNeuralEnabled(s.hdr)) {
                s.dead = false;
                s.timeouts = 0;
                Log("[shm] the helper is running again, trying again");
            }
        }
    }
    const uint32_t hb = s.hdr->heartbeat.load();
    if (hb != s.lastHeartbeat) {
        s.lastHeartbeat = hb;
        // A heartbeat alone is not a reason to try again immediately. The helper ticks it while it
        // sits idle, so a helper that is up but not answering used to re-enable the layer the moment
        // it had given up -- which cost the game another round of full-length waits, over and over.
        // That is the stutter: recover, stall, give up, recover.
        if (s.dead && NowMs() >= s.retryAfterMs && ::ShmNeuralEnabled(s.hdr)) {
            s.dead = false;
            s.timeouts = 0;
            Log("[shm] helper heartbeat, trying again");
        }
    }
    if (s.dead) return false;
    return ::ShmNeuralEnabled(s.hdr);
}

// One round trip: publish the proxy, wait for the model's answer, copy it back.
//
// What crosses is the proxy at the model's own resolution, always R8G8B8A8_UNORM and always
// display-referred, because the encode has already done that work on the GPU. The helper therefore
// never has to know what format the game presents in, and the working scale reduces this copy
// quadratically -- which on this transport is the difference the setting actually buys.
// Take this process's own reference on a dma-buf another process exported: procfs opens a fresh
// descriptor for the same buffer. Same uid and a permissive yama setting are what make the open
// work; where it does not, the caller falls back and nothing else changes.
// Adopt a descriptor the helper exported. The primary route is pidfd_getfd, which duplicates a
// descriptor straight out of the helper's table -- the only way to receive a dma-buf, since those
// live on an anonymous filesystem that cannot be reopened by path. The old route (opening
// /proc/<pid>/fd/<n>) is kept as a fallback for kernels predating pidfd; it works for ordinary
// files even though it cannot see dma-bufs. Both need the same uid and a permissive yama.
static int AdoptPeerFd(uint32_t pid, uint32_t fd) {
#ifdef _WIN32
    // Windows: the helper's NT handle to its exported memory, duplicated into this process. Same user,
    // so PROCESS_DUP_HANDLE is granted; the handle value rides in the header's fd field.
    if (!pid || fd == 0) return -1;
    HANDLE helper = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
    if (!helper) {
        const DWORD err = GetLastError();
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 3)
            Log("[fd] cannot open the helper (pid %u) to take its image handles: error %lu%s", pid,
                (unsigned long) err,
                err == ERROR_ACCESS_DENIED ? " -- the helper or the GUI is running as Administrator and the "
                                             "game is not; start the GUI normally (not as Administrator)"
                                           : "");
        return -1;
    }
    HANDLE out = nullptr;
    const BOOL ok = DuplicateHandle(helper, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(fd)),
                                    GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS);
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(helper);
    if (!ok) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 3) Log("[fd] DuplicateHandle from the helper failed: error %lu", (unsigned long) err);
        return -1;
    }
    return static_cast<int>(reinterpret_cast<intptr_t>(out));
#else
    if (!pid || fd == 0 || fd > 1000000u) return -1;
#ifdef __NR_pidfd_open
    const int pidfd = (int)syscall(__NR_pidfd_open, pid, 0);
    if (pidfd >= 0) {
        const int dup = (int)syscall(__NR_pidfd_getfd, pidfd, fd, 0);
        close(pidfd);
        if (dup >= 0) return dup;
    }
#endif
    char p[64];
    snprintf(p, sizeof(p), "/proc/%u/fd/%u", pid, fd);
    return open(p, O_RDWR | O_CLOEXEC);
#endif
}

// The exchange is on unless the environment says off; the helper and driver get the final say by
// what they publish.
static bool DmaBufEnabled() {
    // On Windows the same switch covers the Win32-handle exchange that stands in for dma-buf.
    static const bool on = [] {
        const char* v = getenv("DLSSNR_DMABUF");
        return !(v && !strcmp(v, "0"));
    }();
    return on;
}

// ---------------------------------------------------------------------------
// The pipelined transport: publish, and do not wait (ported from DLSS5VKLayer-Plus)
// ---------------------------------------------------------------------------
// The blocking round trip below is exact and it is also the whole frame cost: the game's GPU idles
// while the model runs. Publishing without waiting lets the two overlap, at the price of the answer
// being a few frames old when it lands -- which the composition answers by measuring the motion in
// between and moving the answer by it. Whether the input region may be written again is not
// guessed: seq_resp says the helper has finished with the last request.
static bool ShmAnswerReady(ShmMap& s) {
    return s.hdr && s.pendingReq != 0 && s.hdr->seq_resp.load() >= s.pendingReq;
}

// Not only this path's own request: a synchronous round trip that timed out leaves its request with
// the helper, and publishing over it rewrites the region and the raster the helper is still reading
// (seen 2026-11-23 right after a swapchain rebuild). The helper's own counter says whether it is
// between frames. A helper that restarts sets seq_resp to seq_req, which frees this again.
static bool ShmInputFree(ShmMap& s) {
    if (!s.hdr) return false;
    if (s.pendingReq != 0 && s.hdr->seq_resp.load() < s.pendingReq) return false;
    return s.hdr->seq_resp.load() >= s.hdr->seq_req.load();
}

// The gap the user asked for between requests, in presented frames. DLSSNR_PUBLISH_STRIDE
// overrides it. Bounded, because a stride longer than the estimator can warp across is a worse
// picture rather than a smoother one.
static uint32_t ShmPublishStride(ShmMap& s) {
    static const int forced = [] {
        const char* v = getenv("DLSSNR_PUBLISH_STRIDE");
        return v && *v ? atoi(v) : -1;
    }();
    if (forced >= 0) return uint32_t(forced > 64 ? 64 : forced);
    if (!s.hdr) return 0;
    const uint32_t v = s.hdr->publishStride.load();
    return v > 64 ? 64 : v;
}

// How many presented frames the answer spent in flight, and where its round trip went.
static void ShmNoteAge(ShmMap& s) {
    const uint64_t age = s.frames - s.publishedAtFrame;
    {
        const double collect = NowMs();
        const double detect = BitsDouble(ShmLoad64(s.hdr->dbgDetectLo, s.hdr->dbgDetectHi));
        const double written = BitsDouble(ShmLoad64(s.hdr->dbgWrittenLo, s.hdr->dbgWrittenHi));
        const double rt = collect - s.publishMs;
        const double helper = written - detect;
        if (rt > 0.0 && helper >= 0.0 && helper <= rt) {
            s.rtSum += rt;
            s.helperSum += helper;
            s.deferSum += s.publishMs - s.recordMs;
            ++s.rtCount;
        }
    }
    s.lastAge = uint32_t(age ? age : 1);
    s.ageSum += age;
    s.ageMax = age > s.ageMax ? uint32_t(age) : s.ageMax;
    if (++s.ageCount >= 300) {
        if (TimeEnabled()) {
            Log("[pipe] answers are %.1f frames old on average, worst %u; request gap %u (0 = as soon as "
                "ready)", double(s.ageSum) / double(s.ageCount), s.ageMax, ShmPublishStride(s));
            if (s.rtCount) {
                const double n = double(s.rtCount);
                Log("[pipe] round trip %.2f ms = helper %.2f + handshake %.2f; the proxy was recorded "
                    "%.2f ms before it was published",
                    s.rtSum / n, s.helperSum / n, (s.rtSum - s.helperSum) / n, s.deferSum / n);
            }
        }
        s.rtSum = s.helperSum = s.deferSum = 0.0;
        s.rtCount = 0;
        s.ageSum = 0;
        s.ageCount = 0;
        s.ageMax = 0;
    }
}

// Take delivery of an answer that has already arrived. Never blocks. False when there was none, or
// when the one that arrived does not belong to the raster and transport this frame is using -- a
// rebuild between the publish and the answer makes it some other frame's bytes.
static bool ShmCollect(ShmMap& s, void* modelOut, uint32_t curW, uint32_t curH, size_t curBytes,
                       bool answerViaFdNow) {
    if (!ShmAnswerReady(s)) return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint32_t req = s.pendingReq;
    const bool ok = s.hdr->seq_ok.load() >= req && s.hdr->answeredW.load() == s.pendingW &&
                    s.hdr->answeredH.load() == s.pendingH && s.pendingW == curW && s.pendingH == curH &&
                    s.pendingBytes == curBytes && s.pendingAnswerFd == answerViaFdNow;
    ShmNoteAge(s);
    s.pendingReq = 0;
    s.timeouts = 0;
    if (!ok) {
        static std::atomic<uint32_t> n{0};
        if (n.fetch_add(1) < 8) Log("[pipe] answer %u not usable here (ok=%u)", req, s.hdr->seq_ok.load());
        return false;
    }
    s.everAnswered = true;
    if (!s.pendingAnswerFd && modelOut && modelOut != (void*) s.outPixels)
        std::memcpy(modelOut, s.outPixels, s.pendingBytes);
    return true;
}

// Hand over a frame whose pixels the GPU has already finished writing. Never blocks. The same
// publish the synchronous round trip makes, field for field.
static bool ShmPublish(ShmMap& s, uint32_t w, uint32_t h, size_t bytes, const void* proxy,
                       bool proxyInRegion, bool answerFromFd, bool hdrEncode) {
    if (s.dead || !s.hdr) return false;
    if (w > kMaxW || h > kMaxH || w < kMinW || h < kMinH) return false;
    if (bytes != size_t(w) * h * 4 && bytes != size_t(w) * h * 8) return false;
    if (s.hdr->quit.load()) { s.dead = true; return false; }
    if (!ShmMapFrames(s, bytes)) { s.dead = true; return false; }
    if (!proxyInRegion && proxy && proxy != (const void*) s.inPixels) std::memcpy(s.inPixels, proxy, bytes);
    s.hdr->width.store(w);
    s.hdr->height.store(h);
    s.hdr->format.store(1u);
    s.hdr->hdrEncode.store(hdrEncode ? 1u : 0u);
    const uint32_t req = s.hdr->seq_req.load() + 1;
    std::atomic_thread_fence(std::memory_order_release);
    s.hdr->seq_req.store(req);
    s.pendingReq = req;
    s.pendingW = w;
    s.pendingH = h;
    s.pendingBytes = bytes;
    s.pendingAnswerFd = answerFromFd;
    s.publishedAtFrame = s.frames;
    s.publishMs = NowMs();
    {
        static std::atomic<uint32_t> n{0};
        if (n.fetch_add(1) < 3)
            Log("[pipe] published request %u: %ux%u, %zu bytes, proxy %s, answer %s, hdr=%d "
                "(seq_resp=%u, helperState=%u)", req, w, h, bytes,
                proxyInRegion ? "via dma-buf" : (proxy == (const void*) s.inPixels ? "in region" : "copied"),
                answerFromFd ? "via dma-buf" : "shared memory", int(hdrEncode), s.hdr->seq_resp.load(),
                s.hdr->helperState.load());
    }
    return true;
}

// A request that has been out too long. The synchronous path would have timed out by now, and so
// does this: the request is written off and, after four in a row, the helper is treated as gone
// exactly as the synchronous path treats it.
static void ShmCheckPending(ShmMap& s) {
    if (!s.hdr || !s.pendingReq || ShmAnswerReady(s)) return;
    const bool helperPresent = s.hdr->helperState.load() != kHelperStopped;
    const double budgetMs = !helperPresent ? 250.0 : (s.everAnswered ? 1000.0 : 10000.0);
    if (NowMs() - s.publishMs < budgetMs) return;
    {
        static std::atomic<uint32_t> n{0};
        if (n.fetch_add(1) < 8)
            Log("[pipe] request %u unanswered after %.0f ms: seq_req=%u seq_resp=%u seq_ok=%u "
                "version=%u helperState=%u heartbeat=%u", s.pendingReq, NowMs() - s.publishMs,
                s.hdr->seq_req.load(), s.hdr->seq_resp.load(), s.hdr->seq_ok.load(),
                s.hdr->version.load(), s.hdr->helperState.load(), s.hdr->heartbeat.load());
    }
    s.pendingReq = 0;
    if (++s.timeouts >= 4) {
        s.dead = true;
        s.retryAfterMs = NowMs() + 5000.0;
        Log("[pipe] no answer in %.0f ms x4 (helper %s); passing frames through, retrying in 5s", budgetMs,
            helperPresent ? "is present but silent" : "not running");
    }
}

static bool ShmProcessFrame(ShmMap& s, uint32_t w, uint32_t h, size_t bytes, const void* proxy,
                          void* modelOut, bool proxyInRegion, bool answerFromFd, bool hdrEncode) {
    if (s.dead) return false;
    if (!ShmOpen(s)) { s.dead = true; return false; }
    if (w > kMaxW || h > kMaxH || w < kMinW || h < kMinH) return false;
    if (bytes != size_t(w) * h * 4 && bytes != size_t(w) * h * 8) return false;
    if (s.hdr->quit.load()) { s.dead = true; return false; }

    const bool time = TimeEnabled();
    const double t0 = NowMs();
    if (!ShmMapFrames(s, bytes)) { s.dead = true; return false; }
    // When the transport buffer IS this region (the imported case), or the proxy crossed as a
    // dma-buf instead, the GPU already wrote the bytes where they belong and there is nothing to
    // copy.
    if (!proxyInRegion && proxy != (const void*) s.inPixels) std::memcpy(s.inPixels, proxy, bytes);
    const double tCopy = NowMs();
    s.hdr->width.store(w);
    s.hdr->height.store(h);
    s.hdr->format.store(1u);  // RGBA byte order either way; the float path keeps the same swizzle
    // Say what the bytes ARE before announcing them: the helper sizes its read by this, never by
    // what it hopes the layer has switched to. The release fence below covers it like the pixels.
    s.hdr->hdrEncode.store(hdrEncode ? 1u : 0u);
    uint32_t req = s.hdr->seq_req.load() + 1;
    // The release pairs with the helper's acquire on seq_resp: everything this process wrote --
    // the proxy, whether by the GPU into the imported region or by the memcpy above -- is visible
    // to the helper before it sees the new request number. (The GPU's own write is fenced earlier,
    // by leg 1's vkWaitForFences; this fence covers the host-visible ordering across processes.)
    std::atomic_thread_fence(std::memory_order_release);
    s.hdr->seq_req.store(req);

    // How long this frame may wait, which is a question about whether anyone is listening.
    //
    // A live helper needs real time: the model is milliseconds of work and building its feature on the
    // first frame is far more than that. A helper that is not running needs none at all, and the old
    // fixed second-per-frame budget meant a game whose helper was simply not started froze for eight
    // seconds before the layer gave up. That is what this is for.
    // Is anything listening? The helper says so itself, from the moment it attaches until it exits,
    // which is the only signal that stays true while it is busy. Heartbeats do not: it stops ticking
    // them precisely while it is building the model's feature.
    const bool helperPresent = s.hdr->helperState.load() != kHelperStopped;

    // The first frame of a size is not like the others. It makes the helper load the model and build
    // a feature -- measured at 194 ms for a small frame and more for a large one -- against about 4 ms
    // once it is warm. Timing that out and giving up is how a working helper gets abandoned before it
    // has answered once.
    const bool warmingUp = !s.everAnswered;
    const double budgetMs = !helperPresent ? 20.0 : (warmingUp ? 10000.0 : 1000.0);

    // Wait for the helper (fail-open: present the original frame on timeout).
    const double tSignal = NowMs();
    for (;;) {
        if (s.hdr->seq_resp.load() >= req) {
            s.timeouts = 0;
            s.everAnswered = true;
            // The helper's GPU wrote the answer into this region (or the memcpy below reads the
            // staging copy of it); the acquire pairs with the helper's release before seq_resp.
            std::atomic_thread_fence(std::memory_order_acquire);
            // The helper answers even when it could not use the frame. seq_ok says whether the
            // answer is worth composing; when it is not, the game's own frame is what to present.
            // The echo says the answer was made for this raster: another swapchain (the Steam
            // overlay, or this one's predecessor mid-resize) may have had its request answered in
            // the meantime, and seq_resp only counts. Composing that answer here would copy a
            // different number of bytes into these surfaces -- the row-shifted colour garbage this
            // check exists to refuse.
            const bool ok = s.hdr->seq_ok.load() >= req && s.hdr->answeredW.load() == w &&
                            s.hdr->answeredH.load() == h;
            if (!ok) Log("[shm] helper could not use frame %u (ok=%u)", req, s.hdr->seq_ok.load());
            if (ok && !answerFromFd && modelOut != (void*) s.outPixels) std::memcpy(modelOut, s.outPixels, bytes);
            if (time) {
                static int frameNo = 0;
                if (++frameNo % TimeInterval() == 0) {
                    const double tDone = NowMs();
                    Log("[time] shm copy=%.2f signal=%.2f wait=%.2f total=%.2f ms",
                        tCopy - t0, tSignal - tCopy, tDone - tSignal, tDone - t0);
                }
            }
            return ok;
        }
        if (s.hdr->quit.load()) { s.dead = true; return false; }
        const double elapsed = NowMs() - tSignal;
        if (elapsed >= budgetMs) break;
        if (elapsed < 2.0) CpuYield();
        else std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    // Four rather than eight, and with a pause before the next attempt, so giving up costs a
    // fraction of a second and retrying costs that again only every few seconds.
    if (++s.timeouts >= 4) {
        s.dead = true;
        s.retryAfterMs = NowMs() + 5000.0;
        Log("[shm] no answer in %.0f ms x4 (helper %s); passing frames through, retrying in 5s "
            "(seq_req=%u seq_resp=%u heartbeat=%u)",
            budgetMs, helperPresent ? "is present but silent" : "not running",
            s.hdr->seq_req.load(), s.hdr->seq_resp.load(), s.hdr->heartbeat.load());
    }
    return false;
}

// ---------------------------------------------------------------------------
// Dispatch chains
// ---------------------------------------------------------------------------
struct InstanceChain {
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    bool surfaceMaintenance1 = false;
    // The application is a DX translator (vkd3d-proton or DXVK, by VkApplicationInfo's engine name).
    // On native Windows such a game crashed at start (GPU lost on its first frame) whenever an asleep
    // layer gave its swapchain the spare image for frame generation, so it gets one only once awake.
    bool translator = false;
    // What the game draws with, for the OSD's HOOK line: VULKAN, or the DirectX version a translator turns
    // into Vulkan (vkd3d-proton: DX12; DXVK: DX11, DX10 or DX9, by the d3d DLL the game loaded).
    const char* api = "VULKAN";

    // The instance-level entry points the composition needs, resolved once. Kept here rather than on
    // the device chain because this is where the VkInstance handle is in scope.
    dlssnr::InstanceTable table;

    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
};

#define DEVICE_FN_LIST(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkGetDeviceQueue2) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) X(vkQueuePresentKHR) X(vkQueueSubmit) X(vkQueueSubmit2) X(vkQueueWaitIdle) X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkGetFenceStatus) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) \
    X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkMapMemory) X(vkUnmapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdPipelineBarrier) X(vkDeviceWaitIdle) \
    X(vkAcquireNextImageKHR) X(vkReleaseSwapchainImagesEXT)

struct SwapchainState {
    std::vector<VkImage> images;
    // The window this swapchain presents to, if the game made its surface for an X11 or Win32 window
    // (pointer.h): the compare line can then be dragged with the mouse.
    dlssnr::NativeWindow window;
    // The queue this swapchain was last presented on, and a fence for the repaint's own acquire.
    // A repaint has to submit somewhere, and the only queue known to be right for a swapchain is
    // the one the application itself uses.
    VkQueue queue = VK_NULL_HANDLE;
    VkFence repaintFence = VK_NULL_HANDLE;
    // The repaint gave up on this swapchain. Its own switch, not passThrough: passThrough turns the
    // layer off for the swapchain entirely, so using it here stopped the composition for good over a
    // convenience that had merely run out of road.
    bool repaintOff = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    // HdrKind: what this swapchain's format and colour space say the frame carries. The float
    // swapchain holds linear light; a 10-bit one with a PQ colour space holds ST 2084 code.
    uint32_t hdrKind = kHdrNone;
    uint32_t width = 0, height = 0;
    // Two fences, not one. Leg 1's must be waited on before the proxy is handed to the helper --
    // the sequence number is the helper's only ordering signal, and it may not be bumped ahead of
    // the write it announces. Leg 2's needs no wait at all in its own frame: the present follows it
    // on the same queue, so the GPU orders them without the CPU. The wait moves to the start of the
    // next present, where the command buffer and the composed surfaces are reused, which takes a
    // full GPU stall out of the frame it belongs to.
    VkFence fenceLeg1 = VK_NULL_HANDLE;
    VkFence fenceLeg2 = VK_NULL_HANDLE;
    bool leg2Pending = false;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    // Reused by the present path; resizing only occurs when an unusual caller supplies more waits.
    std::vector<VkPipelineStageFlags> waitStages;
    bool ready = false;
    bool passThrough = false;

    // A ring for the pipelined path, so the present hook never waits for the work it just submitted.
    // Three slots: one being recorded, one in flight, one spare, so the only wait left is on a slot
    // three frames old. Separate from cb above, which the synchronous path keeps for itself.
    static constexpr uint32_t kRing = 3;
    VkCommandBuffer ring[kRing] = {};
    VkFence ringFence[kRing] = {};
    bool ringSubmitted[kRing] = {};
    uint64_t ringSerial[kRing] = {};
    uint64_t serial = 0;
    uint32_t ringSlot = 0;
    // A send recorded into a slot, published once that slot's GPU work has landed. The helper reads
    // those pages the moment it sees the sequence number, so the copy into them must be complete.
    uint32_t pendingSlot = kRing;
    uint64_t pendingSerial = 0;
    uint32_t pendingW = 0, pendingH = 0;
    size_t pendingBytes = 0;
    bool pendingProxyInRegion = false, pendingAnswerFd = false, pendingHdr = false;
    bool wasPipelined = false;

    // The pass. Owns every surface it needs, including the transport pair -- the shared-memory
    // regions themselves when the driver will import them, host-visible staging when it will not.
    std::unique_ptr<dlssnr::Composition> comp;
    // The "layer active" badge, built on first use; badgeOff once it could not be built here.
    std::unique_ptr<dlssnr::BadgeVk> badge;
    bool badgeOff = false;
    // ENV_MOD's small badge, lower right (see EnvModFade).
    std::unique_ptr<dlssnr::BadgeVk> envBadge;
    bool envBadgeOff = false;
    // The in-game keys' labels ("DLSS5-NR ON / OFF", "COMPARE ..."), one per BadgeKind, built on first
    // use. With neural rendering off nothing else is submitted, so they have their own small ring of
    // command buffers.
    std::unique_ptr<dlssnr::BadgeVk> labels[dlssnr::kBadgeKinds];
    bool labelsOff = false;
    static constexpr uint32_t kLabelRing = 3;
    VkCommandBuffer labelCb[kLabelRing] = {};
    VkFence labelFence[kLabelRing] = {};
    bool labelSubmitted[kLabelRing] = {};
    uint32_t labelSlot = 0;

    // Frame generation, stage 2: a swapchain image of our own per real frame, holding the frame
    // the helper generated between this answer and the previous one, presented half a frame before
    // the real one. Built on first use.
    VkCommandBuffer genCb = VK_NULL_HANDLE;
    VkFence genFence = VK_NULL_HANDLE;
    bool genPending = false;   // genCb submitted with genFence and not yet waited for
    VkSemaphore genAcquire = VK_NULL_HANDLE;
    bool genOff = false;       // gave up on this swapchain
    bool genReady = false;     // this frame's answer came with a generated frame
    // 3x-6x (v30): how many it came with, and where they are: 1 the imported image (stacked), 2 the
    // shared-memory region (genPx, genW x genH each, stacked). Each present picks one (GenPrepare).
    uint32_t genCount = 0;
    uint32_t genPrepared = 0;
    // v32: this present's generated frames are left to the present thread (the helper makes them after
    // the answer); genLaterReq is the request they belong to, 0 when none was sent.
    bool deferGen = false;
    uint32_t genLaterReq = 0;  // slot + 1 whose frame is already in the staging buffer (shared-memory route)
    uint32_t genWhere = 0;
    const uint8_t* genPx = nullptr;
    uint32_t genW = 0, genH = 0;
    bool extraImage = false;   // asked for one more image at creation
    bool translator = false;   // made by vkd3d-proton / DXVK (InstanceChain::translator)
    bool madeAsleep = false;   // such a swapchain made while the layer slept: left as the game asked
    uint32_t recreateAsks = 0; // presents answered VK_SUBOPTIMAL_KHR to have the game make a new one
    bool pNextLogged = false;
    char spareNote[160] = {};  // how the spare image went at creation, for a log written later (the
                               // layer is often asleep then, and logs nothing)
    double lastRealMs = 0.0;   // when the application last presented, and the gap between its presents
    double intervalMs = 0.0;
    // Streaming apps: the frame generation limit under consideration and since when (StreamCap).
    uint32_t capCandidate = 0;
    double capSinceMs = 0.0;
    // The last 1000 gaps: the "1% low" and "0.1% low" (the slowest 1% / 0.1% of them), and the OSD's graph.
    static constexpr uint32_t kGaps = 1000;
    static constexpr uint32_t kGraphGaps = 240;   // how many the graph shows
    float gaps[kGaps] = {};
    uint32_t gapCount = 0, gapPos = 0, gapsSincePublish = 0;
    uint64_t genShown = 0, genMissed = 0;

    // The in-game OSD (top-left), built when first shown; its text is repainted 4 times a second.
    std::unique_ptr<dlssnr::OsdVk> osd;
    bool osdOff = false;
    double osdNextMs = 0.0, osdBaseMs = 0.0, osdGraphNextMs = 0.0;
    uint64_t osdFrames = 0, osdBaseFrames = 0, osdBaseGen = 0;
    double osdGameFps = 0.0, osdGenFps = 0.0;
    float p99Ms = 0.0f;   // the slowest 1% of the gaps, as last measured
    float p999Ms = 0.0f;  // the slowest 0.1%

    // Frame warp (warp/framewarp.h), built when first used.
    std::unique_ptr<dlssnr::FrameWarpVk> warp;
    bool warpOff = false;
    // When the application presented its last two frames: a frame's picture is that of its present,
    // less the lead (WarpShiftFor). warpGen*: the pair the generated frames now being shown lie between,
    // set by whoever shows them (the present thread may still be on the last pair when the game presents).
    double warpCurMs = 0.0, warpPrevMs = 0.0;
    double warpGenPrevMs = 0.0, warpGenCurMs = 0.0;
    // Frame warp's figures for the log, every 10 s (RecordWarp).
    // The pace log (CountPresent, every 10 s): frames, the worst gap, and the layer's own overlay time.
    double paceLogMs = 0.0, paceWorstMs = 0.0, paceOverlayMs = 0.0, paceOverlayMax = 0.0;
    double paceWaitMs = 0.0, paceWaitMax = 0.0;
    uint32_t paceFrames = 0, paceOverlays = 0;
    double warpLogMs = 0.0, warpCpuMs = 0.0, warpShiftSum = 0.0;
    uint32_t warpN = 0, warpShiftMax = 0;
    uint64_t warpEvents = 0;
};

struct DeviceChain {
    InstanceChain* instance = nullptr;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice self = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr next_dpa = nullptr;

    // The same entry points again, in the form the composition takes them.
    dlssnr::DeviceTable table;

    // The loader's hook for installing a dispatch table on a dispatchable object a layer creates.
    // Handed to every layer in its own VkLayerDeviceCreateInfo node; see Hook_CreateDevice.
    PFN_vkSetDeviceLoaderData setDeviceLoaderData = nullptr;
#define X(name) PFN_##name name = nullptr;
    DEVICE_FN_LIST(X)
#undef X
    // vkWaitSemaphores under both its names, looked up when the program asks for them (Vulkan 1.2 or the
    // timeline semaphore extension; a device without either never gets the hook).
    std::atomic<PFN_vkWaitSemaphores> nextWaitSem{nullptr}, nextWaitSemKHR{nullptr};
    std::atomic<bool> inert{false};
    std::mutex lock;
    // Held around every vkAcquireNextImageKHR on this device, the application's and the layer's own.
    // Separate from `lock` because the application's acquire may block until a present frees an
    // image, and that present takes `lock`: holding `lock` across it hung Doom Eternal the moment
    // frame generation took the spare image. The layer's own acquires only try it, and skip when the
    // application is already waiting for an image.
    std::mutex acquireLock;

    // Composing a still frame again when the settings move under it. See the thread in
    // Hook_CreateDevice.
    std::thread repaintThread;
    std::atomic<bool> repaintRun{true};
    // Raised by the swapchain lifecycle, which cannot decline to take the lock the way a present
    // can. Creating or destroying a swapchain -- which is what going fullscreen does -- has to wait
    // for whoever holds it, and the repaint can be holding it across a transport rebuild, and that
    // rebuild waits for the device to go idle. The same cycle the present path had, on a path that
    // has no fail-open answer. So the repaint stands aside the moment this is up.
    std::atomic<bool> lifecycleWaiting{false};
    std::atomic<double> lastPresentMs{0.0};
    // Presents the application is inside right now. lastPresentMs is stamped on entry, so a single
    // present that runs long (frame generation's first frame took 730 ms in Doom Eternal) looked idle
    // to the repaint thread, which then took a swapchain image the game needed and hung it.
    std::atomic<int> presentsInFlight{0};
    uint32_t repaintSeenCtrl = 0;
    uint32_t repaintSeenTuning = 0;
    // A window to keep asking in, after a change the helper has to rebuild for.
    //
    // A model setting is latched when the feature is created, so the helper debounces and rebuilds;
    // a repaint that runs in the meantime composes with the model still loaded and answers with the
    // old look. The change is real and the redraw is real, which is what made this hard to see: the
    // frame counter moves and the picture does not.
    //
    // One follow-up is not enough either, because the helper rebuilds one pass at a time and spaces
    // them -- "pass 2 retuned; rebuilding it (spacing 250 ms)", then the next -- so a four-pass
    // rebuild runs well past a second. So this asks again every so often until the rebuild has had
    // time to finish, and the last of those carries the finished model.
    double repaintUntilMs = 0.0;
    double repaintNextMs = 0.0;
    bool repaintWasEnabled = true;   // so switching the effect off is itself a change to answer
    bool releaseImages = false;      // VK_EXT_swapchain_maintenance1 was enabled
    // VK_NV_device_diagnostic_checkpoints, for finding where the GPU was when the device was lost.
    PFN_vkCmdSetCheckpointNV vkCmdSetCheckpointNV = nullptr;
    PFN_vkGetQueueCheckpointDataNV vkGetQueueCheckpointDataNV = nullptr;
    std::unordered_map<VkSwapchainKHR, SwapchainState> swapchains;
    std::unordered_map<VkQueue, uint32_t> queueFamilies;
    ShmMap shm;
    uint64_t framesComposed = 0;
    uint64_t framesPassedThrough = 0;
    double holdEmaMs = 0.0;   // the pacing hold, smoothed, for the window
    double lastExtraMs = 0.0; // the last present's own extra time (generated frame and hold), left out
                              // of the application's measured frame interval
    // Phase 5: the dma-buf exchange. The export sequences last imported; a new sequence means the
    // image behind the descriptor changed and the reference is taken again.
    uint32_t proxySeqSeen = 0;
    uint32_t answerSeqSeen = 0;
    uint32_t genSeqSeen = 0;   // frame generation's crossing image

    // Frame generation's present thread (Linux). The game's present composes the real frame and hands
    // the rest -- the generated frames and then the real one, each at its step of the game's frame time
    // -- to this thread, and returns at once, so the game never waits out the spacing on its own thread
    // (which cost it half its frame rate at 2x). The next present waits for the job before it starts.
    struct PresentJob {
        VkQueue queue = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        SwapchainState* sc = nullptr;
        uint32_t imageIndex = 0;
        VkImage real = VK_NULL_HANDLE;
        uint32_t total = 0;          // generated frames
        uint32_t genReq = 0;         // v32: the request whose generated frames the thread waits for
        double warpCurMs = 0.0, warpPrevMs = 0.0;  // frame warp: this present's and the one before (CountPresent)
        // What the game's present carried, copied (see CopyPresentChain).
        VkStructureType idType{};
        uint64_t presentId = 0;
        bool hasId = false;
        VkStructureType fenceType{};
        VkFence fence = VK_NULL_HANDLE;
        bool hasFence = false;
        VkPresentModeKHR mode{};
        bool hasMode = false;
    };
    std::thread presentThread;
    std::mutex jobMutex;
    std::condition_variable jobCv;
    // The game's present holds `lock` from start to end; this is that lock, so ProcessPresent can let go of
    // it while it only waits for the helper's answer, and the present thread can show frames meanwhile.
    std::unique_lock<std::mutex>* gameLock = nullptr;
    bool jobQueued = false;      // a job waits for the thread (under jobMutex)
    bool jobRunning = false;     // the thread is showing one (under jobMutex)
    bool presentRun = true;      // under jobMutex
    PresentJob job;
    VkResult asyncResult = VK_SUCCESS;  // the last deferred real present's result, handed to the game next
};
static bool AsyncPresentEnabled();
static double WaitPresentJob(DeviceChain* dc, bool all);
static void StopPresentThread(DeviceChain* dc);
static bool IsStreamApp();

static std::unordered_map<VkInstance, InstanceChain> g_instances;
// Which window each surface was made for (under g_stateMutex), read when a swapchain is made on it.
static std::unordered_map<VkSurfaceKHR, dlssnr::NativeWindow> g_surfaceWindows;
static std::unordered_map<VkPhysicalDevice, InstanceChain*> g_phys;
static std::unordered_map<VkDevice, DeviceChain*> g_devices;
static std::atomic<bool> g_anyTranslator{false};  // some instance is vkd3d-proton / DXVK
static std::mutex g_stateMutex;

// The one swapchain allowed to drive the neural round trip, chosen as the largest in the process.
//
// The shared-memory channel carries a single raster at a time, but a process can present more than
// one swapchain -- the game window and the Steam overlay, or, mid-resize, the old and new windows at
// once. Feeding all of them through one channel makes the helper rebuild its model on every size
// switch and lets one swapchain be handed another's answer. The largest is the game; the rest present
// raw. The record is global rather than per-device because the overlay builds its own VkDevice.
struct PrimarySwap {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    uint64_t area = 0;
    double lastMs = 0.0;  // its last present
};
static PrimarySwap g_primary;
// Its own mutex, never nested with dc->lock or g_stateMutex, so the lock order in the present hook
// cannot invert against the device hooks.
static std::mutex g_primaryMutex;

// Adopts a larger swapchain, or any that presents while the primary has gone quiet; a present from
// anything else passes through untouched.
// Frame generation, stage 2. On when the helper says so (fgMode 1, which DLSSNR_MFG=1 sets at its
// start) or when this process has DLSSNR_MFG=1; DLSSNR_MFG=0 here keeps it off for this program.
static bool FrameGenWanted(DeviceChain* dc) {
    static const int env = [] {
        const char* v = getenv("DLSSNR_MFG");
        return v && *v ? atoi(v) : -1;
    }();
    if (env == 0 || !Awake()) return false;
    if (env >= 1) return true;
    return ShmOpen(dc->shm) && dc->shm.hdr->fgMode.load() >= 1;
}

// At swapchain creation: the spare image is also asked for while an auto-injected layer is still asleep
// but frame generation is set, because the swapchain outlives the wake-up. Without it, waking the layer
// with frame generation on hung Doom Eternal on Windows (see PresentGenerated).
static bool FrameGenWantedAtCreate(DeviceChain* dc) {
    if (FrameGenWanted(dc)) return true;
    static const int env = [] {
        const char* v = getenv("DLSSNR_MFG");
        return v && *v ? atoi(v) : -1;
    }();
    if (env == 0) return false;
    if (!dc->shm.hdr) {
        // Same rule as InjectPollAsleep: a sleeping copy opens only a header that is already ours, so it
        // can never re-initialise the user's settings.
        const char* path = getenv("DLSSNR_SHM");
        uint32_t head[2] = {0, 0};
        if (!dlssnr::plat::ShmReadHead((path && *path) ? path : ShmDefaultPath(), head) ||
            head[0] != kShmMagic || head[1] != kShmVersion)
            return false;
    }
    return ShmOpen(dc->shm) && dc->shm.hdr->fgMode.load() >= 1;
}

static bool ClaimPrimary(VkDevice device, VkSwapchainKHR swapchain, uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    const uint64_t area = uint64_t(w) * h;
    const double now = NowMs();
    if (g_primary.swapchain == swapchain && g_primary.device == device) {
        g_primary.lastMs = now;
        return true;
    }
    // A primary that stopped presenting but still lives: chiaki-ng makes a new swapchain of the same
    // size for the stream and keeps the old one, which held the claim for good -- neural rendering,
    // compare and frame generation then never reached the stream. Half a second of silence hands it on.
    const bool quiet = g_primary.lastMs > 0.0 && now - g_primary.lastMs > 500.0;
    if (g_primary.swapchain != VK_NULL_HANDLE && area <= g_primary.area && !quiet) return false;
    if (g_primary.swapchain != VK_NULL_HANDLE)
        Log("[layer] swapchain %p takes over as primary from %p (%s)", (void*)swapchain, (void*)g_primary.swapchain,
            area > g_primary.area ? "larger" : "the old one went quiet");
    g_primary.device = device;
    g_primary.swapchain = swapchain;
    g_primary.area = area;
    g_primary.lastMs = now;
    return true;
}

// Whether this swapchain is the one driving the channel, asked without claiming it.
static bool IsPrimary(VkDevice device, VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    return g_primary.swapchain == swapchain && g_primary.device == device;
}

static void ReleasePrimary(VkDevice device, VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lk(g_primaryMutex);
    if (g_primary.swapchain == swapchain && g_primary.device == device) g_primary = PrimarySwap{};
}

// Where this copy of the layer was loaded from, for the duplicate check below.
static std::string LayerObjectPath() {
    return dlssnr::plat::ModulePath((const void*)&LayerObjectPath);
}

// True when a *different* copy of this layer is already in the chain.
//
// Local packaging installs an implicit-layer manifest pointing at the build tree while install.sh installs
// another pointing at the install prefix, and the loader honours both: two copies of the layer, two
// present hooks, two full round trips, and a single shared-memory file with two writers racing on
// one sequence number. Only the first copy stays live; the rest declare themselves inert and pass
// everything through, which turns a corrupted picture or a hang into one warning line.
//
// The claim is the object's own path rather than a bare flag, so a second call into the same copy --
// which is legal, the loader may negotiate more than once -- is told apart from a second copy. It is
// prefixed with the id of this process image because the environment is inherited: a 64-bit launcher
// with the layer that starts a 32-bit game would otherwise hand its claim to the game's own copy and
// turn it inert. The kernel places fresh random bytes (AT_RANDOM) at every exec, so the id changes for
// a child process and for a program exec'd in place, and stays equal for both copies of one image.
static bool DuplicateLayerCopy() {
    static const bool dup = [] {
        const std::string self = LayerObjectPath();
        std::string image = dlssnr::plat::ImageId() + ":";
        const char* claimed = getenv("DLSSNR_LAYER_OBJECT");
        if (claimed && strncmp(claimed, image.c_str(), image.size()) == 0) {
            const char* other = claimed + image.size();
            if (self.empty() || self == other) return false;
            Log("[layer] another copy is already loaded from %s; this copy (%s) stays inert. "
                "Remove one of the implicit-layer manifests.", other, self.c_str());
            return true;
        }
        if (!self.empty()) {
#ifdef _WIN32
            _putenv_s("DLSSNR_LAYER_OBJECT", (image + self).c_str());
#else
            setenv("DLSSNR_LAYER_OBJECT", (image + self).c_str(), 1);
#endif
        }
        return false;
    }();
    return dup;
}

// One set of keyboards for the process, however many devices the game creates.
static dlssnr::Hotkeys g_hotkeys;

// The key to watch, from the header if the interface has set one and from the environment otherwise,
// so it can be bound in a launch option without the interface being involved.
static uint32_t ToggleKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_TOGGLE_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->toggleKey.load() : 0u;
}

// Polled before anything asks whether the pass is enabled, because asking first would make turning it
// off a one-way door: the early return would skip the very code that reads the key to turn it back on.
// Overlay timing, shared by the "active" badge and the toggle-key labels (see RecordBadge).
static double g_badgeStartMs = 0.0;
static double g_lastComposedMs = -1.0e9;
static bool g_skipNextBadge = false;   // the toggle key's own label already says NR is back
static double g_toggleMs = -1.0e9;
static dlssnr::BadgeKind g_labelKind = dlssnr::BadgeKind::NrOn;   // which label the keys last asked for
static std::string g_labelText;   // the Passes label's text ("PASSES 3")

// The compare view's key: DLSSNR_COMPARE_KEY, else the header (the interface's setting).
static uint32_t CompareKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_COMPARE_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->compareKey.load() : 0u;
}

// The OSD's key: DLSSNR_OSD_KEY, else the header (F10 unless the interface says otherwise).
static uint32_t OsdKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_OSD_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->osdKey.load() : 0u;
}

// The keys that move the compare line while held: DLSSNR_COMPARE_LEFT_KEY / DLSSNR_COMPARE_RIGHT_KEY,
// else the header ([ and ] unless the window says otherwise).
static uint32_t CompareLeftKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_COMPARE_LEFT_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->compareLeftKey.load() : 0u;
}

static uint32_t CompareRightKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_COMPARE_RIGHT_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->compareRightKey.load() : 0u;
}

// The pass keys (one more / one fewer, while comparing): DLSSNR_PASS_UP_KEY / DLSSNR_PASS_DOWN_KEY, else the header.
static uint32_t PassUpKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_PASS_UP_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->passUpKey.load() : 0u;
}

static uint32_t PassDownKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_PASS_DOWN_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->passDownKey.load() : 0u;
}

// Frame generation's key (off / 2x): DLSSNR_FG_KEY, else the header (unbound unless the window sets it).
static uint32_t FgKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_FG_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->fgKey.load() : 0u;
}

// The frame warp key: DLSSNR_WARP_KEY, else the header.
static uint32_t WarpKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_WARP_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->warpKey.load() : 0u;
}

// The auto-inject key (wake / sleep): DLSSNR_INJECT_KEY, else the header.
static uint32_t InjectKey(const ShmHeader* hdr) {
    static const uint32_t fromEnv = [] {
        const char* v = getenv("DLSSNR_INJECT_KEY");
        return v && *v ? dlssnr::KeyCodeFromName(v) : 0u;
    }();
    if (fromEnv) return fromEnv;
    return hdr ? hdr->injectKey.load() : 0u;
}

// ── auto-inject ──
// Only one auto-injected program is awake at a time: the one that woke names itself in injectOwner
// and keeps injectBeatMs fresh, and the others leave it alone while the beat is fresh. The token is
// random rather than the process id, because a program inside the Steam Runtime container sees its
// own process ids.
static uint32_t InjectToken() {
    static const uint32_t token = dlssnr::plat::ProcessToken();
    return token;
}

// CLOCK_MONOTONIC in milliseconds, low 32 bits: the clock the window reads as well.
static uint32_t MonoMs32() { return uint32_t(uint64_t(NowMs())); }

// A beat older than this is a program that has quit, crashed, or stopped presenting and repainting.
static constexpr uint32_t kInjectBeatFreshMs = 2000;

static bool InjectOwnerFresh(const ShmHeader* h, uint32_t owner) {
    return owner != 0 && uint32_t(MonoMs32() - h->injectBeatMs.load()) < kInjectBeatFreshMs;
}

// The inject request this program has already answered, so a request is acted on once.
static uint32_t g_injectSeqSeen = 0;
// Whether g_injectSeqSeen has been taken from the header yet. Set apart from "the header is open": the
// header can be opened earlier (at swapchain creation, for frame generation), and a request made before
// this program first looked must still not be answered by it -- that is how Doom Eternal woke by itself
// 3 s after starting, on the Inject click from the previous session.
static bool g_injectSeqPrimed = false;
// When this sleeping program's bid in the current wake round is settled (0: no bid out).
static double g_injectDecideMs = 0.0;
static uint32_t g_injectArea = 0;
// While the ASLEEP label fades, the frames still go through the labelled pass-through.
static double g_asleepLabelUntilMs = -1.0e9;

// A label in the lower-left corner for 3 s; the big badge stands down so the two never overlap.
static void ShowLabel(dlssnr::BadgeKind kind) {
    g_toggleMs = NowMs();
    g_labelKind = kind;
    g_badgeStartMs = -1.0e9;
}

static void InjectSleep(ShmHeader* h, const char* why) {
    Log("[inject] asleep again (%s); frames pass through untouched", why);
    h->injectQuietMs.store(MonoMs32() + 1000u);
    dlssnr::InjectedAwake().store(false);
    uint32_t self = InjectToken();
    h->injectOwner.compare_exchange_strong(self, 0u);
    ShowLabel(dlssnr::BadgeKind::Asleep);
    g_asleepLabelUntilMs = NowMs() + 3300.0;
}

// The layer's own copy-based shift (FrameWarpVk), replaced by NVIDIA latewarp in the helper in 0.8.0: the
// Frame Warp switch no longer runs it. DLSSNR_WARP_TEST=1 still does, for comparison.
static bool WarpUnfrozen() {
    static const bool v = [] {
        const char* e = getenv("DLSSNR_WARP_TEST");
        return e && e[0] == '1';
    }();
    return v;
}

static void PollHotkeys(DeviceChain* dc) {
    if (!ShmOpen(dc->shm) || !dc->shm.hdr) return;
    ShmHeader* h = dc->shm.hdr;

    // Auto-inject, for a program that was woken: the inject key and the window's Inject button put it
    // back to sleep, and so does another program being injected after it. While awake it keeps its
    // beat fresh, which is how the window and the other programs know it is still there.
    if (!EnvRequested() && Awake()) {
        const uint32_t self = InjectToken();
        const uint32_t owner = h->injectOwner.load();
        const char* why = nullptr;
        const uint32_t seq = h->injectSeq.load();
        if (seq != g_injectSeqSeen) {
            g_injectSeqSeen = seq;
            if (h->injectWant.load() == 2) why = "the window";
        }
        const uint32_t ikey = InjectKey(h);
        if (ikey && g_hotkeys.Pressed(ikey)) why = dlssnr::KeyNameFromCode(ikey);
        if (owner != self && InjectOwnerFresh(h, owner)) why = "another program was injected";
        if (why) {
            InjectSleep(h, why);
            return;
        }
        uint32_t none = 0;
        if (owner == 0) h->injectOwner.compare_exchange_strong(none, self);
        h->injectBeatMs.store(MonoMs32());
    }

    const uint32_t key = ToggleKey(h);
    if (key && g_hotkeys.Pressed(key)) {
        const bool wasOn = h->enabled.load() != 0;
        h->enabled.store(wasOn ? 0u : 1u);
        h->controlSeq.fetch_add(1);
        Log("[hotkey] %s -> neural rendering %s", dlssnr::KeyNameFromCode(key), wasOn ? "off" : "on");
        ShowLabel(wasOn ? dlssnr::BadgeKind::NrOff : dlssnr::BadgeKind::NrOn);
        g_skipNextBadge = !wasOn;  // the label already says NR is back
    }

    // Compare: off <-> the last compare mode used (wipe until one has been). The same key on both
    // keys' settings is ignored here, so one press cannot do two things.
    const uint32_t ckey = CompareKey(h);
    if (ckey && ckey != key && g_hotkeys.Pressed(ckey)) {
        static uint32_t lastMode = 2;  // wipe
        const uint32_t mode = h->compareMode.load();
        uint32_t next = 0;
        if (mode == 1 || mode == 2) lastMode = mode;
        else next = lastMode;
        h->compareMode.store(next);
        h->controlSeq.fetch_add(1);
        Log("[hotkey] %s -> compare %s", dlssnr::KeyNameFromCode(ckey),
            next == 0 ? "off" : next == 1 ? "side by side" : "wipe");
        ShowLabel(next == 0 ? dlssnr::BadgeKind::CompareOff
                            : next == 1 ? dlssnr::BadgeKind::CompareSide : dlssnr::BadgeKind::CompareWipe);
    }

    // The compare line, moved while its key is held and only while the compare view is on. A tap moves it
    // one step (1%); held past a fifth of a second it glides at half the screen a second, by the time
    // between polls rather than per frame, so the speed is the same at 30 and 300 fps. Written to the
    // header, so the window's Split slider follows it and the composition picks it up next frame.
    {
        static double lastMs = 0.0, heldSinceMs = 0.0;
        static int lastDir = 0;
        const double now = NowMs();
        const double dt = lastMs > 0.0 ? std::min(now - lastMs, 100.0) : 0.0;
        lastMs = now;
        int dir = 0;
        if (h->compareMode.load() != 0) {
            const uint32_t lkey = CompareLeftKey(h), rkey = CompareRightKey(h);
            const bool left = lkey && lkey != key && lkey != ckey && g_hotkeys.Held(lkey);
            const bool right = rkey && rkey != key && rkey != ckey && rkey != lkey && g_hotkeys.Held(rkey);
            dir = (right ? 1 : 0) - (left ? 1 : 0);
        }
        if (dir != 0) {
            float split = BitsToFloat(h->compareSplitBits.load());
            if (!(split >= 0.0f && split <= 1.0f)) split = 0.5f;
            float step = 0.0f;
            if (dir != lastDir) {
                heldSinceMs = now;
                step = 0.01f;
            } else if (now - heldSinceMs > 200.0) {
                step = float(0.5 * dt / 1000.0);
            }
            const float next = std::min(1.0f, std::max(0.0f, split + float(dir) * step));
            if (next != split) h->compareSplitBits.store(FloatToBits(next));
        }
        lastDir = dir;
    }

    // Passes: one more or one fewer, only while the compare view is on (so the arrows stay the game's
    // otherwise), between 1 and what the helper's VRAM budget allows. A PASSES n label says the count.
    if (h->compareMode.load() != 0) {
        const uint32_t ukey = PassUpKey(h), dkey = PassDownKey(h);
        const bool up = ukey && ukey != key && ukey != ckey && g_hotkeys.Pressed(ukey);
        const bool down = dkey && dkey != key && dkey != ckey && dkey != ukey && g_hotkeys.Pressed(dkey);
        if (up != down) {
            const uint32_t ceiling = h->helperPassCeiling.load();
            const uint32_t most = ceiling ? std::min<uint32_t>(ceiling, kMaxPasses) : kMaxPasses;
            const uint32_t now = std::max<uint32_t>(1, h->passes.load());
            const uint32_t next = up ? std::min(most, now + 1) : std::max<uint32_t>(1, now - 1);
            if (next != now) {
                h->passes.store(next);
                h->controlSeq.fetch_add(1);
            }
            char text[32];
            snprintf(text, sizeof(text), "PASSES %u", next);
            g_labelText = text;
            Log("[hotkey] %s -> %s", dlssnr::KeyNameFromCode(up ? ukey : dkey), text);
            ShowLabel(dlssnr::BadgeKind::Passes);
        }
    }

    // The OSD: shown or hidden. Stored in the header, so the window's switch follows it.
    const uint32_t okey = OsdKey(h);
    if (okey && okey != key && okey != ckey && g_hotkeys.Pressed(okey)) {
        const bool shown = h->osdShown.load() != 0;
        h->osdShown.store(shown ? 0u : 1u);
        h->controlSeq.fetch_add(1);
        Log("[hotkey] %s -> OSD %s", dlssnr::KeyNameFromCode(okey), shown ? "hidden" : "shown");
    }

    // Frame generation: off <-> the last mode on (2x ... 6x), as the window's choice does. A game that was started with it off
    // has no spare swapchain image until it recreates its swapchain (a resolution change, or a
    // restart); until then some generated frames are skipped.
    const uint32_t fkey = FgKey(h);
    if (fkey && fkey != key && fkey != ckey && fkey != okey && g_hotkeys.Pressed(fkey)) {
        // Back on at the mode it had (2x ... 6x), 2x when it was never on.
        const uint32_t was = h->fgMode.load();
        const bool on = was != 0;
        uint32_t lastOn = on ? was : h->fgLastOn.load();
        if (lastOn < 1 || lastOn > 5) lastOn = 1;
        if (on) h->fgLastOn.store(was);
        h->fgMode.store(on ? 0u : lastOn);
        h->controlSeq.fetch_add(1);
        if (on)
            Log("[hotkey] %s -> frame generation off", dlssnr::KeyNameFromCode(fkey));
        else
            Log("[hotkey] %s -> frame generation %ux", dlssnr::KeyNameFromCode(fkey), lastOn + 1);
        ShowLabel(on ? dlssnr::BadgeKind::FgOff : dlssnr::BadgeKind::FgOn);
    }

    // Frame warp: on <-> off, as the window's switch, with a FRAME WARP label.
    const uint32_t wkey = WarpKey(h);
    if (wkey && wkey != key && wkey != ckey && wkey != okey && wkey != fkey && g_hotkeys.Pressed(wkey)) {
        const bool on = h->warpOn.load() != 0;
        h->warpOn.store(on ? 0u : 1u);
        h->controlSeq.fetch_add(1);
        g_labelText = on ? "FRAME WARP OFF" : "FRAME WARP ON";
        Log("[hotkey] %s -> frame warp %s", dlssnr::KeyNameFromCode(wkey), on ? "off" : "on");
        ShowLabel(dlssnr::BadgeKind::Passes);
    }
}

// The compare line, dragged with the mouse (wipe only). A press of the left button near the line takes
// it, and until the button is let go the line follows the pointer across the game's window. The click
// still reaches the game too, so this is for a menu, a pause or a photo mode -- while a game holds the
// mouse for its camera the pointer does not move, and the keys are the way. DLSSNR_COMPARE_MOUSE=0
// turns it off.
static bool g_lineDrag = false;
static bool g_lineLeftWas = false;

static void PollCompareMouse(DeviceChain* dc, const VkPresentInfoKHR* present) {
    static const bool off = [] {
        const char* v = getenv("DLSSNR_COMPARE_MOUSE");
        return v && v[0] == '0';
    }();
    ShmHeader* h = dc->shm.hdr;
    if (off || !h || h->compareMode.load() != 2 || !present || !present->swapchainCount) {
        g_lineDrag = false;
        g_lineLeftWas = false;
        return;
    }
    auto sit = dc->swapchains.find(present->pSwapchains[0]);
    if (sit == dc->swapchains.end() || sit->second.window.kind == dlssnr::WindowKind::None) return;
    const dlssnr::PointerState p = dlssnr::QueryPointer(sit->second.window);
    if (!p.valid || p.w <= 0 || p.h <= 0) {
        g_lineDrag = false;
        g_lineLeftWas = false;
        return;
    }
    float split = BitsToFloat(h->compareSplitBits.load());
    if (!(split >= 0.0f && split <= 1.0f)) split = 0.5f;
    if (p.left && !g_lineLeftWas) {
        // The grab zone: the handle's radius (the shader's, in this window's pixels) plus a margin, the
        // whole height of the line.
        const double radius = std::min(40.0, std::max(14.0, p.h / 36.0));
        const bool nearLine = std::fabs(double(p.x) - double(split) * p.w) <= radius + 8.0;
        g_lineDrag = p.inside && nearLine;
        if (g_lineDrag) Log("[compare] line taken by the mouse at %d,%d", p.x, p.y);
    }
    if (!p.left) g_lineDrag = false;
    g_lineLeftWas = p.left;
    if (!g_lineDrag) return;
    const float next = std::min(1.0f, std::max(0.0f, (float(p.x) + 0.5f) / float(p.w)));
    if (std::fabs(next - split) > 1e-4f) h->compareSplitBits.store(FloatToBits(next));
}

// The game's name for the interface: the executable's file name without its folder or ".exe". Under
// Proton argv[0] is the Windows path of the game's .exe; a native game's is its binary.
static const std::string& GameName() {
    static const std::string name = dlssnr::plat::ProgramName();
    return name;
}

// Written when the stored name is not ours (first frame, or another process wrote its own).
static void PublishGameName(ShmHeader* h) {
    static uint32_t lastSeq = ~0u;
    if (!h || h->gameNameSeq.load() == lastSeq) return;
    ShmStoreString(h->gameNameSeq, h->gameName, kNameBytes, GameName().c_str());
    lastSeq = h->gameNameSeq.load();
}

// Whether this copy of the layer takes part at all. A program that asked for it (VKLayer_DLSS5=1)
// does; so does one the auto-inject manifest loaded, which is loaded only when that variable is not
// set and starts asleep. DLSSNR_DISABLE=1 keeps both out, as it keeps out the ordinary manifest.
static bool LayerEnabled() {
    static const bool e = [] {
        if (DuplicateLayerCopy()) return false;
        if (EnvRequested()) return true;
        const char* off = getenv("DLSSNR_DISABLE");
        return !(off && off[0] == '1');
    }();
    return e;
}

// Wake this program, unless another auto-injected one is awake and still beating.
static bool InjectWake(DeviceChain* dc, const char* why) {
    ShmHeader* h = dc->shm.hdr;
    const uint32_t self = InjectToken();
    uint32_t owner = h->injectOwner.load();
    if (owner != self && InjectOwnerFresh(h, owner)) return false;
    if (!h->injectOwner.compare_exchange_strong(owner, self)) return false;
    h->injectBeatMs.store(MonoMs32());
    g_injectSeqSeen = h->injectSeq.load();
    g_injectSeqPrimed = true;
    dlssnr::InjectedAwake().store(true);
    g_asleepLabelUntilMs = -1.0e9;
    Log("[inject] %s woken by %s", GameName().c_str(), why);
    PublishGameName(h);
    ShowLabel(dlssnr::BadgeKind::Injected);
    g_skipNextBadge = true;  // the label already says so
    return true;
}

// The one thing a sleeping copy does at a present: look for the inject key and the window's Inject
// button. Called with dc->lock held, like PollHotkeys.
//
// It never creates the shared memory file, which belongs to the helper and the window: it opens it
// once it exists, and looks for it at most once a second until then. Only a program presenting
// something the layer could work on takes part, and of those the one with the largest swapchain wins
// the round (see injectBid in shm_protocol.h), so a launcher drawing in the background stays asleep.
static void InjectPollAsleep(DeviceChain* dc) {
    if (!dc->shm.hdr) {
        static double nextLook = 0.0;
        const double now = NowMs();
        if (now < nextLook) return;
        nextLook = now + 1000.0;
        // Read the magic and the version first: ShmOpen re-initialises a header it does not
        // recognise, and a copy that is asleep in some program must never reset the user's settings
        // because the window or the helper is a different build.
        const char* path = getenv("DLSSNR_SHM");
        uint32_t head[2] = {0, 0};
        const bool ours = dlssnr::plat::ShmReadHead((path && *path) ? path : ShmDefaultPath(), head) &&
                          head[0] == kShmMagic && head[1] == kShmVersion;
        if (!ours || !ShmOpen(dc->shm) || !dc->shm.hdr) return;
    }
    ShmHeader* h = dc->shm.hdr;
    if (h->magic.load() != kShmMagic || h->version.load() != kShmVersion) return;
    if (!g_injectSeqPrimed) {
        g_injectSeqPrimed = true;
        g_injectSeqSeen = h->injectSeq.load();  // a request made before this program looked is not for it
        return;
    }

    // What this program could offer: its largest swapchain the layer can work on.
    uint64_t area = 0;
    for (auto& kv : dc->swapchains)
        if (!kv.second.passThrough) area = std::max<uint64_t>(area, uint64_t(kv.second.width) * kv.second.height);
    const uint32_t myArea = uint32_t(std::min<uint64_t>(area, 0xFFFFFFFFull));

    // The key starts a round, unless a program is awake or has just gone back to sleep on this press.
    const uint32_t ikey = InjectKey(h);
    if (ikey && g_hotkeys.Pressed(ikey) && myArea) {
        const uint32_t now32 = MonoMs32();
        const bool quiet = int32_t(h->injectQuietMs.load() - now32) > 0;
        if (!quiet && !InjectOwnerFresh(h, h->injectOwner.load())) {
            h->injectBid.store(0);
            h->injectWant.store(1);
            h->injectSeq.fetch_add(1);
        }
    }

    // A new round: bid, and decide a quarter of a second later. A second round started meanwhile (two
    // programs saw the same key) is simply joined again.
    const uint32_t seq = h->injectSeq.load();
    if (seq != g_injectSeqSeen) {
        g_injectSeqSeen = seq;
        g_injectDecideMs = 0.0;
        if (h->injectWant.load() == 1 && myArea) {
            uint32_t bid = h->injectBid.load();
            while (bid < myArea && !h->injectBid.compare_exchange_weak(bid, myArea)) {}
            g_injectArea = myArea;
            g_injectDecideMs = NowMs() + 250.0;
        }
    }
    if (g_injectDecideMs > 0.0 && NowMs() >= g_injectDecideMs) {
        g_injectDecideMs = 0.0;
        if (g_injectArea >= h->injectBid.load()) InjectWake(dc, "the inject key or the window's Inject button");
    }
}

// ---------------------------------------------------------------------------
// Instance hooks
// ---------------------------------------------------------------------------
// Case-insensitive prefix compare (strncasecmp is not on Windows' CRT under that name).
static int strncasecmp_portable(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb || !ca) return ca - cb;
    }
    return 0;
}


// DXVK makes the same Vulkan instance for D3D9, D3D10 and D3D11; the d3d DLL the game loaded tells which.
// By then it is loaded: DXVK makes its instance when the game makes its D3D device.
static const char* DxvkApi() {
#ifdef _WIN32
    if (GetModuleHandleA("d3d11.dll")) return "DX11 (DXVK)";
    if (GetModuleHandleA("d3d10core.dll") || GetModuleHandleA("d3d10_1.dll")) return "DX10 (DXVK)";
    if (GetModuleHandleA("d3d9.dll")) return "DX9 (DXVK)";
#else
    // Wine maps a game's PE DLLs from their files, so they show in /proc/self/maps.
    bool d11 = false, d10 = false, d9 = false;
    if (FILE* f = fopen("/proc/self/maps", "r")) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            const char* slash = strrchr(line, '/');
            if (!slash) continue;
            const char* n = slash + 1;
            if (!strncasecmp(n, "d3d11.dll", 9)) d11 = true;
            else if (!strncasecmp(n, "d3d10core.dll", 13) || !strncasecmp(n, "d3d10_1.dll", 11)) d10 = true;
            else if (!strncasecmp(n, "d3d9.dll", 8)) d9 = true;
        }
        fclose(f);
    }
    if (d11) return "DX11 (DXVK)";
    if (d10) return "DX10 (DXVK)";
    if (d9) return "DX9 (DXVK)";
#endif
    return "DX11 (DXVK)";  // DXVK's usual case when the DLL could not be told
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
    VkInstance* pInstance) {
    {
        static std::once_flag said;
        std::call_once(said, [] { Log("[layer] " DLSSNR_PRODUCT " " DLSSNR_VERSION); });
    }
    auto* link = const_cast<VkLayerInstanceCreateInfo*>((const VkLayerInstanceCreateInfo*)pCreateInfo->pNext);
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo*)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto create = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // Documented pattern: keep the link node in pNext (layers below need it)
    // and advance u.pLayerInfo so the next layer resolves its own chain entry.
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    VkResult res = create(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    InstanceChain chain{};
    chain.next_gipa = next_gipa;
    if (pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->pEngineName) {
        const char* e = pCreateInfo->pApplicationInfo->pEngineName;
        chain.translator = !strncasecmp_portable(e, "vkd3d", 5) || !strncasecmp_portable(e, "DXVK", 4);
        if (!strncasecmp_portable(e, "vkd3d", 5)) chain.api = "DX12 (VKD3D-PROTON)";
        else if (chain.translator) chain.api = DxvkApi();
        if (chain.translator) g_anyTranslator.store(true);
        if (chain.translator) dlssnr::LogAlways("[layer] instance from engine \"%s\": a vkd3d-proton/DXVK game", e);
    }
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
        if (!std::strcmp(pCreateInfo->ppEnabledExtensionNames[i],
                         VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME)) {
            chain.surfaceMaintenance1 = true;
            break;
        }
    }
    chain.vkDestroyInstance = (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    chain.vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)next_gipa(*pInstance, "vkEnumeratePhysicalDevices");
    chain.vkGetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties");
    chain.vkEnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(*pInstance, "vkEnumerateDeviceExtensionProperties");
    chain.vkGetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)next_gipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties");

    chain.table.next_gipa = next_gipa;
    chain.table.Load(*pInstance);

    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_instances[*pInstance] = chain;
    Log("[layer] vkCreateInstance -> %p", (void*)*pInstance);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroyInstance(VkInstance instance,
                                                       const VkAllocationCallbacks* pAllocator) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_instances.find(instance);
    if (it == g_instances.end()) return;
    auto destroy = it->second.vkDestroyInstance;
    InstanceChain* chain = &it->second;
    g_instances.erase(it);
    for (auto pit = g_phys.begin(); pit != g_phys.end();)
        pit = (pit->second == chain) ? g_phys.erase(pit) : std::next(pit);
    if (destroy) destroy(instance, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pPhysicalDevices) {
    InstanceChain* chain = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_instances.find(instance);
        if (it != g_instances.end()) chain = &it->second;
    }
    if (!chain || !chain->vkEnumeratePhysicalDevices) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = chain->vkEnumeratePhysicalDevices(instance, pCount, pPhysicalDevices);
    if (res == VK_SUCCESS && pPhysicalDevices) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        for (uint32_t i = 0; i < *pCount; ++i) g_phys[pPhysicalDevices[i]] = chain;
    }
    return res;
}

// ---------------------------------------------------------------------------
// Device hooks
// ---------------------------------------------------------------------------
// The in-game keys' labels (and the OSD), declared here for the idle repaint too.
// warpMadeMs: frame warp on the real frame too, whose picture is that of this time (0: the swapchain's last
// present, CountPresent); below 0 none (the repaint).
static void DrawToggleLabel(DeviceChain* dc, VkQueue queue, const VkPresentInfoKHR* pi, bool* waitsConsumed,
                            int only = 0, double warpMadeMs = -1.0);

// Both declared here for the idle repaint, which draws a frame the application did not ask for.
static bool ProcessPresent(DeviceChain* dc, SwapchainState& sc, VkQueue queue,
                           VkImage swapchainImage, uint32_t waitCount, const VkSemaphore* pWaits,
                           bool repaint, bool* waitsConsumed);

// Put the captured frame back, for when the effect is switched off while the picture is still.
//
// No model and no round trip: the composed result is replaced by the frame it was made from, which
// is what the application drew and what it would draw again if it were running. Without this,
// switching the effect off while paused leaves the edit on screen until something else redraws.
static bool RestorePresent(DeviceChain* dc, SwapchainState& sc, VkImage swapchainImage) {
    if (!sc.comp || !sc.comp->HasCapturedFrame()) return false;
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dc->vkBeginCommandBuffer(sc.cb, &bi) != VK_SUCCESS) return false;
    if (!sc.comp->RecordRestore(sc.cb, swapchainImage)) {
        dc->vkEndCommandBuffer(sc.cb);
        return false;
    }
    if (dc->vkEndCommandBuffer(sc.cb) != VK_SUCCESS) return false;
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &sc.cb;
    if (dc->vkQueueSubmit(sc.queue, 1, &si, sc.fenceLeg2) != VK_SUCCESS) return false;
    // Waited for here rather than left to the next frame: there may not be a next frame, and the
    // command buffer is reused by the repaint after this one.
    dc->vkWaitForFences(dc->self, 1, &sc.fenceLeg2, VK_TRUE, 500ull * 1000ull * 1000ull);
    dc->vkResetFences(dc->self, 1, &sc.fenceLeg2);
    sc.leg2Pending = false;
    {
        static std::once_flag said;
        std::call_once(said, [] { Log("[layer] idle repaint: put the captured frame back"); });
    }
    return true;
}
// GPU crash markers, only with DLSSNR_CHECKPOINTS=1. Off by default: with them on, Doom Eternal on
// Windows stopped importing the helper's images (frames fell back to shared memory).
static bool CheckpointsWanted() {
    const char* e = getenv("DLSSNR_CHECKPOINTS");
    return e && e[0] == '1';
}
static std::atomic<DeviceChain*> g_markDevice{nullptr};

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    auto* link = const_cast<VkLayerDeviceCreateInfo*>((const VkLayerDeviceCreateInfo*)pCreateInfo->pNext);
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                     link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo*)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_dpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    auto create = (PFN_vkCreateDevice)next_gipa(VK_NULL_HANDLE, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // A second node in the same chain carries vkSetDeviceLoaderData. Every dispatchable object this
    // layer allocates has to be passed through it; see SetLoaderData below for why.
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
    for (const auto* n = (const VkLayerDeviceCreateInfo*)pCreateInfo->pNext; n;
         n = (const VkLayerDeviceCreateInfo*)n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
            n->function == VK_LOADER_DATA_CALLBACK) {
            setLoaderData = n->u.pfnSetDeviceLoaderData;
            break;
        }
    }

    InstanceChain* ic = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_phys.find(physicalDevice);
        if (it != g_phys.end()) ic = it->second;
    }

    // VK_EXT_external_memory_host is what lets the transport buffers BE the shared-memory regions,
    // so the proxy and the model's answer never pass through a private staging copy. The two fd
    // extensions do the same job across the process boundary: VK_KHR_external_memory_fd is what
    // vkGetMemoryFdKHR and the fd imports need, and VK_EXT_external_memory_dma_buf names the handle
    // type the images are shared as. They are device extensions and the application decides what
    // the device enables, but a layer may add to that list on the way down -- and does, when the
    // pass is on, the device offers them, and the app did not already enable them. If any of that
    // is false the composition falls back to the next transport down.
    // On Windows the exchange is VK_KHR_external_memory_win32 instead of the fd and dma-buf pair.
    static const char* const kWantExts[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#ifdef _WIN32
                                              "VK_KHR_external_memory_win32",
#else
                                              VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                                              VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
#endif
                                              // The repaint's, for handing an image back unpresented.
                                              VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
                                              // GPU crash markers; see CheckpointsWanted.
                                              VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME };
    constexpr size_t kWantCount = sizeof(kWantExts) / sizeof(kWantExts[0]);
    constexpr size_t kExternalMemoryFd = 1;
    const VkDeviceCreateInfo* effective = pCreateInfo;
    bool addedSwapMaint = false;
    VkDeviceCreateInfo modified = *pCreateInfo;
    std::vector<const char*> enabledExts;
    if (LayerEnabled() && ic && ic->vkEnumerateDeviceExtensionProperties) {
        bool available[kWantCount] = {};
        bool enabled[kWantCount] = {};
        uint32_t n = 0;
        ic->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> avail(n);
        if (n && ic->vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &n, avail.data()) == VK_SUCCESS) {
            for (uint32_t i = 0; i < n; ++i)
                for (size_t k = 0; k < kWantCount; ++k)
                    if (!std::strcmp(avail[i].extensionName, kWantExts[k])) available[k] = true;
        }
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i)
            for (size_t k = 0; k < kWantCount; ++k)
                    if (!std::strcmp(pCreateInfo->ppEnabledExtensionNames[i], kWantExts[k])) enabled[k] = true;
        {
            std::string exts;
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
                const char* e = pCreateInfo->ppEnabledExtensionNames[i];
                if (strstr(e, "latency") || strstr(e, "present") || strstr(e, "timeline") ||
                    strstr(e, "swapchain") || strstr(e, "display_timing") || strstr(e, "synchronization2")) {
                    if (!exts.empty()) exts += ", ";
                    exts += e;
                }
            }
            g_appPacingExts = exts.empty() ? std::string("(none)") : exts;
        }
        for (size_t k = 0; k < kWantCount; ++k) {
            if (!ic->surfaceMaintenance1 &&
                !std::strcmp(kWantExts[k], VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
                continue;
            if (!CheckpointsWanted() &&
                !std::strcmp(kWantExts[k], VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
                continue;
            if (!available[k] || enabled[k]) continue;
            // VK_EXT_external_memory_dma_buf requires this device extension.
            if (!std::strcmp(kWantExts[k], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
                !available[kExternalMemoryFd] && !enabled[kExternalMemoryFd])
                continue;
            if (enabledExts.empty()) {
                enabledExts.reserve(pCreateInfo->enabledExtensionCount + kWantCount);
                for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i)
                    enabledExts.push_back(pCreateInfo->ppEnabledExtensionNames[i]);
            }
            enabledExts.push_back(kWantExts[k]);
        }
        for (const char* e : enabledExts)
            if (!std::strcmp(e, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) addedSwapMaint = true;
        if (!enabledExts.empty()) {
            modified.enabledExtensionCount = uint32_t(enabledExts.size());
            modified.ppEnabledExtensionNames = enabledExts.data();
            effective = &modified;
        }
    }
    // The extension does nothing unless its feature is asked for.
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT swapMaint{};
    if (addedSwapMaint) {
        swapMaint.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
        swapMaint.swapchainMaintenance1 = VK_TRUE;
        swapMaint.pNext = const_cast<void*>(modified.pNext);
        modified.pNext = &swapMaint;
        effective = &modified;
    }

    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto* const nextLayerInfo = link->u.pLayerInfo;
    VkResult res = create(physicalDevice, effective, pAllocator, pDevice);
    if (res != VK_SUCCESS && effective != pCreateInfo) {
        // Nothing added here is worth failing a device creation over.
        Log("[layer] vkCreateDevice refused the layer's additions (%d); retrying with the game's list",
            (int) res);
        link->u.pLayerInfo = nextLayerInfo;
        addedSwapMaint = false;
        effective = pCreateInfo;
        res = create(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    if (res != VK_SUCCESS) return res;

    DeviceChain* dc = new DeviceChain();
    dc->instance = ic;
    dc->physical = physicalDevice;
    dc->self = *pDevice;
    dc->next_dpa = next_dpa;
    dc->setDeviceLoaderData = setLoaderData;
#define X(name) dc->name = (PFN_##name)next_dpa(*pDevice, #name);
    DEVICE_FN_LIST(X)
#undef X
    dc->table.next_dpa = next_dpa;
    dc->table.Load(*pDevice);
    dc->releaseImages = addedSwapMaint && dc->vkReleaseSwapchainImagesEXT != nullptr;
    {
        bool checkpoints = false;
        for (uint32_t i = 0; i < effective->enabledExtensionCount && res == VK_SUCCESS; ++i)
            if (!std::strcmp(effective->ppEnabledExtensionNames[i], VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
                checkpoints = true;
        if (checkpoints) {
            dc->vkCmdSetCheckpointNV = (PFN_vkCmdSetCheckpointNV) next_dpa(*pDevice, "vkCmdSetCheckpointNV");
            dc->vkGetQueueCheckpointDataNV =
                (PFN_vkGetQueueCheckpointDataNV) next_dpa(*pDevice, "vkGetQueueCheckpointDataNV");
        }
        if (dc->vkCmdSetCheckpointNV && dc->vkGetQueueCheckpointDataNV) {
            g_markDevice = dc;
            dlssnr::g_gpuMark = [](VkCommandBuffer cb, const char* tag) {
                DeviceChain* m = g_markDevice;
                if (m && m->vkCmdSetCheckpointNV) m->vkCmdSetCheckpointNV(cb, tag);
            };
            Log("[layer] GPU crash markers on (VK_NV_device_diagnostic_checkpoints)");
        }
    }
    if (!dc->vkQueuePresentKHR || !dc->vkCreateSwapchainKHR || !ic) dc->inert = true;

    // Neural Rendering is an NGX feature and the helper only ever creates its own device on an
    // NVIDIA GPU, so on anything else there is nothing for this layer to do but cost a round trip.
    // Hybrid machines are the case that matters: an implicit layer is loaded for every device the
    // loader builds, including the integrated one a game may well be running on.
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = "?";
    if (ic && ic->vkGetPhysicalDeviceProperties) {
        VkPhysicalDeviceProperties props{};
        ic->vkGetPhysicalDeviceProperties(physicalDevice, &props);
        std::snprintf(deviceName, sizeof(deviceName), "%s", props.deviceName);
        if (props.vendorID != 0x10DE) {
            dc->inert = true;
            Log("[layer] inert on non-NVIDIA device (vendor %#x): %s", props.vendorID, deviceName);
        }
    }

    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_devices[*pDevice] = dc;
    Log("[layer] vkCreateDevice -> %p on %s (inert=%d enabled=%d)", (void*)*pDevice, deviceName,
        (int) dc->inert.load(), (int) LayerEnabled());

    // Compose a still frame again when the settings move under it.
    //
    // A paused player presents nothing, so until now a settings change had no frame to land on and
    // the picture kept whatever look it had when playback stopped. The same is true of a window that
    // is occluded or alt-tabbed away from: anything that stops presenting stops being edited.
    //
    // What makes this safe to do at all is that it never reads the screen back. Composing again
    // means re-running what sits downstream of the captured frame -- the encode, the model and the
    // resolve -- over the frame already held, which is exactly what holdFrame means and why
    // RecordCapture says a setting changed while held "is answered on the same picture". The first
    // version of this handed the acquired image to the ordinary path, which begins by reading the
    // swapchain; on a repaint that holds the previous composed output, so the edits stacked.
    //
    // Every condition is settled before an image is taken. An acquired image is released by
    // presenting it and by nothing else, so taking one and then discovering there is nothing to draw
    // costs the application an image -- which is what left mpv with a blank window when the layer
    // was enabled and no helper was running.
    //
    // DLSSNR_IDLE_REPAINT=0 turns it off.
    // DLSSNR_IDLE_REPAINT=1 forces the repaint where it is off by default (native Windows).
#ifdef _WIN32
    static constexpr bool kRepaintImagesByDefault = false;
#else
    static constexpr bool kRepaintImagesByDefault = true;
#endif
    static const bool repaintWanted = [] {
        const char* v = getenv("DLSSNR_IDLE_REPAINT");
        return !(v && v[0] == '0');
    }();
    if (repaintWanted && !dc->inert) {
        dc->repaintThread = std::thread([dc] {
            while (dc->repaintRun.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                if (!dc->repaintRun.load(std::memory_order_relaxed)) break;
                if (!Awake()) continue;
                if (!EnvRequested() && dc->shm.hdr && dc->shm.hdr->injectOwner.load() == InjectToken())
                    dc->shm.hdr->injectBeatMs.store(MonoMs32());
                if (dc->inert.load() || !dc->shm.hdr || dc->shm.dead) continue;
                // Native Windows: the heartbeat above, never the repaint. Twice in Doom Eternal a game that
                // only paused (the first frame after a wake, frame generation starting) was taken for idle,
                // the repaint's acquire took an image whose fence never signalled, and the game hung
                // waiting for it. DLSSNR_IDLE_REPAINT=1 turns it back on.
                if (!kRepaintImagesByDefault && !RepaintForced()) continue;

                // Idle: long enough that a player between frames is not mistaken for one that has
                // stopped, short enough that a still picture answers a slider while the hand is
                // still on it.
                if (NowMs() - dc->lastPresentMs.load(std::memory_order_relaxed) < 250.0) continue;
                // A present still running is not idle, however long ago it started.
                if (dc->presentsInFlight.load(std::memory_order_relaxed) > 0) continue;

                // Tried, never waited for. The application holds this lock across its own present,
                // and under FIFO that call blocks until the display is ready -- a thread parked
                // there could not be joined when the device is destroyed. A held lock means the
                // application is presenting, which is when a repaint has no business running.
                if (dc->lifecycleWaiting.load(std::memory_order_relaxed)) continue;
                std::unique_lock<std::mutex> lk(dc->lock, std::try_to_lock);
                if (!lk.owns_lock()) continue;
                // Checked again with the lock in hand: a swapchain being created or destroyed cannot
                // fail open the way a present can, so it must never find this thread in the middle of
                // a compose.
                if (dc->lifecycleWaiting.load(std::memory_order_relaxed)) continue;
                if (!dc->repaintRun.load(std::memory_order_relaxed)) break;

                // The in-game keys, here as well as in the present: a still picture (mpv showing a
                // photo) presents nothing until it changes, so keys read only at the present piled up
                // and all landed at once on the next picture. A key that shows a label keeps the
                // repaint going while the label fades.
                {
                    const double labelBefore = g_toggleMs;
                    PollHotkeys(dc);
                    if (g_toggleMs != labelBefore) dc->repaintUntilMs = NowMs() + 3300.0;
                }

                // Not with frame generation, and not in a streaming app. A repaint holds the layer's
                // lock through a whole helper round trip, beside the present thread's frames, and a
                // stream pauses between video frames as a matter of course: in chiaki-ng a repaint
                // started while the helper restarted for a new mode, and the stream froze for good.
                if (FrameGenWanted(dc) || IsStreamApp()) continue;

                // Switching the effect off is itself something to answer: the composed result is
                // what is sitting in the swapchain, and nothing will overwrite it until the
                // application draws again.
                const bool on = ShmNeuralEnabled(dc->shm);
                const uint32_t ctrl = dc->shm.hdr->controlSeq.load();
                const uint32_t tune = dc->shm.hdr->tuningSeq.load();
                const bool changed = ctrl != dc->repaintSeenCtrl || tune != dc->repaintSeenTuning ||
                                     on != dc->repaintWasEnabled;

                // A change to something the model latches at creation arms a second look. The helper
                // waits for the setting to stop moving and then rebuilds, so the answer worth
                // showing arrives after the rebuild, not when the slider was touched. Re-armed on
                // every tuning change, so dragging a slider asks once at the end rather than at each
                // tick.
                const double now2 = NowMs();
                if (changed && tune != dc->repaintSeenTuning) {
                    // Long enough for every pass to be rebuilt in turn, plus room for the last
                    // create itself, which the log measures at around a tenth of a second.
                    const double perPass = double(dc->shm.hdr->rebuildSettleMs.load()) + 250.0;
                    const uint32_t passes = dc->shm.hdr->passes.load();
                    dc->repaintUntilMs = now2 + perPass * double(passes ? passes : 1u) + 800.0;
                }
                const bool inWindow = now2 < dc->repaintUntilMs && now2 >= dc->repaintNextMs;
                if (!changed && !inWindow) continue;
                // Spaced, so a rebuild window costs a handful of round trips rather than one every
                // sixty milliseconds. Nothing here is on the application's thread, but each repaint
                // is a full trip through the model and there is no point running them back to back.
                dc->repaintNextMs = now2 + 400.0;

                SwapchainState* sc = nullptr;
                VkSwapchainKHR swapchain = VK_NULL_HANDLE;
                for (auto& kv : dc->swapchains) {
                    if (!IsPrimary(dc->self, kv.first)) continue;
                    sc = &kv.second;
                    swapchain = kv.first;
                    break;
                }
                if (!sc || !sc->ready || !sc->comp || !sc->queue || sc->passThrough ||
                    sc->repaintOff) continue;
                // Nothing captured means nothing to compose again, and an image taken now would be
                // an image taken for nothing.
                if (!sc->comp->HasCapturedFrame()) continue;
                // And the round trip is only worth starting if the helper is actually answering.
                if (on && (dc->shm.dead || !dc->shm.hdr->modelUp.load())) continue;

                // Checked once more with the lock held: the application may have presented between
                // the test above and here.
                if (NowMs() - dc->lastPresentMs.load(std::memory_order_relaxed) < 250.0) continue;
                if (dc->presentsInFlight.load(std::memory_order_relaxed) > 0) continue;

                // A fence, waited on here, rather than a semaphore: nothing is left signalled for a
                // later acquire to trip over. A real timeout, because an image is released when the
                // presentation engine finishes displaying one and with the application stopped there
                // is no present coming to prompt that -- asking at an instant of this thread's
                // choosing and giving up returns nothing, every time. Bounded, because the
                // application may resume while this waits.
                if (sc->repaintFence == VK_NULL_HANDLE) {
                    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
                    if (dc->vkCreateFence(dc->self, &fci, nullptr, &sc->repaintFence) != VK_SUCCESS)
                        continue;
                }
                uint32_t index = 0;
                // Only if the application is not in an acquire of its own: waiting for it here, with
                // dc->lock held, would stop the present that frees its image.
                std::unique_lock<std::mutex> acqLk(dc->acquireLock, std::try_to_lock);
                if (!acqLk.owns_lock()) continue;
                // Long enough for a window nobody is looking at, short enough not to be felt.
                //
                // An image is released when the presentation engine finishes displaying one, and a
                // window that is occluded or behind another is composited rarely -- so fifty
                // milliseconds asks at an instant of this thread's choosing and gives up, which is
                // the case this feature exists for. Waiting is safe now that the application's
                // present no longer waits for this lock but passes the frame through instead; the
                // cost is no longer a stall but the compositions missed while it waits, so an
                // application resuming mid-acquire goes unedited for this long and no longer.
                const VkResult acq = dc->vkAcquireNextImageKHR(dc->self, swapchain,
                                                               150ull * 1000ull * 1000ull,
                                                               VK_NULL_HANDLE, sc->repaintFence,
                                                               &index);
                acqLk.unlock();
                if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
                    static std::atomic<uint32_t> n{0};
                    const uint32_t k = n.fetch_add(1);
                    if (k < 3 || k == 20 || k == 100)
                        Log("[layer] idle repaint: acquire gave %d (attempt %u)", (int) acq, k + 1);
                    continue;
                }
                if (dc->vkWaitForFences(dc->self, 1, &sc->repaintFence, VK_TRUE,
                                        500ull * 1000ull * 1000ull) != VK_SUCCESS) {
                    // Walking away here leaves the image acquired for good, and an acquired image is
                    // released by presenting it and by nothing else -- so the application is one
                    // image poorer for the rest of its life, and a swapchain that runs out is an
                    // application whose own acquire never returns. It cannot be presented either,
                    // since the acquire has not completed, so the fence is left alone for the driver
                    // to finish with and this swapchain simply stops being repainted.
                    Log("[layer] idle repaint: the acquired image never became ready; giving up on "
                        "this swapchain rather than presenting an image that is not ready");
                    sc->repaintFence = VK_NULL_HANDLE;   // leaked deliberately; it is still in use
                    sc->repaintOff = true;
                    continue;
                }
                dc->vkResetFences(dc->self, 1, &sc->repaintFence);
                if (index >= sc->images.size()) {
                    // Cannot happen, and handled anyway: the image is acquired and has to go back.
                    if (dc->releaseImages) {
                        VkReleaseSwapchainImagesInfoEXT rel{
                            VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT };
                        rel.swapchain = swapchain;
                        rel.imageIndexCount = 1;
                        rel.pImageIndices = &index;
                        dc->vkReleaseSwapchainImagesEXT(dc->self, &rel);
                    }
                    continue;
                }

                const bool drew =
                    on ? ProcessPresent(dc, *sc, sc->queue, sc->images[index], 0, nullptr,
                                         /*repaint=*/true, nullptr)
                       : RestorePresent(dc, *sc, sc->images[index]);
                if (drew) {
                    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                    pi.swapchainCount = 1;
                    pi.pSwapchains = &swapchain;
                    pi.pImageIndices = &index;
                    // The key's label (and the OSD) on the repainted picture as on a presented one.
                    bool noWaits = true;
                    DrawToggleLabel(dc, sc->queue, &pi, &noWaits);
                    dc->vkQueuePresentKHR(sc->queue, &pi);
                    dc->repaintSeenCtrl = ctrl;
                    dc->repaintSeenTuning = tune;
                    dc->repaintWasEnabled = on;
                } else if (dc->releaseImages) {
                    // Handed back rather than dropped. An acquired image is released by presenting
                    // it and by nothing else, so one that cannot be drawn has to be returned or the
                    // swapchain is an image poorer for good.
                    VkReleaseSwapchainImagesInfoEXT rel{
                        VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT };
                    rel.swapchain = swapchain;
                    rel.imageIndexCount = 1;
                    rel.pImageIndices = &index;
                    dc->vkReleaseSwapchainImagesEXT(dc->self, &rel);
                } else {
                    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                    pi.swapchainCount = 1;
                    pi.pSwapchains = &swapchain;
                    pi.pImageIndices = &index;
                    dc->vkQueuePresentKHR(sc->queue, &pi);
                    Log("[layer] idle repaint: nothing drawn and no way to return the image; "
                        "not repainting again");
                    break;
                }
            }
        });
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroyDevice(VkDevice device,
                                                     const VkAllocationCallbacks* pAllocator) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) { dc = it->second; g_devices.erase(it); }
    }
    if (!dc) return;
    // Before anything it touches is destroyed, and outside the lock it takes.
    Stage(g_stPresent, "destroying the device: stopping the present thread");
    StopPresentThread(dc);
    Stage(g_stPresent, "destroying the device: stopping the repaint thread");
    if (dc->repaintThread.joinable()) {
        dc->repaintRun.store(false);
        dc->repaintThread.join();
    }
    Stage(g_stPresent, nullptr);
    // The OSD's reader thread: the library may be unloaded after the device goes.
    dlssnr::sysstats::Stop();
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        for (auto& kv : dc->swapchains) ReleasePrimary(device, kv.first);
    }
    // Say the layer has gone. A reader that finds a pid here checks it is alive, so a crash is
    // caught too, but an orderly exit should not need anyone to go looking.
    if (dc->shm.hdr && dc->shm.hdr->layerPid.load() == dlssnr::plat::ProcessId()) {
        dc->shm.hdr->layerPid.store(0);
        dc->shm.hdr->layerCompositionUp.store(0);
        dc->shm.hdr->fgCap.store(0);       // a streaming app's limit is not the next program's
        dc->shm.hdr->layerStream.store(0);
    }
    if (dc->vkDeviceWaitIdle) dc->vkDeviceWaitIdle(device);
    {
        std::lock_guard<std::mutex> lk(dc->lock);
        for (auto& kv : dc->swapchains) {
            SwapchainState& sc = kv.second;
            sc.badge.reset();
            for (auto& label : sc.labels) label.reset();
            for (VkFence f : sc.labelFence)
                if (f) dc->vkDestroyFence(device, f, nullptr);
            sc.comp.reset();
            if (sc.fenceLeg1) dc->vkDestroyFence(device, sc.fenceLeg1, nullptr);
            if (sc.fenceLeg2) dc->vkDestroyFence(device, sc.fenceLeg2, nullptr);
            if (sc.repaintFence) dc->vkDestroyFence(device, sc.repaintFence, nullptr);
            for (VkFence f : sc.ringFence)
                if (f) dc->vkDestroyFence(device, f, nullptr);
            if (sc.pool) dc->vkDestroyCommandPool(device, sc.pool, nullptr);
        }
        dc->swapchains.clear();
    }
    if (dc->vkDestroyDevice) dc->vkDestroyDevice(device, pAllocator);
    delete dc;
}

static DeviceChain* FindDevice(VkDevice device) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_devices.find(device);
    return it == g_devices.end() ? nullptr : it->second;
}

static void RememberQueue(DeviceChain* dc, VkQueue queue, uint32_t family) {
    if (!queue) return;
    std::lock_guard<std::mutex> lk(dc->lock);
    dc->queueFamilies[queue] = family;
}

static VKAPI_ATTR void VKAPI_CALL Hook_GetDeviceQueue(VkDevice device, uint32_t family,
                                                      uint32_t index, VkQueue* pQueue) {
    DeviceChain* dc = FindDevice(device);
    if (!dc || !dc->vkGetDeviceQueue) return;
    dc->vkGetDeviceQueue(device, family, index, pQueue);
    RememberQueue(dc, *pQueue, family);
}

// The 1.1 way of asking for a queue, and the only way to reach one created with
// VkDeviceQueueCreateFlags. A game that uses it never registered its queue through the hook above,
// so the present path could not tell which family the queue belonged to and fell back to family
// zero -- which is the family the command pool was then created on, and need not be the queue's.
static VKAPI_ATTR void VKAPI_CALL Hook_GetDeviceQueue2(VkDevice device,
                                                       const VkDeviceQueueInfo2* pQueueInfo,
                                                       VkQueue* pQueue) {
    DeviceChain* dc = FindDevice(device);
    if (!dc || !dc->vkGetDeviceQueue2) return;
    dc->vkGetDeviceQueue2(device, pQueueInfo, pQueue);
    if (pQueueInfo) RememberQueue(dc, *pQueue, pQueueInfo->queueFamilyIndex);
}

// ---------------------------------------------------------------------------
// Swapchain
// ---------------------------------------------------------------------------
// Which swapchain formats the pass can work in. Every one of them has a UNORM twin the composition
// uses internally; the ten-bit and float entries are new here, and are what lets an HDR game reach
// the model at all -- the encode is exactly the step that turns open-ended light into the kind of
// picture the model was trained on.
static bool SupportedFormat(VkFormat f) {
    return dlssnr::CompositionFormat(f) != VK_FORMAT_UNDEFINED;
}

// What a swapchain's format and colour space together say about the light in the frame.
//
// A float swapchain is the easy case: games hand over linear light and the HDR path divides it by
// the white point and hands the model the result. The ten-bit formats are the ones worth the colour
// space: on a desktop set to HDR10 they carry ST 2084 code -- absolute nits, which is why the old
// display-referred reading of them (tone map as if it were SDR) banding-crushed them to eight bits
// on the way to the model. A ten-bit swapchain in an SDR colour space is just a bit more precision
// on a tone-mapped frame, and stays on the SDR path.
static uint32_t DetectHdrKind(VkFormat f, VkColorSpaceKHR cs) {
    if (f == VK_FORMAT_R16G16B16A16_SFLOAT) return kHdrLinearFp16;
    const bool tenBit = f == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
                        f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                        f == VkFormat(1000452000) /* R12G12B12A16_UNORM_PACK32 */;
    const bool pq = cs == VK_COLOR_SPACE_HDR10_ST2084_EXT ||
                    cs == VkColorSpaceKHR(1000459000) /* HDR10_ST2084_COMPATIBLE */;
    if (tenBit && pq) return kHdrPq10;
    // A float swapchain in a linear BT.2020 space is still linear light; nothing else here is HDR.
    return kHdrNone;
}

// Announces itself before it blocks, so the repaint can get out of the way. See lifecycleWaiting.
struct LifecycleGuard {
    DeviceChain* dc;
    explicit LifecycleGuard(DeviceChain* d) : dc(d) { if (dc) dc->lifecycleWaiting.store(true); }
    ~LifecycleGuard() { if (dc) dc->lifecycleWaiting.store(false); }
};

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) dc = it->second;
    }
    if (!dc || !dc->vkCreateSwapchainKHR) return VK_ERROR_INITIALIZATION_FAILED;

    VkSwapchainCreateInfoKHR m = *pCreateInfo;
    // A vkd3d-proton / DXVK game's swapchain made while the layer sleeps is left exactly as asked: Dune
    // on native Windows lost the GPU at start with the spare image, and once with only the extra usage.
    // Woken later, the layer composes after the game's next swapchain (resolution or window mode change).
    const bool translatorAsleep = dc->instance && dc->instance->translator && !Awake();
    if (dc->instance && dc->instance->translator)
        dlssnr::LogAlways("[layer] vkd3d-proton/DXVK swapchain %ux%u: %s", pCreateInfo->imageExtent.width,
                          pCreateInfo->imageExtent.height,
                          translatorAsleep ? "layer asleep, left exactly as the game asked"
                                           : "layer awake, set up for neural rendering");
    if (!translatorAsleep && !dc->inert && LayerEnabled() && SupportedFormat(pCreateInfo->imageFormat))
        m.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    // Frame generation presents a frame of its own while the application holds one, which needs an
    // image the application's own count did not budget for. Asked for only while it is on; a surface
    // that refuses the larger count gets the application's request unchanged.
    bool extraImage = false;
    uint32_t spareImages = 1;
    if (!dc->inert && LayerEnabled() && SupportedFormat(pCreateInfo->imageFormat)) {
#ifdef _WIN32
        // Windows: always, so frame generation can be switched on later without restarting the game
        // (a generated frame needs the spare image there; see PresentGenerated). One more swapchain
        // image is all it costs. DLSSNR_SPARE_IMAGE=0 asks only when frame generation is on.
        static const bool always = [] {
            const char* v = getenv("DLSSNR_SPARE_IMAGE");
            return !(v && v[0] == '0');
        }();
        if (dc->instance && dc->instance->translator) {
            // vkd3d-proton / DXVK: the spare image only when frame generation is on and the layer is
            // awake (see InstanceChain::translator). Woken later, frame generation waits for the game's
            // next swapchain (a resolution or window mode change).
            std::lock_guard<std::mutex> lk(dc->lock);
            extraImage = FrameGenWanted(dc);
        } else if (always) {
            extraImage = true;
        } else {
            std::lock_guard<std::mutex> lk(dc->lock);
            extraImage = FrameGenWantedAtCreate(dc);
        }
#else
        std::lock_guard<std::mutex> lk(dc->lock);
        extraImage = FrameGenWantedAtCreate(dc);
        // Two spare images: with the present thread the game acquires its next image while this frame's
        // real image still waits for its turn, and at 3x-6x several generated frames are queued at once.
        if (extraImage && (AsyncPresentEnabled() || (dc->shm.hdr && dc->shm.hdr->fgMode.load() >= 2)))
            spareImages = 2;
#endif
    }
    char spareNote[160] = {};
    if (extraImage) m.minImageCount += spareImages;
    else if (dc->instance && dc->instance->translator)
        snprintf(spareNote, sizeof(spareNote),
                 "not asked for: a vkd3d-proton/DXVK game gets it only while awake with frame generation on");
    else
        snprintf(spareNote, sizeof(spareNote), "not asked for (inert %d, enabled %d, format %d supported %d)",
                 int(dc->inert.load()), int(LayerEnabled()), int(pCreateInfo->imageFormat),
                 int(SupportedFormat(pCreateInfo->imageFormat)));

    VkResult res = dc->vkCreateSwapchainKHR(device, &m, pAllocator, pSwapchain);
    if (res != VK_SUCCESS && extraImage) {
        Log("[mfg] the swapchain refused %u images (%d); creating it as asked", m.minImageCount, (int)res);
        snprintf(spareNote, sizeof(spareNote), "the driver refused %u images (error %d)", m.minImageCount,
                 (int)res);
        m.minImageCount -= spareImages;
        extraImage = false;
        res = dc->vkCreateSwapchainKHR(device, &m, pAllocator, pSwapchain);
    }
    if (res != VK_SUCCESS || dc->inert || !LayerEnabled()) return res;

    uint32_t count = 0;
    dc->vkGetSwapchainImagesKHR(device, *pSwapchain, &count, nullptr);
    std::vector<VkImage> images(count);
    dc->vkGetSwapchainImagesKHR(device, *pSwapchain, &count, images.data());

    SwapchainState sc{};
    sc.images = std::move(images);
    sc.format = pCreateInfo->imageFormat;
    sc.hdrKind = DetectHdrKind(sc.format, pCreateInfo->imageColorSpace);
    sc.width = pCreateInfo->imageExtent.width;
    sc.height = pCreateInfo->imageExtent.height;
    const bool tooSmall = sc.width < kMinW || sc.height < kMinH;
    sc.passThrough = !SupportedFormat(sc.format) || sc.width > kMaxW || sc.height > kMaxH || tooSmall;
    // Left as the game asked while asleep (translatorAsleep): composing needs copies to and from the
    // images, so without those usages this swapchain stays untouched until the game makes a new one.
    constexpr VkImageUsageFlags kCopyUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const bool noCopyUsage = (m.imageUsage & kCopyUsage) != kCopyUsage;
    if (noCopyUsage) sc.passThrough = true;
    sc.translator = dc->instance && dc->instance->translator;
    sc.madeAsleep = translatorAsleep;
    sc.extraImage = extraImage;
    if (!spareNote[0])
        snprintf(spareNote, sizeof(spareNote), "asked for %u images, got %zu", m.minImageCount, sc.images.size());
    std::memcpy(sc.spareNote, spareNote, sizeof(spareNote));
    if (extraImage)
        Log("[mfg] swapchain asked for %u images (%u more for frame generation), got %u", m.minImageCount, spareImages,
            uint32_t(sc.images.size()));

    LifecycleGuard lifecycle(dc);
    std::lock_guard<std::mutex> lk(dc->lock);
    Log("[layer] swapchain %p %ux%u fmt=%d hdr=%u passThrough=%d%s", (void*)*pSwapchain,
        pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
        (int)pCreateInfo->imageFormat, sc.hdrKind, (int)sc.passThrough,
        sc.passThrough ? (noCopyUsage ? " (made while asleep in a vkd3d-proton/DXVK game: waits for its next swapchain)"
                          : !SupportedFormat(sc.format) ? " (unsupported format)"
                          : tooSmall ? " (too small)" : " (too large)") : "");
    {
        std::lock_guard<std::mutex> slk(g_stateMutex);
        auto wit = g_surfaceWindows.find(pCreateInfo->surface);
        if (wit != g_surfaceWindows.end()) sc.window = wit->second;
    }
    dc->swapchains[*pSwapchain] = std::move(sc);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroySwapchainKHR(VkDevice device,
    VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) dc = it->second;
    }
    if (!dc) return;
    // Every wait here is marked for the watchdog: a program that hung as it closed (chiaki-ng leaving
    // a stream) was in none of present, acquire or submit.
    Stage(g_stPresent, "destroying a swapchain: waiting for the present thread");
    WaitPresentJob(dc, true);  // the present thread may be showing frames on it
    ReleasePrimary(device, swapchain);
    Stage(g_stPresent, "destroying a swapchain: waiting for the layer lock");
    LifecycleGuard lifecycle(dc);
    std::unique_lock<std::mutex> lk(dc->lock);
    auto it = dc->swapchains.find(swapchain);
    if (it != dc->swapchains.end()) {
        lk.unlock();
        Stage(g_stPresent, "destroying a swapchain: vkDeviceWaitIdle");
        if (dc->vkDeviceWaitIdle) dc->vkDeviceWaitIdle(device);
        Stage(g_stPresent, "destroying a swapchain: waiting for the layer lock (after the idle wait)");
        lk.lock();
        SwapchainState& sc = it->second;
        sc.badge.reset();
        sc.osd.reset();
        sc.warp.reset();
        for (auto& label : sc.labels) label.reset();
        for (VkFence f : sc.labelFence)
            if (f) dc->vkDestroyFence(device, f, nullptr);
        sc.comp.reset();
        if (sc.fenceLeg1) dc->vkDestroyFence(device, sc.fenceLeg1, nullptr);
        if (sc.fenceLeg2) dc->vkDestroyFence(device, sc.fenceLeg2, nullptr);
        if (sc.repaintFence) dc->vkDestroyFence(device, sc.repaintFence, nullptr);
        if (sc.genFence) dc->vkDestroyFence(device, sc.genFence, nullptr);
        if (sc.genAcquire && dc->table.vkDestroySemaphore) dc->table.vkDestroySemaphore(device, sc.genAcquire, nullptr);
        for (VkFence f : sc.ringFence)
            if (f) dc->vkDestroyFence(device, f, nullptr);
        if (sc.pool) dc->vkDestroyCommandPool(device, sc.pool, nullptr);
        dc->swapchains.erase(it);
    }
    lk.unlock();
    Stage(g_stPresent, "destroying a swapchain: the driver's vkDestroySwapchainKHR");
    if (dc->vkDestroySwapchainKHR) dc->vkDestroySwapchainKHR(device, swapchain, pAllocator);
    Stage(g_stPresent, nullptr);
}

// ---------------------------------------------------------------------------
// Present-time neural round-trip
// ---------------------------------------------------------------------------
// Give a dispatchable object this layer allocated the dispatch table the loader expects on it.
//
// VkCommandBuffer and VkQueue are dispatchable: their first word points at a dispatch table, and
// every layer below reads it to find its own state for that object. The loader fills that word in
// for objects the application allocates through the trampoline -- but a layer that allocates one by
// calling straight down the chain bypasses the trampoline, so the loader never sees it and the word
// keeps whatever the ICD left there. The loader hands each layer vkSetDeviceLoaderData precisely so
// it can do that fill-in itself, and calling it is mandatory, not advisory.
//
// Skipping it is invisible with no other layer present: the next call goes straight to the driver,
// which does not read the word. Add any second layer -- Steam's overlay, MangoHud, validation -- and
// that layer reads the word, finds the ICD's loader magic instead of a table, and aborts. Validation
// says so out loud: 'The VkDevice dispatch handle was not found and Validation will crash.'
static bool SetLoaderData(DeviceChain* dc, void* object) {
    if (!dc->setDeviceLoaderData) return true;  // no loader in the chain; nothing to fill in
    return dc->setDeviceLoaderData(dc->self, object) == VK_SUCCESS;
}

static bool CreateResources(DeviceChain* dc, SwapchainState& sc, uint32_t family) {
    VkDevice d = dc->self;

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = family;
    if (dc->vkCreateCommandPool(d, &cpci, nullptr, &sc.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = sc.pool; cbai.commandBufferCount = 1;
    if (dc->vkAllocateCommandBuffers(d, &cbai, &sc.cb) != VK_SUCCESS) return false;
    if (!SetLoaderData(dc, sc.cb)) {
        Log("[layer] vkSetDeviceLoaderData failed for the present command buffer");
        return false;
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (dc->vkCreateFence(d, &fci, nullptr, &sc.fenceLeg1) != VK_SUCCESS) return false;
    if (dc->vkCreateFence(d, &fci, nullptr, &sc.fenceLeg2) != VK_SUCCESS) return false;

    // The pipelined path's ring. Small, and allocated with everything else so turning the path on
    // mid-game never has to allocate on the present thread.
    VkCommandBufferAllocateInfo rai{};
    rai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    rai.commandPool = sc.pool;
    rai.commandBufferCount = SwapchainState::kRing;
    if (dc->vkAllocateCommandBuffers(d, &rai, sc.ring) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < SwapchainState::kRing; ++i) {
        if (!SetLoaderData(dc, sc.ring[i])) {
            Log("[layer] vkSetDeviceLoaderData failed for a pipelined command buffer");
            return false;
        }
        if (dc->vkCreateFence(d, &fci, nullptr, &sc.ringFence[i]) != VK_SUCCESS) return false;
    }

    if (!dc->instance) return false;
    sc.comp = std::make_unique<dlssnr::Composition>(&dc->table, &dc->instance->table, d, dc->physical);
    if (!sc.comp->Usable()) {
        Log("[layer] composition unavailable: %s", sc.comp->Reason());
        sc.comp.reset();
        return false;
    }
    return true;
}

// Every Vulkan result on the present path, looked at rather than collapsed into a bool.
//
// A failure here was previously indistinguishable from 'nothing to do': the call returned false, the
// caller presented the original frame, and the next frame tried exactly the same thing again. That is
// the right answer for a transient failure and the wrong one for VK_ERROR_DEVICE_LOST, where the
// device is gone, every subsequent call will fail the same way, and the log fills with it.
//
// Losing the device also latches the layer inert, because after that point the fail-open path is the
// only correct one and it costs nothing to take it directly.
// After a DEVICE_LOST: the last crash markers each queue reached, oldest first. A marker logged at
// TOP_OF_PIPE only was started but not finished; the GPU died between it and the next one.
static void LogCheckpoints(DeviceChain* dc) {
    if (!dc->vkGetQueueCheckpointDataNV) return;
    std::vector<VkQueue> queues;
    {
        // Possibly called with the lock held further up; the queue list only grows at device setup.
        std::unique_lock<std::mutex> lk(dc->lock, std::try_to_lock);
        for (const auto& kv : dc->queueFamilies) queues.push_back(kv.first);
    }
    for (VkQueue q : queues) {
        uint32_t n = 0;
        dc->vkGetQueueCheckpointDataNV(q, &n, nullptr);
        if (!n) continue;
        std::vector<VkCheckpointDataNV> data(n);
        for (auto& d : data) d.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
        dc->vkGetQueueCheckpointDataNV(q, &n, data.data());
        for (uint32_t i = 0; i < n; ++i)
            Log("[gpu] queue %p: '%s' reached stage %#x", (void*) q,
                data[i].pCheckpointMarker ? (const char*) data[i].pCheckpointMarker : "?", (unsigned) data[i].stage);
    }
}

static bool NoteVk(DeviceChain* dc, VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    if (r == VK_ERROR_DEVICE_LOST) {
        if (!dc->inert.exchange(true)) {
            Log("[layer] %s -> DEVICE_LOST; layer inert for this device", what);
            LogCheckpoints(dc);
        }
        return false;
    }
    static std::atomic<uint32_t> reported{0};
    if (reported.fetch_add(1) < 8) Log("[layer] %s -> %d", what, (int) r);
    return false;
}

// Wait for every pipelined frame still on the GPU. Called before anything they use is destroyed or
// rebuilt, and when the synchronous path takes over again. A send recorded but not yet published is
// dropped: its surfaces may be about to change, and the helper has not been told about it.
static bool DrainRing(DeviceChain* dc, SwapchainState& sc) {
    bool ok = true;
    for (uint32_t i = 0; i < SwapchainState::kRing; ++i) {
        if (!sc.ringSubmitted[i]) continue;
        if (!NoteVk(dc, dc->vkWaitForFences(dc->self, 1, &sc.ringFence[i], VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(ring)"))
            ok = false;
        dc->vkResetFences(dc->self, 1, &sc.ringFence[i]);
        sc.ringSubmitted[i] = false;
    }
    sc.pendingSlot = SwapchainState::kRing;
    return ok;
}

// Whether every pipelined submission up to and including this one has finished. Polled, never
// waited on. A fence covers only its own submission, so the older ones are checked too.
static bool SerialLanded(DeviceChain* dc, SwapchainState& sc, uint64_t serial) {
    for (uint32_t i = 0; i < SwapchainState::kRing; ++i) {
        if (!sc.ringSubmitted[i] || sc.ringSerial[i] > serial) continue;
        if (dc->vkGetFenceStatus(dc->self, sc.ringFence[i]) != VK_SUCCESS) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// The badge: "DLSS5-VKLAYER / NEURAL RENDERING ACTIVE", lower left, for ten seconds whenever neural
// rendering starts composing frames -- at game start, and again after any gap of two seconds or
// more (F12 off and on, a helper restart, a stall that recovered). DLSSNR_BADGE=0 turns it off.
// ---------------------------------------------------------------------------
// Called once per composed frame. 1 s fade in, 7.5 s shown, 1.5 s fade out.
static float BadgeFade(double now) {
    static const bool off = [] {
        const char* v = getenv("DLSSNR_BADGE");
        return v && *v == '0';
    }();
    if (off) return 0.0f;
    if (now - g_lastComposedMs > 2000.0) g_badgeStartMs = g_skipNextBadge ? -1.0e9 : now;
    g_skipNextBadge = false;
    g_lastComposedMs = now;
    const double t = (now - g_badgeStartMs) / 1000.0;
    double a = 0.0;
    if (t < 1.0) a = t;
    else if (t < 8.5) a = 1.0;
    else if (t < 10.0) a = (10.0 - t) / 1.5;
    a = a * a * (3.0 - 2.0 * a);  // smoothstep, so the fades ease in and out
    return float(a);
}

// ENV_MOD's badge: env_mod-run puts the game's name in ENVMOD_GAME and how many of its switches are ON
// in ENVMOD_ON. Shown once, lower right, with the first DLSS5 badge of the process and on its timing;
// never again (F12 off and on brings the DLSS5 badge back, not this one). DLSSNR_BADGE=0 hides it too,
// and ENV_MOD leaves ENVMOD_GAME out when its "badge in the game" switch is off.
static const std::string& EnvModText() {
    static const std::string text = [] {
        const char* game = getenv("ENVMOD_GAME");
        if (!game || !*game) return std::string();
        std::string name;
        for (const char* p = game; *p && name.size() < 28; ++p) {
            const char c = char(std::toupper(static_cast<unsigned char>(*p)));
            const bool keep = std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == ':' || c == '/';
            if (keep) name.push_back(c);
            else if (!name.empty() && name.back() != ' ') name.push_back(' ');   // the font has no other signs
        }
        while (!name.empty() && name.back() == ' ') name.pop_back();
        const char* on = getenv("ENVMOD_ON");
        if (on && *on && std::strspn(on, "0123456789") == std::strlen(on) && std::strlen(on) < 5)
            name += (name.empty() ? "" : "   ") + std::string(on) + " ON";
        return name.empty() ? std::string("ACTIVE") : name;
    }();
    return text;
}

static double g_envModStartMs = -1.0;

// After BadgeFade in the same frame: it latches the DLSS5 badge's first start.
static float EnvModFade(double now) {
    if (EnvModText().empty()) return 0.0f;
    if (g_envModStartMs < 0.0) {
        if (g_badgeStartMs < 0.0 || now - g_badgeStartMs > 1000.0) return 0.0f;
        g_envModStartMs = g_badgeStartMs;
    }
    const double t = (now - g_envModStartMs) / 1000.0;
    double a = 0.0;
    if (t < 1.0) a = t;
    else if (t < 8.5) a = 1.0;
    else if (t < 10.0) a = (10.0 - t) / 1.5;
    a = a * a * (3.0 - 2.0 * a);
    return float(a);
}

static void RecordBadge(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image);

// What the overlays (badge, labels, OSD) are told about the frame's numbers: on HDR they are converted to
// paper white in the frame's own encoding instead of being skipped (badge.comp).
static uint32_t OverlayHdrMode(const SwapchainState& sc) {
    return sc.hdrKind == kHdrPq10 ? 1u : sc.hdrKind == kHdrLinearFp16 ? 2u : 0u;
}

// DLSSNR_HDR_OVERLAY=0: no badge, labels or OSD on an HDR swapchain (the behaviour before they learned HDR).
static bool HdrOverlaySkipped(const SwapchainState& sc) {
#ifdef DLSSNR_TEST_NO_HDR_OVERLAY
    static const bool off = true;
#else
    static const bool off = [] {
        const char* v = getenv("DLSSNR_HDR_OVERLAY");
        return v && v[0] == '0';
    }();
#endif
    return off && sc.hdrKind != kHdrNone;
}

// Recorded at the end of a compose, into the same command buffer, with the image in PRESENT_SRC.
static void RecordDlssBadge(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image, float fade) {
    if (fade <= 0.0f || sc.badgeOff || HdrOverlaySkipped(sc)) return;
    if (!sc.badge) {
        if (!dc->instance) { sc.badgeOff = true; return; }
        // Its third line: the in-game keys, as set now (the OSD first, as the newest).
        std::string hint;
        const ShmHeader* h = dc->shm.hdr;
        const auto add = [&](uint32_t code, const char* what) {
            const char* name = code ? dlssnr::KeyNameFromCode(code) : nullptr;
            if (!name || !*name) return;
            hint += (hint.empty() ? "" : "   ") + std::string(name) + " " + what;
        };
        add(OsdKey(h), "OSD STATS");
        add(ToggleKey(h), "NR ON/OFF");
        add(CompareKey(h), "COMPARE");
        sc.badge = std::make_unique<dlssnr::BadgeVk>(&dc->table, &dc->instance->table, dc->self, dc->physical,
                                                     sc.format, sc.width, sc.height, dlssnr::BadgeKind::Active, hint);
        if (!sc.badge->Usable()) {
            Log("[badge] unavailable: %s", sc.badge->Reason());
            sc.badge.reset();
            sc.badgeOff = true;
            return;
        }
    }
    sc.badge->SetHdrMode(OverlayHdrMode(sc));
    sc.badge->Record(cb, image, fade);
}

static void RecordEnvModBadge(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image, float fade) {
    if (fade <= 0.0f || sc.envBadgeOff || sc.badgeOff) return;   // badgeOff: HDR, or no instance -- same rules
    if (!sc.envBadge) {
        if (!dc->instance) { sc.envBadgeOff = true; return; }
        sc.envBadge = std::make_unique<dlssnr::BadgeVk>(&dc->table, &dc->instance->table, dc->self, dc->physical,
                                                        sc.format, sc.width, sc.height, dlssnr::BadgeKind::EnvMod,
                                                        EnvModText());
        if (!sc.envBadge->Usable()) {
            Log("[badge] ENV_MOD badge unavailable: %s", sc.envBadge->Reason());
            sc.envBadge.reset();
            sc.envBadgeOff = true;
            return;
        }
    }
    sc.envBadge->SetHdrMode(OverlayHdrMode(sc));
    sc.envBadge->Record(cb, image, fade);
}

// Both corner badges. BadgeFade first: EnvModFade reads the start it latches.
// The compare wipe's tags: "DLSS-5 OFF" over the untouched side and "DLSS-5 ON" over the edited one, at
// the top of the line and either side of it, following it as it moves. Swap sides swaps them.
static void RecordCompareTags(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image) {
    const ShmHeader* h = dc->shm.hdr;
    if (!h || h->compareMode.load() != 2 || sc.labelsOff || !dc->instance || HdrOverlaySkipped(sc)) return;
    float split = BitsToFloat(h->compareSplitBits.load());
    if (!(split >= 0.0f && split <= 1.0f)) split = 0.5f;
    const bool swapped = h->compareSwap.load() != 0;
    const int32_t lineX = int32_t(std::lround(split * float(sc.width)));
    const int32_t gap = std::max<int32_t>(8, int32_t(sc.height / 120));
    const int32_t top = std::max<int32_t>(12, int32_t(sc.height * 0.03));
    for (int side = 0; side < 2; ++side) {   // 0 left of the line, 1 right
        const bool original = (side == 0) != swapped;
        const dlssnr::BadgeKind kind = original ? dlssnr::BadgeKind::CompareTagOff : dlssnr::BadgeKind::CompareTagOn;
        std::unique_ptr<dlssnr::BadgeVk>& tag = sc.labels[uint32_t(kind)];
        if (!tag) {
            tag = std::make_unique<dlssnr::BadgeVk>(&dc->table, &dc->instance->table, dc->self, dc->physical,
                                                    sc.format, sc.width, sc.height, kind);
            if (!tag->Usable()) {
                Log("[badge] compare tag unavailable: %s", tag->Reason());
                tag.reset();
                return;
            }
        }
        const int32_t x = side == 0 ? lineX - gap - int32_t(tag->Width()) : lineX + gap;
        tag->SetPosition(x, top);
        tag->SetHdrMode(OverlayHdrMode(sc));
        tag->Record(cb, image, 1.0f);
    }
}

static void RecordBadge(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image) {
    const double now = NowMs();
    const float fade = BadgeFade(now);
    const float envFade = EnvModFade(now);
    RecordDlssBadge(dc, sc, cb, image, fade);
    RecordEnvModBadge(dc, sc, cb, image, envFade);
    RecordCompareTags(dc, sc, cb, image);
}

// The gap between the application's presents: the interval the generated frame splits, the 1% low and the
// OSD's frame rate. Every real present counts, with neural rendering off too (F12), or the OSD would read 0.
// A streaming app (chiaki-ng, Moonlight, Steam Link, Parsec ...): its frames come at the stream's rate, so
// frame generation beyond what the monitor shows only queues up. DLSSNR_STREAM_APPS replaces the list
// (comma-separated parts of the program name, any case); "none" treats nothing as one.
static bool IsStreamApp() {
    static const bool yes = [] {
        // The name it was started by and the file it really is: an AppImage starts as ./AppRun, a link
        // to usr/bin/chiaki.
        std::string name = dlssnr::plat::ProgramName();
#ifndef _WIN32  // on Windows the program name is already the real file's
        char exe[4096] = {0};
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = 0;
            const char* slash = strrchr(exe, '/');
            name += std::string(" ") + (slash ? slash + 1 : exe);
        }
#endif
        for (char& c : name) c = char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        const char* env = getenv("DLSSNR_STREAM_APPS");
        std::string list = env && *env ? env : "chiaki,moonlight,greenlight,steamlink,parsec";
        for (char& c : list) c = char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        bool hit = false;
        if (list != "none") {
            size_t from = 0;
            while (from <= list.size() && !hit) {
                const size_t comma = list.find(',', from);
                const std::string part = list.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
                if (!part.empty() && name.find(part) != std::string::npos) hit = true;
                if (comma == std::string::npos) break;
                from = comma + 1;
            }
        }
        if (hit) Log("[mfg] %s is a streaming app: frame generation is held to what the monitor shows", name.c_str());
        return hit;
    }();
    return yes;
}

// The largest frame generation mode whose frames the monitor can show at the stream's rate (fgCap), for a
// streaming app; 0 otherwise. A new figure is published once it has held for 3 s, so a wobble in the
// stream's rate does not restart the helper.
static void StreamCap(DeviceChain* dc, SwapchainState& sc, double now) {
    ShmHeader* h = dc->shm.hdr;
    if (!h) return;
    if (!IsStreamApp()) {
        if (h->layerStream.load()) h->layerStream.store(0);
        if (h->fgCap.load()) h->fgCap.store(0);
        return;
    }
    if (h->layerStream.load() != 1) h->layerStream.store(1);
    const uint32_t set = h->displayHzSet.load();
    const double hz = set ? double(set) : double(h->displayHz.load()) / 1000.0;
    if (hz < 20.0 || sc.intervalMs <= 0.0) return;
    const double base = 1000.0 / sc.intervalMs;
    // 2 % of room for a refresh rate like 59.94 against a 60 fps stream.
    const int fits = int(hz * 1.02 / base);
    const uint32_t cap = uint32_t(std::max(1, std::min(5, fits - 1)));
    if (cap != sc.capCandidate) {
        sc.capCandidate = cap;
        sc.capSinceMs = now;
        return;
    }
    if (now - sc.capSinceMs < 3000.0 || h->fgCap.load() == cap) return;
    h->fgCap.store(cap);
    Log("[mfg] streaming at %.1f fps on a %.0f Hz display: frame generation up to %ux", base, hz, cap + 1);
}

// ── Frame warp (warp/framewarp.h) ──
static bool WarpOn(DeviceChain* dc) {
    return WarpUnfrozen() && dc->shm.hdr && dc->shm.hdr->warpOn.load() != 0;
}

// How far back from its present a frame's picture was made, in frames: the game read the mouse for it
// about one frame before it presented it. DLSSNR_WARP_LEAD (0 to 3) changes it.
static double WarpLead() {
    static const double v = [] {
        const char* e = getenv("DLSSNR_WARP_LEAD");
        const double f = e && *e ? std::atof(e) : 1.0;
        return f >= 0.0 && f <= 3.0 ? f : 1.0;
    }();
    return v;
}

// A cursor on screen -- a menu, the map, an inventory -- rather than a camera turn: shifting the picture would
// only shake the menu. A game that holds the mouse for its camera hides the cursor (Wine gives it a blank one),
// a menu shows it, so the warp pauses while the X cursor shows (MouseInput::CursorShown, XFixes). Whether the
// pointer moves says nothing: games that read raw input often let the hidden pointer roam the window.
// DLSSNR_WARP_CURSOR=0 turns the check off. Without X (evdev only, winewayland) it never pauses.
static bool WarpCursorPause() {
    static const bool off = [] {
        const char* e = getenv("DLSSNR_WARP_CURSOR");
        return e && e[0] == '0';
    }();
    return !off && dlssnr::MouseInput::Get().CursorShown() == 1;
}

// The NVIDIA Latewarp test (stage 2): the helper warps each answer by the mouse turn since the frame's camera
// was sampled. The helper asks for it (latewarpWant, from DLSSNR_LATEWARP=1 at its start); the layer then reads
// the mouse, its thread keeps the running totals in the header, and every frame sent carries the totals as they
// stood when the game read the mouse for it: this frame's present minus DLSSNR_WARP_LEAD frames.
static void LatewarpStamp(DeviceChain* dc, SwapchainState& sc) {
    ShmHeader* h = dc->shm.hdr;
    if (!h) return;
    // While frame warp is on and the helper can do it (1), or the helper forces it (2, DLSSNR_LATEWARP=1).
    const uint32_t want = h->latewarpWant.load();
    if (!(want == 2 || (want == 1 && h->warpOn.load() != 0))) {
        if (h->frameMouseValid.load()) h->frameMouseValid.store(0);
        return;
    }
    dlssnr::MouseInput& mouse = dlssnr::MouseInput::Get();
    static std::once_flag once;
    std::call_once(once, [&] {
        mouse.Open();
        // The header stays mapped for the life of the process, so the reader may write into it.
        mouse.Publish(&h->mouseX16, &h->mouseY16);
        Log("[latewarp] frame warp: reading the mouse for the helper (%s), lead %.2f frame", mouse.Backend(), WarpLead());
    });
    h->mouseCursorShown.store(WarpCursorPause() ? 1u : 0u);
    const double made = sc.warpCurMs;
    const double frame = sc.intervalMs > 0.0 ? std::min(sc.intervalMs, 50.0) : 16.7;
    double x = 0.0, y = 0.0;
    if (!mouse.Usable() || made <= 0.0 || !mouse.TotalsAt(made - frame * WarpLead(), &x, &y)) {
        h->frameMouseValid.store(0);
        return;
    }
    h->frameMouseX16.store(uint32_t(int64_t(std::llround(x * 16.0))));
    h->frameMouseY16.store(uint32_t(int64_t(std::llround(y * 16.0))));
    h->frameMouseValid.store(1);
}

// The shift, in pixels, for a frame whose picture is that of `madeMs` (when the application presented it),
// shown now: the mouse movement from when the game read the mouse for it until now, times the gain. False
// when frame warp is off or cannot run; the header says why (layerWarpState).
static bool WarpShiftFor(DeviceChain* dc, SwapchainState& sc, double madeMs, int* dx, int* dy) {
    *dx = *dy = 0;
    ShmHeader* h = dc->shm.hdr;
    if (!h) return false;
    if (!WarpOn(dc) || sc.warpOff || madeMs <= 0.0) {
        if (!WarpOn(dc) && h->layerWarpState.load() != 0) h->layerWarpState.store(0);
        return false;
    }
    dlssnr::MouseInput& mouse = dlssnr::MouseInput::Get();
    mouse.Open();
    if (!mouse.Usable()) {
        h->layerWarpState.store(2);
        return false;
    }
    const double now = NowMs();
    if (WarpCursorPause()) {
        h->layerWarpState.store(3);
        return false;
    }
    h->layerWarpState.store(1);
    const double frame = sc.intervalMs > 0.0 ? std::min(sc.intervalMs, 50.0) : 16.7;
    const double from = madeMs - frame * WarpLead();
    if (now - from > 250.0) return false;  // a pause, a loading screen: not a frame of a turn
    double mx = 0.0, my = 0.0;
    mouse.Between(from, now, &mx, &my);
    float gain = BitsToFloat(h->warpGainBits.load());
    if (!(gain > 0.0f && gain <= 100.0f)) gain = 1.0f;
    static const double invertY = [] {
        const char* e = getenv("DLSSNR_WARP_INVERT_Y");
        return e && e[0] == '1' ? -1.0 : 1.0;
    }();
    // The mouse to the right turns the camera right, and the picture moves left; down, and it moves up.
    const double g = double(gain) * double(sc.width) / 1920.0;
    const double fx = -mx * g, fy = -my * g * invertY;
    *dx = int(std::lround(fx));
    *dy = int(std::lround(fy));
    h->layerWarpPxBits.store(FloatToBits(float(std::sqrt(fx * fx + fy * fy))));
    return true;
}

// Frame warp on `image` (in PRESENT_SRC_KHR, left there), into `cb`, before the overlays: the OSD and the
// labels stay where they are.
static void RecordWarp(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image, double madeMs) {
    int dx = 0, dy = 0;
    if (!WarpShiftFor(dc, sc, madeMs, &dx, &dy)) return;
    if (!sc.warp) {
        if (!dc->instance) {
            sc.warpOff = true;
            return;
        }
        sc.warp = std::make_unique<dlssnr::FrameWarpVk>(&dc->table, &dc->instance->table, dc->self, dc->physical,
                                                        sc.format, sc.width, sc.height);
        if (!sc.warp->Usable()) {
            Log("[warp] unavailable on this swapchain: %s", sc.warp->Reason());
            sc.warp.reset();
            sc.warpOff = true;
            return;
        }
        Log("[warp] frame warp on %ux%u, mouse through %s, lead %.2f frame", sc.width, sc.height,
            dlssnr::MouseInput::Get().Backend(), WarpLead());
    }
    // The game's HUD corners stay where they are (the window's Keep HUD still).
    dlssnr::FrameWarpVk::Keep keep[4];
    uint32_t nk = 0;
    if (const ShmHeader* h = dc->shm.hdr) {
        const uint32_t wp = std::min<uint32_t>(50, h->warpHudWidthPct.load());
        const uint32_t hp = std::min<uint32_t>(50, h->warpHudHeightPct.load());
        const int kw = int(sc.width * wp / 100), kh = int(sc.height * hp / 100);
        const int W = int(sc.width), H = int(sc.height);
        if (kw > 0 && kh > 0) {
            if (h->warpHudTopLeft.load()) keep[nk++] = {0, 0, kw, kh};
            if (h->warpHudTopRight.load()) keep[nk++] = {W - kw, 0, kw, kh};
            if (h->warpHudBottomLeft.load()) keep[nk++] = {0, H - kh, kw, kh};
            if (h->warpHudBottomRight.load()) keep[nk++] = {W - kw, H - kh, kw, kh};
        }
    }
    const double t0 = NowMs();
    sc.warp->Record(cb, image, dx, dy, keep, nk);
    // The cost, logged every 10 seconds: how far, how long on the GPU and the CPU, and how busy the mouse is.
    const uint32_t shift = uint32_t(std::abs(dx) + std::abs(dy));
    sc.warpCpuMs += NowMs() - t0;
    sc.warpShiftSum += shift;
    sc.warpShiftMax = std::max(sc.warpShiftMax, shift);
    ++sc.warpN;
    const double now = NowMs();
    if (sc.warpLogMs == 0.0) {
        sc.warpLogMs = now;
        sc.warpEvents = dlssnr::MouseInput::Get().Events();
    } else if (now - sc.warpLogMs >= 10000.0) {
        const uint64_t ev = dlssnr::MouseInput::Get().Events();
        Log("[warp] last %.0f s: %u warps, shift avg %.0f max %u px, GPU %.2f ms (max %.2f), record %.3f ms, "
            "mouse %.0f events/s",
            (now - sc.warpLogMs) / 1000.0, sc.warpN, sc.warpShiftSum / sc.warpN, sc.warpShiftMax, sc.warp->GpuMs(),
            sc.warp->TakeMaxMs(), sc.warpCpuMs / sc.warpN, double(ev - sc.warpEvents) * 1000.0 / (now - sc.warpLogMs));
        sc.warpLogMs = now;
        sc.warpEvents = ev;
        sc.warpCpuMs = sc.warpShiftSum = 0.0;
        sc.warpN = sc.warpShiftMax = 0;
    }
}

static void CountPresent(DeviceChain* dc, SwapchainState& sc) {
    const double now = NowMs();
    sc.warpPrevMs = sc.warpCurMs;
    sc.warpCurMs = now;
    if (sc.lastRealMs > 0.0) {
        const double dt = now - sc.lastRealMs;
        // The pacing hold is half this interval; measured with the hold in it, the interval would grow
        // by the hold, the hold with it, and the game would end up at half its own rate.
        const double own = std::max(1.0, dt - dc->lastExtraMs);
        dc->lastExtraMs = 0.0;
        if (dt > 0.0 && dt < 100.0)
            sc.intervalMs = sc.intervalMs > 0.0 ? sc.intervalMs * 0.9 + own * 0.1 : own;
        StreamCap(dc, sc, now);
        // Every gap up to a second goes into the 1% low; a longer one is a pause, not a frame.
        if (dt > 0.0 && dt < 1000.0) {
            sc.gaps[sc.gapPos] = float(dt);
            sc.gapPos = (sc.gapPos + 1) % SwapchainState::kGaps;
            if (sc.gapCount < SwapchainState::kGaps) ++sc.gapCount;
            if (++sc.gapsSincePublish >= 30 && sc.gapCount >= 30 && dc->shm.hdr) {
                sc.gapsSincePublish = 0;
                float sorted[SwapchainState::kGaps];
                std::copy(sc.gaps, sc.gaps + sc.gapCount, sorted);
                const uint32_t k = uint32_t(double(sc.gapCount) * 0.99);
                std::nth_element(sorted, sorted + k, sorted + sc.gapCount);
                dc->shm.hdr->layerFrameP99Bits.store(FloatToBits(sorted[k]));
                sc.p99Ms = sorted[k];
                // The 0.1% low needs a full ring to mean anything; until then it is the 1% low's.
                const uint32_t k2 = std::min(sc.gapCount - 1, uint32_t(double(sc.gapCount) * 0.999));
                std::nth_element(sorted + k, sorted + k2, sorted + sc.gapCount);
                sc.p999Ms = sorted[k2];
            }
        }
    }
    // Every 10 s: the game's frame rate as the layer sees it, the worst gap, and what the layer's overlay
    // submit (OSD, labels) cost on the game's present, its wait for an old overlay to finish included.
    if (sc.lastRealMs > 0.0) sc.paceWorstMs = std::max(sc.paceWorstMs, now - sc.lastRealMs);
    ++sc.paceFrames;
    if (sc.paceLogMs == 0.0) {
        sc.paceLogMs = now;
        sc.paceFrames = 0;
        sc.paceWorstMs = 0.0;
    } else if (now - sc.paceLogMs >= 10000.0) {
        const double secs = (now - sc.paceLogMs) / 1000.0;
        const uint32_t n = std::max(1u, sc.paceOverlays);
        Log("[pace] last %.0f s: %.1f fps, worst frame %.1f ms; NR %s, OSD %s; overlay %u x %.2f ms avg %.2f max "
            "(waiting for an old overlay %.2f avg %.2f max)",
            secs, sc.paceFrames / secs, sc.paceWorstMs, dc->shm.hdr && ShmNeuralEnabled(dc->shm) ? "on" : "off",
            dc->shm.hdr && dc->shm.hdr->osdShown.load() ? "shown" : "hidden", sc.paceOverlays,
            sc.paceOverlayMs / n, sc.paceOverlayMax, sc.paceWaitMs / n, sc.paceWaitMax);
        sc.paceLogMs = now;
        sc.paceFrames = sc.paceOverlays = 0;
        sc.paceWorstMs = sc.paceOverlayMs = sc.paceOverlayMax = sc.paceWaitMs = sc.paceWaitMax = 0.0;
    }
    sc.lastRealMs = now;
    ++sc.osdFrames;
}

// The newest `count` gaps, oldest first: the OSD's graph.
static std::vector<float> RecentGaps(const SwapchainState& sc, uint32_t count) {
    const uint32_t n = std::min(count, sc.gapCount);
    std::vector<float> out(n);
    for (uint32_t i = 0; i < n; ++i)
        out[i] = sc.gaps[(sc.gapPos + SwapchainState::kGaps - n + i) % SwapchainState::kGaps];
    return out;
}

static bool OsdShown(DeviceChain* dc) { return dc->shm.hdr && dc->shm.hdr->osdShown.load() != 0; }

static std::string OsdFmt(const char* fmt, ...) {
    char buf[96];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

// The OSD's lines, from this swapchain's own counters, the header and the machine's readings.
static std::vector<dlssnr::OsdLine> OsdLines(DeviceChain* dc, SwapchainState& sc, double now) {
    const ShmHeader* h = dc->shm.hdr;
    // Frames per second over the time since the last repaint, smoothed so the digits do not jitter.
    if (sc.osdBaseMs > 0.0 && now > sc.osdBaseMs) {
        const double span = (now - sc.osdBaseMs) / 1000.0;
        const double game = double(sc.osdFrames - sc.osdBaseFrames) / span;
        const double gen = double(sc.genShown - sc.osdBaseGen) / span;
        sc.osdGameFps = sc.osdGameFps > 0.0 ? sc.osdGameFps * 0.6 + game * 0.4 : game;
        sc.osdGenFps = sc.osdGenFps * 0.6 + gen * 0.4;
    }
    sc.osdBaseMs = now;
    sc.osdBaseFrames = sc.osdFrames;
    sc.osdBaseGen = sc.genShown;

    const dlssnr::sysstats::Readings& r = dlssnr::sysstats::Now();
    std::vector<dlssnr::OsdLine> lines;
    const double total = sc.osdGameFps + sc.osdGenFps;
    const bool fg = sc.osdGenFps >= 0.5;
    // Whose numbers these are: with a streamed game the picture comes from another machine, and none of
    // this is about that machine.
    {
        dlssnr::OsdLine title;
        title.label = "THIS IS YOUR PC STATS";
        title.title = true;
        lines.push_back(title);
    }
    lines.push_back({"FPS", fg ? OsdFmt("%.0f  (%.0f + %.0f FG)", total, sc.osdGameFps, sc.osdGenFps)
                               : OsdFmt("%.0f", sc.osdGameFps)});
    {
        // The real frames' gaps: the newest one the graph shows, and the slowest of those.
        const std::vector<float> recent = RecentGaps(sc, SwapchainState::kGraphGaps);
        std::string frame = total > 0.5 ? OsdFmt("%.1f MS", 1000.0 / total) : std::string("-");
        if (!recent.empty()) frame += OsdFmt("   MAX %.1f MS", double(*std::max_element(recent.begin(), recent.end())));
        lines.push_back({"FRAME", frame});
    }
    {
        std::string lows;
        if (sc.p99Ms > 0.0f) lows += OsdFmt("1%% %.0f", 1000.0 / double(sc.p99Ms));
        if (sc.p999Ms > 0.0f) lows += OsdFmt("   0.1%% %.0f", 1000.0 / double(sc.p999Ms));
        dlssnr::OsdLine low{"LOWS", lows.empty() ? std::string("-") : lows};
        low.graphBelow = true;   // the frame-time graph sits under the frame rate's lines
        lines.push_back(low);
    }
    std::string gpu;
    const auto add = [](std::string& to, const std::string& part) { to += (to.empty() ? "" : "  ") + part; };
    if (r.gpuPct >= 0) add(gpu, OsdFmt("%.0f%%", double(r.gpuPct)));
    if (r.gpuW >= 0) add(gpu, OsdFmt("%.0f W", double(r.gpuW)));
    if (r.gpuTempC >= 0) add(gpu, OsdFmt("%.0f^C", double(r.gpuTempC)));
    if (r.gpuMHz >= 0) add(gpu, OsdFmt("%.0f MHZ", double(r.gpuMHz)));
    lines.push_back({"GPU", gpu.empty() ? std::string("-") : gpu});
    if (r.vramTotalGB > 0) lines.push_back({"VRAM", OsdFmt("%.1f / %.0f GB", double(r.vramUsedGB), double(r.vramTotalGB))});
    std::string cpu;
    if (r.cpuPct >= 0) add(cpu, OsdFmt("%.0f%%", double(r.cpuPct)));
    if (r.cpuW >= 0) add(cpu, OsdFmt("%.0f W", double(r.cpuW)));
    if (r.cpuTempC >= 0) add(cpu, OsdFmt("%.0f^C", double(r.cpuTempC)));
    if (r.gameCpuPct >= 0) add(cpu, OsdFmt(" GAME %.0f%%", double(r.gameCpuPct)));
    lines.push_back({"CPU", cpu.empty() ? std::string("-") : cpu});
    if (r.ramTotalGB > 0) {
        std::string ram = OsdFmt("%.1f / %.0f GB", double(r.ramUsedGB), double(r.ramTotalGB));
        if (r.gameRamGB >= 0) ram += OsdFmt("   GAME %.1f GB", double(r.gameRamGB));
        lines.push_back({"RAM", ram});
    }
    if (h) {
        // The layer's own time per frame (the model's round trip included), and its share of the time the
        // game gives each frame: past 100 % the work slows the game down. With neural rendering off the
        // layer does no work; the header still holds the last value.
        const double work = double(BitsToFloat(h->layerMsBits.load()));
        std::string w = OsdFmt("%.1f MS", work);
        if (sc.osdGameFps > 1.0) w += OsdFmt("   BUDGET %.0f%%", work / (1000.0 / sc.osdGameFps) * 100.0);
        lines.push_back({"WORK", ShmNeuralEnabled(h) ? w : std::string("-   NR OFF")});
        const unsigned passed = h->layerPassedThrough.load(), genSkipped = h->layerGenSkipped.load();
        lines.push_back({"PACE", fg ? OsdFmt("WAIT %.1f MS   SKIP %u + %u", double(BitsToFloat(h->layerHoldMsBits.load())),
                                             passed, genSkipped)
                                    : OsdFmt("SKIP %u", passed)});
        lines.push_back({"NR", h->enabled.load()
                                   ? OsdFmt("ON  MODEL %.1f MS", double(BitsToFloat(h->helperEvalMsBits.load())))
                                   : std::string("OFF")});
        const uint32_t fgShown = h->fgCap.load() && h->fgMode.load() > h->fgCap.load() ? h->fgCap.load() : h->fgMode.load();
        lines.push_back({"HOOK", dc->instance ? dc->instance->api : "VULKAN"});
        lines.push_back({"MODE", OsdFmt("%s | %s | %uX%u", fgShown ? OsdFmt(fgShown != h->fgMode.load() ? "FG %uX FIT" : "FG %uX", fgShown + 1).c_str() : "FG OFF",
                                        h->pipeline.load() ? "ALONGSIDE" : "IN SYNC", sc.width, sc.height)});
        if (h->warpOn.load() != 0 || h->latewarpWant.load() == 2) {
            const uint32_t st = h->latewarpState.load();
            const bool nr = ShmNeuralEnabled(dc->shm);
            lines.push_back({"WARP", !nr      ? std::string("NEEDS NR ON")
                                     : st == 1 ? OsdFmt("ON  %.2f DEG  %.2f MS", double(BitsToFloat(h->latewarpYawBits.load())),
                                                        double(BitsToFloat(h->latewarpMsBits.load())))
                                     : st == 2 ? std::string("FAILED  SEE HELPER LOG")
                                     : st == 3 ? std::string("PAUSED  CURSOR")
                                     : st == 4 ? std::string("NO MOUSE")
                                     : st == 5 ? std::string("NO NVNGX_LATEWARP.DLL")
                                     : st == 6 ? std::string("OFF WITH FG")
                                               : std::string("STARTING")});
        }
        if (WarpOn(dc)) {
            const uint32_t st = h->layerWarpState.load();
            lines.push_back({"SHIFT", st == 2   ? std::string("NO MOUSE")
                                     : st == 3 ? std::string("PAUSED  CURSOR")
                                               : OsdFmt("ON  %.0f PX  GAIN %.2f  GPU %.2f MS",
                                                        double(BitsToFloat(h->layerWarpPxBits.load())),
                                                        double(BitsToFloat(h->warpGainBits.load())),
                                                        sc.warp ? sc.warp->GpuMs() : 0.0)});
        }
    }
    // The hardware, in grey at the bottom: what these numbers are about.
    if (r.namesReady.load(std::memory_order_acquire)) {
        for (const char* name : { r.gpuName, r.cpuName }) {
            if (!*name) continue;
            dlssnr::OsdLine hw;
            hw.label = name;
            hw.title = true;
            hw.dim = true;
            lines.push_back(hw);
        }
    }
    return lines;
}

// The OSD over `image` (in PRESENT_SRC, left there), when it is shown. Called for real frames, frames the
// layer passed through, and generated frames alike, so it never blinks.
// repaint false (a generated frame): draw the picture painted last, never paint a new one. Painting is CPU
// work (the text and the graph into an image) every 50 ms; on the present thread it made every such frame
// late, a regular 20 Hz judder the user saw as flicker with the OSD on. The real frame's present paints.
static void RecordOsd(DeviceChain* dc, SwapchainState& sc, VkCommandBuffer cb, VkImage image, bool repaint = true) {
    if (!OsdShown(dc) || sc.osdOff || HdrOverlaySkipped(sc)) return;
    if (!sc.osd) {
        if (!dc->instance) { sc.osdOff = true; return; }
        const double t0 = NowMs();
        sc.osd = std::make_unique<dlssnr::OsdVk>(&dc->table, &dc->instance->table, dc->self, dc->physical,
                                                 sc.format, sc.width, sc.height);
        Log("[osd] built in %.1f ms", NowMs() - t0);
        if (!sc.osd->Usable()) {
            Log("[osd] unavailable: %s", sc.osd->Reason());
            sc.osd.reset();
            sc.osdOff = true;
            return;
        }
    }
    dlssnr::sysstats::Start();
    {
        // Once: how long the stats thread took to open NVML (it runs beside the game; a long time here
        // with the game frozen means the driver made the present wait for it).
        static std::atomic<bool> said{false};
        const auto& r = dlssnr::sysstats::Now();
        if (r.namesReady.load(std::memory_order_acquire) && !said.exchange(true))
            Log("[osd] stats sources open: nvml load %.1f ms, init %.1f ms", double(r.nvmlLoadMs), double(r.nvmlInitMs));
    }
    const double now = NowMs();
    if (!repaint) {
        // Nothing to draw until the real frame has painted once.
    } else if (now >= sc.osdNextMs) {
        sc.osdNextMs = now + 250.0;
        sc.osdGraphNextMs = now + 50.0;
        sc.osd->SetLines(OsdLines(dc, sc, now));
        sc.osd->SetGraph(RecentGaps(sc, SwapchainState::kGraphGaps));
    } else if (now >= sc.osdGraphNextMs) {
        // The graph moves twenty times a second; the numbers keep their four.
        sc.osdGraphNextMs = now + 50.0;
        sc.osd->SetGraph(RecentGaps(sc, SwapchainState::kGraphGaps));
    }
    sc.osd->SetHdrMode(OverlayHdrMode(sc));
    sc.osd->Record(cb, image);
}

// The toggle key's label: 3 s, a quick 0.25 s fade in and a 0.7 s fade out, so A/B comparisons with
// F12 are not covered for long. DLSSNR_BADGE=0 turns this off too.
static float ToggleFade(double now) {
    static const bool off = [] {
        const char* v = getenv("DLSSNR_BADGE");
        return v && *v == '0';
    }();
    if (off) return 0.0f;
    const double t = (now - g_toggleMs) / 1000.0;
    double a = 0.0;
    if (t < 0.0) a = 0.0;
    else if (t < 0.25) a = t / 0.25;
    else if (t < 2.3) a = 1.0;
    else if (t < 3.0) a = (3.0 - t) / 0.7;
    a = a * a * (3.0 - 2.0 * a);
    return float(a);
}

// Drawn in a submit of its own just before the present, on the present's queue, after everything
// the layer itself submitted for this frame. It takes the application's wait semaphores when nothing
// before it did (neural rendering off), so the present then goes out with none, as on the composed
// path.
// only: 0 the label and the OSD, 1 the label alone, 2 the OSD alone. A frame the present thread shows gets
// its OSD there (2), right before it goes out after its generated frames: drawn here, on the game's thread,
// it came out newer than on the generated frames shown before it, and the OSD swapped between the two
// every frame.
static void DrawToggleLabel(DeviceChain* dc, VkQueue queue, const VkPresentInfoKHR* pi, bool* waitsConsumed,
                            int only, double warpMadeMs) {
    const float fade = only == 2 ? 0.0f : ToggleFade(NowMs());
    // The OSD rides this submit too: it goes on every presented frame, composed or not. So does frame warp,
    // first, so the OSD and the labels stay put.
    const bool osd = only != 1 && OsdShown(dc);
    const bool warp = only != 1 && warpMadeMs >= 0.0 && WarpOn(dc);
    if (fade <= 0.0f && !osd && !warp) return;
    VkDevice d = dc->self;
    for (uint32_t i = 0; i < pi->swapchainCount; ++i) {
        auto sit = dc->swapchains.find(pi->pSwapchains[i]);
        if (sit == dc->swapchains.end()) continue;
        SwapchainState& sc = sit->second;
        if (!sc.ready || sc.passThrough || !sc.pool || pi->pImageIndices[i] >= sc.images.size()) continue;
        if (!IsPrimary(d, pi->pSwapchains[i])) continue;
        const bool noOverlay = HdrOverlaySkipped(sc);
        if (noOverlay && !warp) return;

        dlssnr::BadgeVk* labelToDraw = nullptr;
        if (fade > 0.0f && !sc.labelsOff && !noOverlay) {
            std::unique_ptr<dlssnr::BadgeVk>& label = sc.labels[uint32_t(g_labelKind)];
            // The Passes label says a number, so it is rebuilt when the number changes.
            if (label && g_labelKind == dlssnr::BadgeKind::Passes && label->Hint() != g_labelText) label.reset();
            if (!label && dc->instance) {
                label = std::make_unique<dlssnr::BadgeVk>(&dc->table, &dc->instance->table, d, dc->physical,
                                                          sc.format, sc.width, sc.height, g_labelKind,
                                                          g_labelKind == dlssnr::BadgeKind::Passes ? g_labelText
                                                                                                    : std::string());
                if (!label->Usable()) {
                    Log("[badge] toggle label unavailable: %s", label->Reason());
                    label.reset();
                    sc.labelsOff = true;
                }
            }
            labelToDraw = label.get();
        }
        if (!labelToDraw && !(osd && !sc.osdOff) && !warp) return;
        if (!sc.labelCb[0]) {
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = sc.pool;
            ai.commandBufferCount = SwapchainState::kLabelRing;
            VkFenceCreateInfo fci{};
            fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            bool ok = dc->vkAllocateCommandBuffers(d, &ai, sc.labelCb) == VK_SUCCESS;
            for (uint32_t k = 0; ok && k < SwapchainState::kLabelRing; ++k)
                ok = SetLoaderData(dc, sc.labelCb[k]) &&
                     dc->vkCreateFence(d, &fci, nullptr, &sc.labelFence[k]) == VK_SUCCESS;
            if (!ok) {
                Log("[badge] could not set up the toggle label's command buffers");
                sc.labelsOff = true;
                return;
            }
        }

        // A slot three labels old. Waited on briefly; if the GPU is that far behind, skip this frame's
        // label rather than stall the game for it.
        const uint32_t slot = sc.labelSlot;
        const double tOverlay = NowMs();
        if (sc.labelSubmitted[slot]) {
            const VkResult wr = dc->vkWaitForFences(d, 1, &sc.labelFence[slot], VK_TRUE, 50ull * 1000ull * 1000ull);
            const double waited = NowMs() - tOverlay;
            sc.paceWaitMs += waited;
            sc.paceWaitMax = std::max(sc.paceWaitMax, waited);
            if (wr != VK_SUCCESS) return;
            dc->vkResetFences(d, 1, &sc.labelFence[slot]);
            sc.labelSubmitted[slot] = false;
        }
        VkCommandBuffer cb = sc.labelCb[slot];
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (dc->vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return;
        dlssnr::GpuMark(cb, "overlay submit: start");
        if (warp) RecordWarp(dc, sc, cb, sc.images[pi->pImageIndices[i]], warpMadeMs > 0.0 ? warpMadeMs : sc.warpCurMs);
        if (labelToDraw) {
            labelToDraw->SetHdrMode(OverlayHdrMode(sc));
            labelToDraw->Record(cb, sc.images[pi->pImageIndices[i]], fade);
        }
        if (osd) RecordOsd(dc, sc, cb, sc.images[pi->pImageIndices[i]]);
        dlssnr::GpuMark(cb, "overlay submit: end");
        if (dc->vkEndCommandBuffer(cb) != VK_SUCCESS) return;

        const uint32_t waitCount = *waitsConsumed ? 0u : pi->waitSemaphoreCount;
        std::vector<VkPipelineStageFlags> stages(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = waitCount;
        si.pWaitSemaphores = waitCount ? pi->pWaitSemaphores : nullptr;
        si.pWaitDstStageMask = waitCount ? stages.data() : nullptr;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        if (dc->vkQueueSubmit(queue, 1, &si, sc.labelFence[slot]) != VK_SUCCESS) return;
        {
            const double took = NowMs() - tOverlay;
            sc.paceOverlayMs += took;
            sc.paceOverlayMax = std::max(sc.paceOverlayMax, took);
            ++sc.paceOverlays;
        }
        sc.labelSubmitted[slot] = true;
        sc.labelSlot = (slot + 1) % SwapchainState::kLabelRing;
        if (waitCount) *waitsConsumed = true;
        return;  // the primary swapchain only
    }
}

static bool ProcessPresentPipelined(DeviceChain* dc, SwapchainState& sc, VkQueue queue,
                                    VkImage swapchainImage, uint32_t waitCount,
                                    const VkSemaphore* waitSemaphores, bool* waitsConsumed,
                                    dlssnr::FrameSettings& fs, double t0);

// Returns true if the swapchain image now holds the composed frame.
//
// Three steps around one round trip. The pass encodes a proxy of the frame on the GPU, that proxy
// crosses to the helper and comes back as the model's answer, and the pass composes the answer onto
// the frame. The proxy's crossing is fenced on the CPU because the model is in another process and
// there is nothing to wait on but a sequence number; the answer's return is not -- leg 2 and the
// present are ordered by the queue itself, and the fence that covers leg 2 is only waited on at the
// start of the NEXT frame, where the command buffer and the composed surfaces are reused.
//
// The caller's present semaphores are consumed by the first submit, because that submit is the first
// thing to touch the image. They are therefore unsignalled by the time this returns and must not be
// handed to vkQueuePresentKHR again; the caller presents with none.
//
// Every path out leaves the swapchain image in PRESENT_SRC_KHR, including the ones that give up.
static bool ProcessPresent(DeviceChain* dc, SwapchainState& sc, VkQueue queue,
                            VkImage swapchainImage, uint32_t waitCount,
                            const VkSemaphore* waitSemaphores, bool repaint,
                            bool* waitsConsumed) {
    if (waitsConsumed) *waitsConsumed = false;
    if (!repaint) sc.genReady = false;
    if (!sc.comp) return false;
    VkDevice d = dc->self;
    VkCommandBuffer cb = sc.cb;
    const bool time = TimeEnabled();
    // Always taken: the layer's time per frame goes to the header for the OSD's WORK line and the window.
    const double t0 = NowMs();

    // The previous frame's compose, if it is still running, must finish before anything here
    // touches the surfaces it reads or the command buffer it was recorded into. Waiting here rather
    // than at the end of that frame keeps the game thread out of the GPU's way for the whole of the
    // helper's round trip. The capture pair that compose recorded lands with it.
    if (sc.leg2Pending) {
        Stage(g_stPresent, "waiting for the previous frame's compose (leg 2 fence)");
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.fenceLeg2, VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(leg2)"))
            return false;
        dc->vkResetFences(d, 1, &sc.fenceLeg2);
        sc.leg2Pending = false;
        sc.comp->WriteCapturedFrame();
    }

    dlssnr::FrameSettings fs = dlssnr::FrameSettings::Read(dc->shm.hdr);
    // A repaint holds the captured frame, whatever the setting says.
    //
    // Held, the frame is not read back from the swapchain while the encode, the model and the resolve
    // all run again -- which is the whole of what composing a still picture again means. Without it
    // this path reads the swapchain, and on a repaint the swapchain holds the previous composed
    // output: each redraw would compose on top of the last and the edits would stack.
    if (repaint) fs.holdFrame = 1;
    // Nor does it run alongside: a repaint is one frame with nothing to overlap, and it must not
    // leave work in the pipelined ring behind it.
    if (repaint) fs.pipelined = false;

    // The HDR decision, made once per frame before anything is sized or encoded.
    //
    // hdrActive is what this process intends; proxyFormat is what the helper actually built, and the
    // float encode is only taken when both agree -- a model that refused the float input leaves the
    // frame on the 8-bit path it has always used. hdrActive doubles as the echo the helper reads, so
    // it builds the float images only for a layer that has said it will feed them.
    const uint32_t hdrMode = dc->shm.hdr ? dc->shm.hdr->hdrMode.load() : kHdrAuto;
    const bool hdrActive = hdrMode != kHdrOff && (hdrMode == kHdrForce || sc.hdrKind != kHdrNone);
    const bool hdrProxy = hdrActive && dc->shm.hdr &&
                          dc->shm.hdr->proxyFormat.load() == kProxyRgba16F;
    const uint32_t hdrTransfer = sc.hdrKind == kHdrPq10 ? 1u : 0u;

    const bool linearHdr =
        hdrProxy || dlssnr::ColourIsLinearHdr(sc.format, dc->shm.hdr ? dc->shm.hdr->colourMode.load() : kColourAuto);

    // Point the transport at the shared-memory regions before Prepare sizes anything, so the first
    // frame at a new raster imports the mapping instead of building staging that then has to be
    // thrown away. The regions are mapped at the model's own size, which is what the GPU copies
    // into and out of.
    if (dc->shm.hdr && ShmOpen(dc->shm)) {
        uint32_t mw = 0, mh = 0;
        dlssnr::Composition::ModelExtent(sc.width, sc.height, fs, mw, mh);
        const size_t needBytes = size_t(mw) * mh * (hdrProxy ? 8 : 4);
        // A remap unmaps the pages the transport buffers alias, so pipelined frames still reading
        // them have to be finished first.
        if (needBytes > dc->shm.mappedFrameBytes || !dc->shm.inPixels || !dc->shm.outPixels) DrainRing(dc, sc);
        if (ShmMapFrames(dc->shm, needBytes))
            sc.comp->SetTransport(dc->shm.inPixels, dc->shm.outPixels, dc->shm.mappedFrameBytes);
        else
            sc.comp->SetTransport(nullptr, nullptr, 0);
    } else {
        sc.comp->SetTransport(nullptr, nullptr, 0);
    }

        // ---- Phase 5: the dma-buf exchange ----
    //
    // The helper owns both images that cross the boundary and names their exported dma-bufs in
    // the header; this process takes its own reference on each through pidfd_getfd (or /proc on older kernels).
    // Everything here is best-effort and restated every frame: a descriptor that cannot be opened
    // or imported leaves that direction on the shared-memory transport, which is the arrangement
    // that shipped before. The flags written below say which surfaces this frame's bytes travel
    // through, and the helper honours them on exactly the frame they were set for.
    sc.comp->SetDmaBuf(DmaBufEnabled());

    if (!sc.comp->Prepare(sc.width, sc.height, sc.format, fs, linearHdr, hdrProxy, hdrTransfer,
                          [dc, &sc] { DrainRing(dc, sc); })) {
        Log("[layer] composition cannot run here: %s", sc.comp->Reason());
        return false;
    }

    // A repaint has no picture of its own to fall back on.
    //
    // Prepare rebuilds when the model's raster changes, and a rebuild that cannot keep the captured
    // frame -- a real change of size or working format -- leaves nothing to compose again. The pass
    // would then read the frame from the swapchain, and on a repaint that image holds the previous
    // composed output, so the edit would land on top of the edit. Better to draw nothing and wait for
    // the application to produce a frame of its own.
    if (repaint && !sc.comp->HasCapturedFrame()) {
        static std::once_flag said;
        std::call_once(said, [] {
            Log("[layer] idle repaint: the rebuild could not keep the captured frame; waiting for a "
                "real one rather than composing the screen back onto itself");
        });
        return false;
    }

    if (dc->shm.hdr) {
        dc->shm.hdr->hdrDetected.store(sc.hdrKind);
        // The intent, not the format-gated decision: the helper builds the float images only for a
        // layer that has said it will feed them, and that handshake has to start while the proxy is
        // still 8-bit. Publishing HdrProxyActive() here would wait on proxyFormat, which waits on
        // this field, and neither would ever move.
        dc->shm.hdr->hdrActive.store(hdrActive ? 1u : 0u);
    }

    if (sc.comp->DmaBuf() && dc->shm.hdr) {
        ShmHeader* hdr = dc->shm.hdr;
        const uint32_t ps = hdr->proxyExportSeq.load();
        if (ps && ps != dc->proxySeqSeen) {
            DrainRing(dc, sc);
            const int fd = AdoptPeerFd(hdr->proxyPid.load(), hdr->proxyFd.load());
            if (fd >= 0 && sc.comp->ImportProxy(fd, sc.comp->ModelWidth(), sc.comp->ModelHeight()))
                dc->proxySeqSeen = ps;
            else if (static std::atomic<int> said{0}; said.fetch_add(1) < 5)
                Log("[comp] could not import the helper's proxy image (seq %u, handle %s); frames use shared memory",
                    ps, fd >= 0 ? "opened" : "NOT opened");
        } else if (!ps) {
            dc->proxySeqSeen = 0;
        }
        const uint32_t as = hdr->answerExportSeq.load();
        if (as && as != dc->answerSeqSeen) {
            DrainRing(dc, sc);
            const int fd = AdoptPeerFd(hdr->answerPid.load(), hdr->answerFd.load());
            if (fd >= 0 && sc.comp->ImportAnswerFd(fd, sc.comp->ModelWidth(), sc.comp->ModelHeight()))
                dc->answerSeqSeen = as;
            else if (static std::atomic<int> said{0}; said.fetch_add(1) < 5)
                Log("[comp] could not import the helper's answer image (seq %u, handle %s); answers use shared memory",
                    as, fd >= 0 ? "opened" : "NOT opened");
        } else if (!as) {
            dc->answerSeqSeen = 0;
        }
        const uint32_t gs = hdr->genExportSeq.load();
        if (gs && gs != dc->genSeqSeen && FrameGenWanted(dc) && sc.comp->CanShowGenerated()) {
            DrainRing(dc, sc);
            const int fd = AdoptPeerFd(hdr->genPid.load(), hdr->genFd.load());
            const uint32_t rows = std::max(1u, std::min(hdr->genCount.load(), kMaxGenFrames));
            if (fd >= 0 && sc.comp->ImportGeneratedFd(fd, sc.comp->ModelWidth(), sc.comp->ModelHeight() * rows, rows))
                dc->genSeqSeen = gs;
            else if (static std::atomic<int> said{0}; said.fetch_add(1) < 5)
                Log("[mfg] could not import the helper's generated-frame image (seq %u, handle %s)", gs,
                    fd >= 0 ? "opened" : "NOT opened");
        } else if (!gs) {
            dc->genSeqSeen = 0;
        }
    }

    // One decision, made before the request goes out: the echo the helper reads and the surfaces
    // this frame writes and composes from are the same decision, not two that must agree. The
    // echo names the export sequence this process holds a reference at, so the helper reads the
    // fd path only for the very image the layer imported -- not a stale one behind a restart.
    // The answer rides the imported image whenever there is one. This used to read its own flag back
    // (SetAnswerViaFd(AnswerViaFd())), and the flag starts false, so it never came on: every answer
    // went through shared memory, and with it every generated frame (the helper only sends those the
    // GPU way alongside a GPU-way answer). DLSSNR_ANSWER_FD=0 keeps the old shared-memory answer.
    static const bool answerFdAllowed = [] {
        const char* v = getenv("DLSSNR_ANSWER_FD");
        return !(v && v[0] == '0');
    }();
    sc.comp->SetAnswerViaFd(answerFdAllowed);
    const bool answerViaFd = sc.comp->AnswerViaFd();
    if (answerViaFd) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) Log("[comp] answers now come back GPU to GPU (imported image)");
    }
    if (dc->shm.hdr) {
        dc->shm.hdr->layerProxySeq.store(sc.comp->ProxyActive() ? dc->proxySeqSeen : 0u);
        dc->shm.hdr->layerAnswerSeq.store(answerViaFd ? dc->answerSeqSeen : 0u);
        // Frame generation only on the path that waits for the answer: the pipelined one composes
        // answers that are frames old, and a frame between two of those is not between the frames
        // being shown.
#ifdef _WIN32
        // Windows: a generated frame is only shown with the spare image (see PresentGenerated); without
        // it, asking for one only costs the helper a 20 MB read-back per frame for nothing.
        const bool canPresentGen = sc.extraImage;
        if (!canPresentGen && FrameGenWanted(dc)) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                Log("[mfg] frame generation is on, but this swapchain has no spare image to show generated frames "
                    "(%ux%u, %zu images; at creation: %s); %s", sc.width, sc.height,
                    sc.images.size(), sc.spareNote[0] ? sc.spareNote : "not seen by the layer",
                    sc.translator ? "asking the game for a new swapchain" : "restart the game");
        }
#else
        const bool canPresentGen = true;
#endif
        const bool genHere = canPresentGen && !fs.pipelined && !repaint && FrameGenWanted(dc) && sc.comp->DmaBuf() &&
                             sc.comp->GeneratedImported() && sc.comp->CanShowGenerated();
        dc->shm.hdr->layerGenSeq.store(genHere ? dc->genSeqSeen : 0u);
        if (FrameGenWanted(dc)) {
            // Once per change: which condition keeps generated frames off the screen.
            static uint32_t last = ~0u;
            const uint32_t st = (canPresentGen ? 1u : 0u) | (fs.pipelined ? 2u : 0u) | (repaint ? 4u : 0u) |
                                (sc.comp->DmaBuf() ? 8u : 0u) | (sc.comp->GeneratedImported() ? 16u : 0u) |
                                (sc.comp->CanShowGenerated() ? 32u : 0u) | (genHere ? 64u : 0u);
            if (st != last) {
                last = st;
                Log("[mfg] generated frames %s: spare image %d, pipelined %d, repaint %d, GPU exchange %d, "
                    "generated image imported %d, swapchain can show it %d (seq held %u)",
                    genHere ? "asked for GPU to GPU" : "NOT asked for", canPresentGen ? 1 : 0, fs.pipelined ? 1 : 0,
                    repaint ? 1 : 0, sc.comp->DmaBuf() ? 1 : 0, sc.comp->GeneratedImported() ? 1 : 0,
                    sc.comp->CanShowGenerated() ? 1 : 0, dc->genSeqSeen);
            }
        }
        // Without the dma-buf (this program cannot open the helper's -- inside the Steam Runtime
        // container, for one), ask for it through the shared-memory file instead.
        // Windows: only when there is no GPU exchange at all. With one, a frame whose generated image
        // is not imported yet waits for it: the shared-memory route hung Doom Eternal on the first
        // generated frame.
#ifdef _WIN32
        const bool genShmAllowed = !sc.comp->DmaBuf();
#else
        const bool genShmAllowed = true;   // Linux: the Steam Runtime container's only way
#endif
        const bool genShm = canPresentGen && genShmAllowed && !genHere && !fs.pipelined && !repaint &&
                            FrameGenWanted(dc) && sc.comp->CanShowGenerated();
        dc->shm.hdr->layerGenShm.store(genShm ? 1u : 0u);
        if (fs.pipelined && !repaint && FrameGenWanted(dc)) {
            static std::once_flag said;
            std::call_once(said, [] {
                Log("[mfg] frame generation is on but the pipelined path is selected; generated frames are "
                    "only shown on the synchronous path (Settings: pipelined off)");
            });
        }
    }

    // A capture is asked for by writing a frame count into the header; taking it clears the request,
    // so one press produces one run rather than one per frame for as long as nobody clears it.
    if (dc->shm.hdr) {
        if (const uint32_t frames = dc->shm.hdr->captureRequest.exchange(0); frames > 0)
            sc.comp->RequestCapture(std::min<uint32_t>(frames, 64));
    }

    // ---- the pipelined path, when asked for and possible ----
    //
    // It needs its surfaces and a motion estimate; without the estimate a stale answer cannot be
    // moved back under its content, and the synchronous path is the honest answer.
    bool pipelined = false;
    if (fs.pipelined) {
        pipelined = sc.comp->EnsurePipeline() && sc.comp->HasGlobalMotion();
        if (!pipelined) {
            static std::once_flag said;
            std::call_once(said, [] {
                Log("[layer] the pipelined path was asked for but cannot run here (no surfaces or no "
                    "motion estimate); the round trip stays in front of the frame");
            });
        }
    }
    if (pipelined) {
        if (!sc.wasPipelined) {
            sc.comp->ResetPipeline();
            sc.wasPipelined = true;
            Log("[layer] running the model alongside the frame (pipelined)");
        }
        // Plus presented the model's answer itself here, warped by one global translation. That
        // answer is 1-3 frames old, and a camera moving through a 3D scene never moves the whole
        // picture by one amount (parallax), so the presented picture wobbled against where the frame
        // really is and snapped on every new answer: the "shaking" of test 2. By default the current
        // frame is the picture and only the model's edit (answer - the proxy it saw) is warped onto
        // it, so geometry is always current and only the look lags. DLSSNR_PIPE_RAW=1 restores the
        // Plus behaviour.
        static const bool rawAnswer = [] {
            const char* v = getenv("DLSSNR_PIPE_RAW");
            const bool on = v && *v == '1';
            Log("[layer] pipelined picture: %s", on ? "the model's answer, warped (DLSSNR_PIPE_RAW=1)"
                                                    : "the current frame with the model's edit warped on");
            return on;
        }();
        fs.compositionBypass = rawAnswer ? 1u : 0u;
        return ProcessPresentPipelined(dc, sc, queue, swapchainImage, waitCount, waitSemaphores,
                                       waitsConsumed, fs, t0);
    }
    if (sc.wasPipelined) {
        DrainRing(dc, sc);
        sc.comp->ResetPipeline();
        sc.wasPipelined = false;
        Log("[layer] back to running the model in front of the frame");
    }
    // A pipelined request still with the helper would answer into the region the round trip below is
    // about to use. Let it clear first; the frame in between is presented as the game drew it.
    if (dc->shm.pendingReq) {
        if (ShmAnswerReady(dc->shm) || NowMs() - dc->shm.publishMs > 1000.0) dc->shm.pendingReq = 0;
        else return false;
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;

    // Only the first submit waits: the later one is ordered behind it on the same queue and fenced
    // besides, and a binary semaphore may be waited on once per signal.
    if (sc.waitStages.size() < waitCount)
        sc.waitStages.resize(waitCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waitCount ? waitSemaphores : nullptr;
    si.pWaitDstStageMask = waitCount ? sc.waitStages.data() : nullptr;
    const auto dropWaits = [&] {
        si.waitSemaphoreCount = 0;
        si.pWaitSemaphores = nullptr;
        si.pWaitDstStageMask = nullptr;
    };

    const auto endAndSubmit = [&](VkFence fence) {
        dlssnr::GpuMark(cb, "sync leg: end");
        if (!NoteVk(dc, dc->vkEndCommandBuffer(cb), "vkEndCommandBuffer")) return false;
        if (!NoteVk(dc, dc->vkQueueSubmit(queue, 1, &si, fence), "vkQueueSubmit")) return false;
        if (waitsConsumed && si.waitSemaphoreCount != 0) *waitsConsumed = true;
        return true;
    };
    const auto waitAndReset = [&](VkFence fence) {
        Stage(g_stPresent, "waiting for a sync leg fence");
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences"))
            return false;
        dc->vkResetFences(d, 1, &fence);
        return true;
    };

    // ---- leg 1: the frame the model is shown ----
    if (!NoteVk(dc, dc->vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer")) return false;
    dlssnr::GpuMark(cb, "sync leg 1: start");
    if (!sc.comp->RecordCapture(cb, swapchainImage, fs)) {
        dc->vkEndCommandBuffer(cb);
        return false;
    }
    // This one fence is real: the proxy the helper is about to read is written by these commands,
    // and the sequence number must not outrun the pixels it announces.
    if (!endAndSubmit(sc.fenceLeg1)) return false;
    if (!waitAndReset(sc.fenceLeg1)) return false;
    dropWaits();
    sc.comp->ConsumeMeter();
    const double tCapture = time ? NowMs() : 0.0;

    // ---- the round trip ----
    // v32: whether the helper answers first and makes the generated frames afterwards.
    if (dc->shm.hdr) dc->shm.hdr->genLater.store(!repaint && sc.deferGen ? 1u : 0u);
    Stage(g_stPresent, "waiting for the helper's answer");
    // The game's present lets go of the layer lock for the wait (only touched here: shared memory, and
    // the proxy and model buffers the present thread never reads), so the thread's frames keep their steps.
    std::unique_lock<std::mutex>* gl = !repaint && dc->presentThread.joinable() ? dc->gameLock : nullptr;
    const bool released = gl && gl->owns_lock();
    if (released) gl->unlock();
    const bool answered = ShmProcessFrame(dc->shm, sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                                          sc.comp->ModelBytes(), sc.comp->ProxyPixels(), sc.comp->ModelPixels(),
                                          sc.comp->ProxyActive(), answerViaFd, sc.comp->HdrProxyActive());
    if (released) gl->lock();
    if (!answered && !repaint && sc.deferGen && dc->shm.hdr)
        dc->shm.hdr->layerGenUsed.store(dc->shm.hdr->seq_req.load());  // nothing of this request is read
    if (!answered) {
        // Fail-open. Leg 1 already put the image back in PRESENT_SRC_KHR, so the original frame is
        // what gets presented and nothing else is owed.
        return false;
    }
    sc.comp->MarkModelFrame();
    const double tHelper = time ? NowMs() : 0.0;
    // Did the answer bring a frame to show before this one? genReq names the request it belongs to.
    // v32: with deferGen the helper makes them after the answer, and the present thread picks them up.
    if (!repaint && dc->shm.hdr && sc.deferGen) {
        sc.genLaterReq = dc->shm.hdr->seq_req.load();
    } else if (!repaint && dc->shm.hdr) {
        ShmHeader* hdr = dc->shm.hdr;
        const uint32_t gr = hdr->genReq.load();
        if (gr != 0 && gr == hdr->seq_req.load()) {
            const uint32_t where = hdr->genWhere.load();
            const uint32_t count = std::max(1u, std::min(hdr->genCount.load(), kMaxGenFrames));
            sc.genCount = 0;
            if (where == 1 && hdr->layerGenSeq.load() != 0) {
                // The stack in the imported image; a stale one (other row count) shows nothing.
                if (sc.comp->GeneratedRows() == count && sc.comp->UseImportedGenerated(0)) {
                    sc.genReady = true;
                    sc.genCount = count;
                }
            } else if (where == 2 && hdr->layerGenShm.load()) {
                const uint32_t gw = hdr->genW.load(), gh = hdr->genH.load();
                const size_t bytes = size_t(gw) * gh * 4 * count;
                if (gw && gh && ShmMapGen(dc->shm, bytes)) {
                    sc.genReady = true;
                    sc.genCount = count;
                    sc.genPx = dc->shm.genPixels;
                    sc.genW = gw;
                    sc.genH = gh;
                }
            }
            sc.genWhere = sc.genReady ? where : 0;
        }
    }

    // ---- leg 2: the answer, composed back ----
    if (!NoteVk(dc, dc->vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer")) return false;
    dlssnr::GpuMark(cb, "sync leg 2: start");
    if (!sc.comp->RecordCompose(cb, swapchainImage, fs)) {
        dc->vkEndCommandBuffer(cb);
        return false;
    }
    RecordBadge(dc, sc, cb, swapchainImage);
    // No wait. The present that follows runs on this same queue behind these commands, so the image
    // is composed before it is shown without the CPU ever parking here; the fence is collected at
    // the top of the next frame, where the reused surfaces actually need it.
    if (!endAndSubmit(sc.fenceLeg2)) return false;
    sc.leg2Pending = true;
    const double tReturn = NowMs();

    if (dc->shm.hdr) {
        ShmStore64(dc->shm.hdr->layerFramesLo, dc->shm.hdr->layerFramesHi, ++dc->framesComposed);
        dc->shm.hdr->layerWidth.store(sc.width);
        dc->shm.hdr->layerHeight.store(sc.height);
        dc->shm.hdr->layerFormat.store(uint32_t(sc.format));
        dc->shm.hdr->layerCompositionUp.store(1);
        dc->shm.hdr->layerPid.store(dlssnr::plat::ProcessId());
        PublishGameName(dc->shm.hdr);
        dc->shm.hdr->layerMsBits.store(FloatToBits(float(tReturn - t0)));
        dc->shm.hdr->layerMeasuredWhiteBits.store(FloatToBits(sc.comp->MeasuredWhitePoint()));
        dc->shm.hdr->layerHeartbeat.fetch_add(1);
    }

    if (time) {
        static int frameNo = 0;
        if (++frameNo % TimeInterval() == 0) {
            Log("[time] encode=%.2f helper=%.2f resolve=%.2f total=%.2f ms (model %ux%u)",
                tCapture - t0, tHelper - tCapture, tReturn - tHelper, tReturn - t0,
                sc.comp->ModelWidth(), sc.comp->ModelHeight());
        }
    }
    return true;
}

// The pipelined present (ported from DLSS5VKLayer-Plus, reworked onto this layer).
//
// One command buffer, one submit, and no waiting on the helper. Order: grab this frame, encode it,
// compose the answer that arrived for an earlier frame onto it -- moved by the measured motion --
// then, when the helper is free, send this frame's encode and put it aside as the proxy that answer
// will be matched with. The send is published to the helper on a later frame, once the GPU has
// actually written it; that is checked by polling, never by waiting.
//
// Everything the synchronous path set up this frame -- transport, Prepare, the dma-buf decision,
// the capture request -- has already run by the time this is called.
static bool ProcessPresentPipelined(DeviceChain* dc, SwapchainState& sc, VkQueue queue,
                                    VkImage swapchainImage, uint32_t waitCount,
                                    const VkSemaphore* waitSemaphores, bool* waitsConsumed,
                                    dlssnr::FrameSettings& fs, double t0) {
    VkDevice d = dc->self;
    ShmMap& shm = dc->shm;
    const bool time = TimeEnabled();

    // A request that has been out far too long is written off, as the synchronous path would.
    ShmCheckPending(shm);
    if (shm.dead) return false;

    // The next slot, and its previous submission, three frames old and in practice long finished.
    const uint32_t slot = sc.ringSlot;
    sc.ringSlot = (slot + 1) % SwapchainState::kRing;
    if (sc.ringSubmitted[slot]) {
        Stage(g_stPresent, "waiting for a pipelined ring fence");
        if (!NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.ringFence[slot], VK_TRUE, UINT64_MAX),
                    "vkWaitForFences(ring)"))
            return false;
        dc->vkResetFences(d, 1, &sc.ringFence[slot]);
        sc.ringSubmitted[slot] = false;
    }
    VkCommandBuffer cb = sc.ring[slot];

    shm.frames++;
    // The cadence gate is on the *request*: an evenly spaced send gives evenly spaced answers.
    const uint32_t cadence = ShmPublishStride(shm);
    const bool atCadence = cadence < 2 || (shm.frames % cadence) == 0;

    bool haveAnswer = false;
    if (ShmAnswerReady(shm)) {
        haveAnswer = ShmCollect(shm, sc.comp->ModelPixels(), sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                                sc.comp->ModelBytes(), sc.comp->AnswerViaFd());
        // The proxy that answer was computed from becomes the matched one, before anything reads
        // the pair. No proxy in flight means nothing to match it with, and an unmatched answer is not
        // an edit of anything.
        if (haveAnswer && !sc.comp->AdoptSentProxy()) haveAnswer = false;
        if (haveAnswer) sc.comp->MarkModelFrame();
    }
    // Free to send only when the helper has finished with the last request and the last send has
    // been handed over: recording another before then would overwrite what it is about to read.
    const bool mayPublish = atCadence && ShmInputFree(shm) && !shm.dead &&
                            sc.pendingSlot >= SwapchainState::kRing;
    const bool willCompose = sc.comp->HasSentProxy();

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!NoteVk(dc, dc->vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer")) return false;
    dlssnr::GpuMark(cb, "pipelined: start");

    // Grabbed and encoded every frame: the encode makes the keep, and the keep is the frame the
    // composition works on. Only the send is gated.
    if (!sc.comp->RecordGrab(cb, swapchainImage, fs) || !sc.comp->RecordEncode(cb, fs)) {
        dc->vkEndCommandBuffer(cb);
        return false;
    }
    sc.comp->SetAnswerAge(float(shm.lastAge));
    if (willCompose && !sc.comp->RecordComposePipelined(cb, swapchainImage, fs, haveAnswer)) {
        dc->vkEndCommandBuffer(cb);
        return false;
    }
    if (willCompose) RecordBadge(dc, sc, cb, swapchainImage);
    bool sending = false;
    if (mayPublish) {
        if (!sc.comp->RecordSend(cb, fs) || !sc.comp->RecordKeepSent(cb)) {
            dc->vkEndCommandBuffer(cb);
            return false;
        }
        sending = true;
    }
    dlssnr::GpuMark(cb, "pipelined: end");
    if (!NoteVk(dc, dc->vkEndCommandBuffer(cb), "vkEndCommandBuffer")) return false;

    // The game's present semaphores are waited on here, by the only submit this frame makes.
    if (sc.waitStages.size() < waitCount) sc.waitStages.resize(waitCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waitCount ? waitSemaphores : nullptr;
    si.pWaitDstStageMask = waitCount ? sc.waitStages.data() : nullptr;
    if (!NoteVk(dc, dc->vkQueueSubmit(queue, 1, &si, sc.ringFence[slot]), "vkQueueSubmit")) return false;
    if (waitsConsumed && waitCount != 0) *waitsConsumed = true;
    sc.ringSubmitted[slot] = true;
    sc.ringSerial[slot] = ++sc.serial;
    sc.comp->ConsumeMeter();

    // A capture reads back what the copy produced, so it is the one thing here that waits. Debug
    // path, taken only on the frames someone asked to see.
    if (sc.comp->CaptureRecorded()) {
        if (NoteVk(dc, dc->vkWaitForFences(d, 1, &sc.ringFence[slot], VK_TRUE, UINT64_MAX), "vkWaitForFences")) {
            dc->vkResetFences(d, 1, &sc.ringFence[slot]);
            sc.ringSubmitted[slot] = false;
        }
        sc.comp->WriteCapturedFrame();
    }

    // A send recorded on an earlier frame, published once its GPU work -- and everything submitted
    // before it -- has landed.
    if (sc.pendingSlot < SwapchainState::kRing && SerialLanded(dc, sc, sc.pendingSerial)) {
        ShmPublish(shm, sc.pendingW, sc.pendingH, sc.pendingBytes, sc.comp->ProxyPixels(),
                   sc.pendingProxyInRegion, sc.pendingAnswerFd, sc.pendingHdr);
        sc.pendingSlot = SwapchainState::kRing;
    }
    if (sending) {
        shm.recordMs = NowMs();
        sc.pendingSlot = slot;
        sc.pendingSerial = sc.ringSerial[slot];
        sc.pendingW = sc.comp->ModelWidth();
        sc.pendingH = sc.comp->ModelHeight();
        sc.pendingBytes = sc.comp->ModelBytes();
        sc.pendingProxyInRegion = sc.comp->ProxyActive();
        sc.pendingAnswerFd = sc.comp->AnswerViaFd();
        sc.pendingHdr = sc.comp->HdrProxyActive();
    }

    if (shm.hdr && willCompose) {
        ShmStore64(shm.hdr->layerFramesLo, shm.hdr->layerFramesHi, ++dc->framesComposed);
        shm.hdr->layerWidth.store(sc.width);
        shm.hdr->layerHeight.store(sc.height);
        shm.hdr->layerFormat.store(uint32_t(sc.format));
        shm.hdr->layerCompositionUp.store(1);
        shm.hdr->layerPid.store(dlssnr::plat::ProcessId());
        PublishGameName(shm.hdr);
        shm.hdr->layerMsBits.store(FloatToBits(float(NowMs() - t0)));
        shm.hdr->layerMeasuredWhiteBits.store(FloatToBits(sc.comp->MeasuredWhitePoint()));
        shm.hdr->layerHeartbeat.fetch_add(1);
    } else if (shm.hdr) {
        // Attached and running, with no answer to compose yet: still a layer that is there.
        shm.hdr->layerPid.store(dlssnr::plat::ProcessId());
        PublishGameName(shm.hdr);
        shm.hdr->layerHeartbeat.fetch_add(1);
    }

    if (time) {
        static int frameNo = 0;
        if (++frameNo % TimeInterval() == 0) {
            Log("[time] alongside=%.2f ms (model %ux%u, answer %s, age %u frames)", NowMs() - t0,
                sc.comp->ModelWidth(), sc.comp->ModelHeight(),
                haveAnswer ? "new this frame" : "carried from an earlier one", shm.lastAge);
        }
    }
    return willCompose;
}

// Show the generated frame: an image of our own from the swapchain, the frame copied in, presented
// now; the caller then holds the real frame back by half the gap between the application's presents.
// Returns when the real frame should go out, 0 for "now" (nothing was shown, or no gap is known).
// A test switch for the frame generation freeze (Doom Eternal, Windows), read once: DLSSNR_GEN_TEST, else
// the first character of %LOCALAPPDATA%\dlssnr\gentest.txt (or the runtime dir on Linux) -- a file, so no
// restart of Steam is needed to change it.
//   0  normal
//   1  the spare image shows a copy of the real frame instead of the generated one (the helper's image is
//      not read): tells presenting the extra image apart from reading the helper's image
//   2  no extra present at all; the helper still generates and the layer still imports
//   3  the generated frame, read without the queue-family ownership transfer to and from the helper
static int GenTestMode() {
    static const int mode = [] {
        const char* v = getenv("DLSSNR_GEN_TEST");
        if (v && *v) return atoi(v);
#ifdef _WIN32
        const std::string path = ShmRuntimeDir() + "\\gentest.txt";
#else
        const std::string path = ShmRuntimeDir() + "/gentest.txt";
#endif
        if (FILE* f = fopen(path.c_str(), "rb")) {
            const int c = fgetc(f);
            fclose(f);
            if (c >= '0' && c <= '9') return c - '0';
        }
        return 0;
    }();
    return mode;
}

// One generated frame on screen: `slot` of the sc.genCount this real frame brought (0 = nearest the
// previous real frame). Returns when the next frame -- the next generated one, or the real one after the
// last -- should go out: `parts` (genCount + 1) even steps of the application's own gap. *shown says
// whether this one was presented.
static double PresentGenerated(DeviceChain* dc, SwapchainState& sc, VkQueue queue, VkSwapchainKHR swapchain,
                               VkImage realImage, uint32_t slot, uint32_t parts, bool* shown) {
    *shown = false;
    sc.genReady = false;
    const int test = GenTestMode();
    {
        static std::atomic<bool> said{false};
        if (test && !said.exchange(true))
            Log("[mfg] TEST MODE %d: %s", test,
                test == 1   ? "the spare image shows a copy of the real frame, the helper's image is not read"
                : test == 2 ? "no extra present; the helper still generates"
                            : "the generated frame, read without the ownership transfer");
    }
    if (test == 2) return 0.0;
    sc.comp->SetGenNoOwnership(test == 3);
    if (sc.genOff || !sc.comp || sc.genCount == 0 || slot >= sc.genCount || !sc.comp->CanShowGenerated())
        return 0.0;
    VkDevice d = dc->self;
    if (!sc.genCb) {
        VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ai.commandPool = sc.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (dc->vkAllocateCommandBuffers(d, &ai, &sc.genCb) != VK_SUCCESS || !SetLoaderData(dc, sc.genCb) ||
            dc->vkCreateFence(d, &fci, nullptr, &sc.genFence) != VK_SUCCESS ||
            !dc->table.vkCreateSemaphore || dc->table.vkCreateSemaphore(d, &sci, nullptr, &sc.genAcquire) != VK_SUCCESS) {
            Log("[mfg] could not make the objects to present generated frames; off for this swapchain");
            sc.genOff = true;
            return 0.0;
        }
    }

#ifdef _WIN32
    // Without the extra image this is a deadlock on Windows, not a skipped frame: the acquire below
    // can take the image the application's own next acquire is waiting for, and the driver frees one
    // only when the next frame is presented -- which that application never gets to. Seen in Doom
    // Eternal: the first generated frame went out and the game froze. Linux drivers release images
    // differently and keep the old behaviour.
    if (!sc.extraImage) {
        Log("[mfg] frame generation needs a spare swapchain image, and this swapchain was made without one "
            "(the layer was asleep or frame generation was off when the game started). Restart the game with "
            "frame generation on, or switch its window mode or resolution once.");
        if (dc->shm.hdr) dc->shm.hdr->layerGenSkipped.store(1);
        sc.genOff = true;
        return 0.0;
    }
#endif
    // The previous generated frame's command buffer, before it is recorded again. Long finished by now:
    // the real frame's capture behind it on the same queue was waited for before the helper ran.
    double tStep = NowMs();
    const auto lap = [&tStep](int k) {
        const double n = NowMs();
        g_frameT[k] += n - tStep;
        tStep = n;
    };
    if (sc.genPending) {
        Stage(g_stPresent, "generated frame: waiting for the previous copy");
        if (dc->vkWaitForFences(d, 1, &sc.genFence, VK_TRUE, 200ull * 1000ull * 1000ull) != VK_SUCCESS) {
            Log("[mfg] the previous generated frame's copy did not finish; off for this swapchain");
            sc.genOff = true;
            return 0.0;
        }
        dc->vkResetFences(d, 1, &sc.genFence);
        sc.genPending = false;
    }
    lap(kTGenWait);
    // This slot's frame, now that the previous copy (which read the same staging buffer) is done.
    {
        bool prepared = false;
        if (sc.genWhere == 1) prepared = sc.comp->UseImportedGenerated(slot);
        else if (sc.genWhere == 2 && sc.genPrepared == slot + 1) prepared = sc.comp->HasGenerated();
        else if (sc.genWhere == 2 && sc.genPx)
            prepared = sc.comp->UploadGenerated(sc.genPx + size_t(slot) * sc.genW * sc.genH * 4, sc.genW, sc.genH,
                                                slot, std::max(1u, sc.genCount));
        sc.genPrepared = 0;
        if (!prepared) return 0.0;
    }
    // Never waits: with the extra image there is one free, and without one the frame is skipped.
    uint32_t index = 0;
    // The application's own acquire may be waiting right now (on another thread) for the image this
    // would take. Leave it to the application: the generated frame is skipped.
    Stage(g_stPresent, "generated frame: acquire");
    std::unique_lock<std::mutex> acqLk(dc->acquireLock, std::try_to_lock);
    const VkResult acq = acqLk.owns_lock()
        ? dc->vkAcquireNextImageKHR(d, swapchain, 0, sc.genAcquire, VK_NULL_HANDLE, &index)
        : VK_NOT_READY;
    if (acqLk.owns_lock()) acqLk.unlock();
    lap(kTGenAcquire);
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
        ++sc.genMissed;
        if (dc->shm.hdr) dc->shm.hdr->layerGenSkipped.store(uint32_t(sc.genMissed));
        if (sc.genMissed <= 3 || sc.genMissed % 600 == 0)
            Log("[mfg] no free swapchain image for a generated frame (%d, %llu missed%s)", (int)acq,
                (unsigned long long)sc.genMissed, sc.extraImage ? "" : "; the swapchain was made before frame "
                "generation was switched on -- restart the program for the extra image");
        return 0.0;
    }
    if (index >= sc.images.size()) {
        // Cannot happen; the image still has to go back, and presenting it is how.
        VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &sc.genAcquire;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &index;
        dc->vkQueuePresentKHR(queue, &pi);
        sc.genOff = true;
        return 0.0;
    }

    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dc->vkBeginCommandBuffer(sc.genCb, &bi);
    if (test == 1) {
        // The real frame, composed and queued in front of this on the same queue, copied as it is.
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b[2]{};
        for (auto& x : b) {
            x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            x.subresourceRange = range;
        }
        b[0].image = realImage;
        b[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b[0].oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b[1].image = sc.images[index];
        b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dc->table.vkCmdPipelineBarrier(sc.genCb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, 0, nullptr, 0, nullptr, 2, b);
        VkImageCopy c{};
        c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c.extent = { sc.width, sc.height, 1 };
        dc->table.vkCmdCopyImage(sc.genCb, realImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc.images[index],
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        b[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b[1].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        dc->table.vkCmdPipelineBarrier(sc.genCb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                       0, 0, nullptr, 0, nullptr, 2, b);
    } else {
        sc.comp->RecordGenerated(sc.genCb, sc.images[index]);
    }
    // The same overlays the real frame carries, or they blink at the real frame rate: the "active"
    // badge while it shows, and an in-game key's label while it fades.
    // Frame warp: the generated frame's picture lies between the two real ones, at its share of the way.
    if (sc.warpGenCurMs > 0.0 && sc.warpGenPrevMs > 0.0 && sc.warpGenCurMs > sc.warpGenPrevMs) {
        const double share = double(slot + 1) / double(std::max<uint32_t>(parts, slot + 2));
        RecordWarp(dc, sc, sc.genCb, sc.images[index],
                   sc.warpGenPrevMs + share * (sc.warpGenCurMs - sc.warpGenPrevMs));
    }
    RecordBadge(dc, sc, sc.genCb, sc.images[index]);
    {
        const float fade = ToggleFade(NowMs());
        auto& label = sc.labels[uint32_t(g_labelKind)];
        if (fade > 0.0f && label && !sc.labelsOff) {
            label->SetHdrMode(OverlayHdrMode(sc));
            label->Record(sc.genCb, sc.images[index], fade);
        }
    }
    RecordOsd(dc, sc, sc.genCb, sc.images[index], /*repaint=*/false);
    dc->vkEndCommandBuffer(sc.genCb);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &sc.genAcquire;
    si.pWaitDstStageMask = &stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &sc.genCb;
    Stage(g_stPresent, "generated frame: submit");
    if (!NoteVk(dc, dc->vkQueueSubmit(queue, 1, &si, sc.genFence), "vkQueueSubmit(generated)")) {
        sc.genOff = true;
        return 0.0;
    }
    // Not waited for here: the present behind it on the same queue shows it only once it is done, and the
    // helper writes the next one only after the next frame's capture -- also behind it on this queue --
    // has been waited for. Waiting here held the game's thread until the GPU had finished the whole
    // frame, which halved its frame rate.
    sc.genPending = true;
    lap(kTGenSubmit);
    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &index;
    Stage(g_stPresent, "generated frame: driver present");
    const VkResult pr = dc->vkQueuePresentKHR(queue, &pi);
    Stage(g_stPresent, "generated frame: presented");
    lap(kTGenPresent);
    ++g_frameTN;
    const double shownAt = NowMs();
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) return 0.0;
    *shown = true;
    ++sc.genShown;
    if (dc->shm.hdr) dc->shm.hdr->layerGenFrames.fetch_add(1);
    if (sc.genShown == 1) {
        Log("[mfg] stage 2: first generated frame on screen (swapchain %ux%u, %zu images)", sc.width, sc.height,
            sc.images.size());
        Log("[mfg] the game's pacing-related device extensions: %s", g_appPacingExts.c_str());
    }
    if (sc.genShown % 600 == 0) {
        Log("[mfg] %llu generated frames shown, %llu skipped; the application presents every %.2f ms",
            (unsigned long long)sc.genShown, (unsigned long long)sc.genMissed, sc.intervalMs);
        if (g_frameTN) {
            const double n = double(g_frameTN);
            Log("[mfg] per frame, ms: compose+helper %.2f | generated: previous copy %.2f, acquire %.2f, "
                "record+submit %.2f, present %.2f | hold %.2f | real present %.2f",
                g_frameT[kTCompose] / n, g_frameT[kTGenWait] / n, g_frameT[kTGenAcquire] / n,
                g_frameT[kTGenSubmit] / n, g_frameT[kTGenPresent] / n, g_frameT[kTHold] / n,
                g_frameT[kTRealPresent] / n);
            for (double& t : g_frameT) t = 0.0;
            g_frameTN = 0;
        }
    }

    // Half the application's own gap, so the two land evenly. DLSSNR_MFG_PACE scales it (1.0 = half
    // the gap; 0 presents the real frame at once), or a file pace.txt beside the shared memory holding
    // the number. Not for a gap too long to be animation.
    // pace.txt with 0 sends the two back to back, 1 holds the real frame half a frame.
    static const double pace = [] {
        const char* v = getenv("DLSSNR_MFG_PACE");
        if (v && *v) return atof(v);
#ifdef _WIN32
        const std::string path = ShmRuntimeDir() + "\\pace.txt";
#else
        const std::string path = ShmRuntimeDir() + "/pace.txt";
#endif
        // Windows: off by default. The hold blocks the game's own thread; in Doom Eternal (vsync) it took
        // FG from 98-101 FPS down to 69-74.
#ifdef _WIN32
        const double fallback = 0.0;
#else
        const double fallback = 1.0;
#endif
        if (FILE* f = fopen(path.c_str(), "rb")) {
            char buf[32] = {};
            const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            if (n) return atof(buf);
        }
        return fallback;
    }();
    {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) Log("[mfg] pacing hold: %.2f of half the frame interval%s", pace,
                                      pace <= 0.0 ? " (off: generated and real frames go out back to back)" : "");
    }
    if (sc.intervalMs < 4.0 || sc.intervalMs > 50.0 || pace <= 0.0) return 0.0;
    // 2x: half the gap, as before; 4x: a quarter, and so on.
    return shownAt + sc.intervalMs * pace / double(parts < 2 ? 2 : parts);
}

// ---- frame generation's present thread -------------------------------------------------------------

// On by default on Linux; DLSSNR_ASYNC_PRESENT=0 keeps the generated frames and the hold on the game's own
// thread (as before 0.5.9). Windows keeps that path: its frame generation has its own constraints.
static bool AsyncPresentEnabled() {
#ifdef _WIN32
    return false;
#else
    static const bool on = [] {
        const char* v = getenv("DLSSNR_ASYNC_PRESENT");
        return !(v && v[0] == '0');
    }();
    return on;
#endif
}

static void SleepUntilMs(double t) {
    double left = t - NowMs();
    if (left > 40.0) left = 40.0;  // a stale target never parks the thread for long
    if (left > 1.5) std::this_thread::sleep_for(std::chrono::microseconds(int64_t((left - 1.0) * 1000.0)));
    while (NowMs() < t && t - NowMs() < 40.0) CpuYield();
}

// The extension structures a game's present may carry, read through their own layouts (each is sType,
// pNext, swapchainCount, then a pointer to one value per swapchain): VK_KHR_present_id / present_id2,
// VK_EXT/KHR_swapchain_maintenance1's present fence and present mode. Incremental present's regions are
// a hint and are dropped (the whole image is presented). Anything else: false, and the present stays on
// the game's thread, where its chain goes to the driver untouched.
struct PresentChainEntry {
    VkStructureType sType;
    const void* pNext;
    uint32_t swapchainCount;
    const void* values;
};
static bool CopyPresentChain(const VkPresentInfoKHR* pi, DeviceChain::PresentJob& job) {
    for (auto* n = static_cast<const VkBaseInStructure*>(pi->pNext); n; n = n->pNext) {
        const int t = int(n->sType);
        const auto* e = reinterpret_cast<const PresentChainEntry*>(n);
        switch (t) {
        case 1000294000:  // VkPresentIdKHR
        case 1000479001:  // VkPresentId2KHR
            if (e->swapchainCount != 1) return false;
            job.hasId = e->values != nullptr;
            job.idType = n->sType;
            job.presentId = e->values ? *static_cast<const uint64_t*>(e->values) : 0;
            break;
        case 1000275001:  // VkSwapchainPresentFenceInfoEXT/KHR
            if (e->swapchainCount != 1 || !e->values) return false;
            job.hasFence = true;
            job.fenceType = n->sType;
            job.fence = *static_cast<const VkFence*>(e->values);
            break;
        case 1000275003:  // VkSwapchainPresentModeInfoEXT/KHR
            if (e->swapchainCount != 1 || !e->values) return false;
            job.hasMode = true;
            job.mode = *static_cast<const VkPresentModeKHR*>(e->values);
            break;
        case 1000084000:  // VkPresentRegionsKHR: dropped
            break;
        default: {
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 3)
                Log("[mfg] the game's present carries structure %d, which the present thread cannot copy; "
                    "generated frames stay on the game's thread", t);
            return false;
        }
        }
    }
    return true;
}

// Waits until the present thread has taken the queued job (all = false: the game's present, which may
// queue the next one while the thread still shows this one), or has finished everything (all = true: a
// present on the old path, whose real frame must come after the thread's, and the swapchain and device
// going away). Returns how long it waited.
static double WaitPresentJob(DeviceChain* dc, bool all) {
    std::unique_lock<std::mutex> jl(dc->jobMutex);
    if (!dc->jobQueued && (!all || !dc->jobRunning)) return 0.0;
    const double t0 = NowMs();
    Stage(g_stPresent, all ? "waiting for the present thread to finish" : "waiting for the present thread");
    dc->jobCv.wait(jl, [dc, all] { return !dc->jobQueued && (!all || !dc->jobRunning); });
    return NowMs() - t0;
}

// Where the helper put request `req`'s generated frames (the imported image or the shared-memory region),
// into sc for PresentGenerated. Under dc->lock. False: none for that request.
static bool PickUpGenerated(DeviceChain* dc, SwapchainState& sc, uint32_t req) {
    ShmHeader* hdr = dc->shm.hdr;
    sc.genReady = false;
    sc.genCount = 0;
    sc.genWhere = 0;
    if (!hdr || !sc.comp) return false;
    const uint32_t gr = hdr->genReq.load();
    if (gr == 0 || gr != req) return false;
    const uint32_t where = hdr->genWhere.load();
    const uint32_t count = std::max(1u, std::min(hdr->genCount.load(), kMaxGenFrames));
    if (where == 1 && hdr->layerGenSeq.load() != 0) {
        // The stack in the imported image; a stale one (other row count) shows nothing.
        if (sc.comp->GeneratedRows() == count && sc.comp->UseImportedGenerated(0)) {
            sc.genReady = true;
            sc.genCount = count;
        }
    } else if (where == 2 && hdr->layerGenShm.load()) {
        const uint32_t gw = hdr->genW.load(), gh = hdr->genH.load();
        const size_t bytes = size_t(gw) * gh * 4 * count;
        if (gw && gh && ShmMapGen(dc->shm, bytes)) {
            sc.genReady = true;
            sc.genCount = count;
            sc.genPx = dc->shm.genPixels;
            sc.genW = gw;
            sc.genH = gh;
        }
    }
    sc.genWhere = sc.genReady ? where : 0;
    return sc.genReady;
}

static void PresentThreadMain(DeviceChain* dc) {
    for (;;) {
        DeviceChain::PresentJob job;
        {
            std::unique_lock<std::mutex> jl(dc->jobMutex);
            dc->jobCv.wait(jl, [dc] { return dc->jobQueued || !dc->presentRun; });
            if (!dc->jobQueued) return;  // stopped, nothing queued
            job = dc->job;
            dc->jobQueued = false;
            dc->jobRunning = true;
        }
        dc->jobCv.notify_all();  // the game's present may queue the next job now
        SwapchainState& sc = *job.sc;
        ShmHeader* hdr = dc->shm.hdr;
        // v32: the helper makes the generated frames after the answer. Wait for them here, on this thread:
        // the game is already on its next frame.
        bool have = false;
        if (job.genReq && hdr) {
            Stage(g_stPresent, "present thread: waiting for the generated frames");
            const double until = NowMs() + 100.0;
            while (int32_t(hdr->genResp.load(std::memory_order_acquire) - job.genReq) < 0 && NowMs() < until)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            std::atomic_thread_fence(std::memory_order_acquire);
            std::lock_guard<std::mutex> lk(dc->lock);
            have = hdr->genResp.load() == job.genReq && PickUpGenerated(dc, sc, job.genReq);
            job.total = have ? sc.genCount : 0;
            static int missed = 0;
            if (hdr->genResp.load() != job.genReq && missed++ < 5)
                Log("[mfg] the generated frames for request %u did not come in 100 ms; the real frame goes out "
                    "alone", job.genReq);
        }
        // The generated frames, each at its step; then the real one. The steps are counted from the first
        // frame, not from when the one before went out, so a late frame does not push the rest (and the
        // real one) back.
        double next = 0.0, first = 0.0, step = 0.0;
        {
            std::lock_guard<std::mutex> lk(dc->lock);
            sc.genPrepared = 0;  // nothing left from a set that ended early
            sc.warpGenPrevMs = job.warpPrevMs;
            sc.warpGenCurMs = job.warpCurMs;
        }
        for (uint32_t k = 0; k < job.total; ++k) {
            if (k > 0 && next > 0.0) SleepUntilMs(next);
            bool shown = false;
            double after;
            {
                std::lock_guard<std::mutex> lk(dc->lock);
                after = PresentGenerated(dc, sc, job.queue, job.swapchain, job.real, k, job.total + 1, &shown);
                // The next one into the staging buffer now, while this one waits its turn.
                if (shown && k + 1 < job.total && sc.genWhere == 2 && sc.genPx && sc.comp &&
                    sc.comp->UploadGenerated(sc.genPx + size_t(k + 1) * sc.genW * sc.genH * 4, sc.genW, sc.genH,
                                             k + 1, job.total))
                    sc.genPrepared = k + 2;
            }
            if (!shown) {
                next = 0.0;
                break;
            }
            if (k == 0) {
                first = after;                      // when the second frame is due
                step = std::max(0.0, after - NowMs());
            }
            next = after > 0.0 ? first + double(k) * step : 0.0;
        }
        // Done with this request's generated frames once the last copy out of them has run (the
        // shared-memory route copied them all into the staging buffer already): the helper may write the
        // next ones.
        if (job.genReq && hdr) {
            VkFence fence = VK_NULL_HANDLE;
            {
                std::lock_guard<std::mutex> lk(dc->lock);
                if (sc.genPending && sc.genWhere == 1) fence = sc.genFence;
            }
            if (fence) dc->vkWaitForFences(dc->self, 1, &fence, VK_TRUE, 50ull * 1000ull * 1000ull);
            hdr->layerGenUsed.store(job.genReq);
        }
        {
            // The OSD on the real frame, now, after the generated frames that came before it.
            std::lock_guard<std::mutex> lk(dc->lock);
            VkPresentInfoKHR opi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            opi.swapchainCount = 1;
            opi.pSwapchains = &job.swapchain;
            opi.pImageIndices = &job.imageIndex;
            bool noWaits = true;
            DrawToggleLabel(dc, job.queue, &opi, &noWaits, 2, job.warpCurMs);
        }
        const double holdFrom = NowMs();
        if (next > 0.0) SleepUntilMs(next);
        VkResult r;
        {
            std::lock_guard<std::mutex> lk(dc->lock);
            // The game's present again, with what it carried.
            const void* chain = nullptr;
            PresentChainEntry id{job.idType, nullptr, 1, &job.presentId};
            PresentChainEntry fence{job.fenceType, nullptr, 1, &job.fence};
            PresentChainEntry mode{VkStructureType(1000275003), nullptr, 1, &job.mode};
            if (job.hasMode) { mode.pNext = chain; chain = &mode; }
            if (job.hasFence) { fence.pNext = chain; chain = &fence; }
            if (job.hasId) { id.pNext = chain; chain = &id; }
            VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            pi.pNext = chain;
            pi.swapchainCount = 1;
            pi.pSwapchains = &job.swapchain;
            pi.pImageIndices = &job.imageIndex;
            Stage(g_stPresent, "present thread: the real frame");
            r = dc->vkQueuePresentKHR(job.queue, &pi);
            Stage(g_stPresent, nullptr);
            // This present went out later than the game made it. By then the game may have replaced the
            // swapchain (chiaki-ng does at the start of a stream), and the driver refuses it as out of date
            // -- without ever signalling the present fence it carried. The game waits for every such fence
            // before it lets go of the swapchain, and hung there on leaving the stream. So a refused
            // present's fence is signalled here, by an empty submit on the same queue.
            if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && job.hasFence && job.fence &&
                dc->vkGetFenceStatus(dc->self, job.fence) == VK_NOT_READY) {
                const VkResult fr = dc->vkQueueSubmit(job.queue, 0, nullptr, job.fence);
                static std::atomic<int> said{0};
                if (said.fetch_add(1) < 5)
                    Log("[mfg] the game's present went out late and was refused (%d); its present fence is "
                        "signalled by the layer instead: %d", int(r), int(fr));
            }
            const double held = next > 0.0 ? std::max(0.0, NowMs() - holdFrom) : 0.0;
            dc->holdEmaMs = dc->holdEmaMs * 0.9 + held * 0.1;
            if (dc->shm.hdr && LayerEnabled() && Awake())
                dc->shm.hdr->layerHoldMsBits.store(FloatToBits(float(dc->holdEmaMs)));
        }
        {
            std::lock_guard<std::mutex> jl(dc->jobMutex);
            if (r != VK_SUCCESS) dc->asyncResult = r;
            dc->jobRunning = false;
        }
        dc->presentsInFlight.fetch_sub(1, std::memory_order_relaxed);
        dc->jobCv.notify_all();
    }
}

static void StopPresentThread(DeviceChain* dc) {
    if (!dc->presentThread.joinable()) return;
    {
        std::lock_guard<std::mutex> jl(dc->jobMutex);
        dc->presentRun = false;
    }
    dc->jobCv.notify_all();
    dc->presentThread.join();  // a queued job is finished first
}

// Every thread of this process: its name, state, where the kernel has it waiting and the system call it
// is in (from /proc/self/task), for a program whose presents stopped with nothing of the layer running.
static void DumpThreads() {
#ifndef _WIN32
    Log("[watchdog] the program's threads (name, state, waiting in, system call):");
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    auto readSmall = [](const std::string& path) {
        std::string out;
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) return out;
        char buf[256];
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        buf[n] = 0;
        out = buf;
        while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
        return out;
    };
    int count = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string base = std::string("/proc/self/task/") + e->d_name + "/";
        const std::string comm = readSmall(base + "comm");
        const std::string stat = readSmall(base + "stat");
        // The state is the field after the ")" that ends the name.
        char state = '?';
        const size_t rp = stat.rfind(')');
        if (rp != std::string::npos && rp + 2 < stat.size()) state = stat[rp + 2];
        std::string sys = readSmall(base + "syscall");
        if (sys.find(' ') != std::string::npos) sys.resize(sys.find(' '));
        const std::string wchan = readSmall(base + "wchan");
        Log("[watchdog]   %s %s: %c, %s, syscall %s", e->d_name, comm.c_str(), state,
            wchan.empty() || wchan == "0" ? "-" : wchan.c_str(), sys.empty() ? "?" : sys.c_str());
        if (++count >= 128) break;
    }
    closedir(d);
#endif
}

// Where the program's fences and semaphores come from: the last operation that signals each one (a submit,
// with what it waited on, or an acquire), and the last that waited on a semaphore. Kept so that a program
// waiting forever on a fence can be told what that fence's submit is still waiting for.
static std::mutex g_trackMu;
static std::unordered_map<uint64_t, std::string> g_fenceFrom, g_semSignal, g_semWaited;
static std::atomic<uint64_t> g_trackN{0};
static std::atomic<uint64_t> g_waitingOn{0};  // the fence (or semaphore) the program's stuck wait is on
static std::atomic<bool> g_waitingSem{false};
static inline uint64_t H(const void* p) { return uint64_t(uintptr_t(p)); }
static bool IsStreamApp();
// Only where it is needed (streaming apps, or DLSSNR_TRACK=1): a string and a map entry per submit.
static bool TrackOn() {
    static const int env = [] {
        const char* v = getenv("DLSSNR_TRACK");
        return v && *v ? (*v == '1' ? 1 : 0) : -1;
    }();
    return env == 1 || (env == -1 && IsStreamApp());
}
template <typename T> static inline uint64_t H(T h) { return (uint64_t)h; }

static std::string SemState(uint64_t sem) {
    // Caller holds g_trackMu.
    auto a = g_semSignal.find(sem);
    auto b = g_semWaited.find(sem);
    char buf[64];
    snprintf(buf, sizeof(buf), "%#llx", (unsigned long long)sem);
    return std::string(buf) + " [signalled by " + (a != g_semSignal.end() ? a->second : std::string("nothing seen")) +
           "; last waited by " + (b != g_semWaited.end() ? b->second : std::string("nothing seen")) + "]";
}

// One submit: its waits and signals, recorded (call before the driver submit).
static void TrackSubmit(VkQueue queue, uint32_t nWait, const VkSemaphore* waits, const uint64_t* waitVals,
                        uint32_t nSig, const VkSemaphore* sigs, const uint64_t* sigVals, VkFence fence,
                        const char* kind) {
    if (!TrackOn()) return;
    const uint64_t n = g_trackN.fetch_add(1) + 1;
    char head[96];
    snprintf(head, sizeof(head), "%s #%llu on queue %p", kind, (unsigned long long)n, (void*)queue);
    std::lock_guard<std::mutex> lk(g_trackMu);
    std::string desc = head;
    desc += ", waiting for {";
    for (uint32_t i = 0; i < nWait; ++i) {
        char v[40] = "";
        if (waitVals && waitVals[i]) snprintf(v, sizeof(v), " value %llu", (unsigned long long)waitVals[i]);
        desc += (i ? "; " : "") + SemState(H(waits[i])) + v;
        g_semWaited[H(waits[i])] = head;
    }
    desc += "}";
    for (uint32_t i = 0; i < nSig; ++i) {
        char v[40] = "";
        if (sigVals && sigVals[i]) snprintf(v, sizeof(v), " (value %llu)", (unsigned long long)sigVals[i]);
        g_semSignal[H(sigs[i])] = std::string(head) + v;
    }
    if (fence) g_fenceFrom[H(fence)] = desc;
}

static void TrackAcquire(VkSwapchainKHR sc, VkSemaphore sem, VkFence fence, uint32_t index, VkResult r) {
    if (!TrackOn()) return;
    const bool ok = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    if (!ok && !fence) return;  // nothing signalled, nothing to remember
    const uint64_t n = g_trackN.fetch_add(1) + 1;
    char buf[160];
    if (ok)
        snprintf(buf, sizeof(buf), "acquire #%llu of image %u from swapchain %p", (unsigned long long)n, index,
                 (void*)sc);
    else
        snprintf(buf, sizeof(buf), "acquire #%llu from swapchain %p that FAILED (%d): fence and semaphore NOT "
                 "signalled", (unsigned long long)n, (void*)sc, int(r));
    std::lock_guard<std::mutex> lk(g_trackMu);
    if (sem) g_semSignal[H(sem)] = buf;
    if (fence) g_fenceFrom[H(fence)] = buf;
}

static void TrackPresent(VkQueue queue, const VkPresentInfoKHR* pi) {
    if (!pi || !TrackOn()) return;
    const uint64_t n = g_trackN.fetch_add(1) + 1;
    char buf[96];
    snprintf(buf, sizeof(buf), "present #%llu on queue %p", (unsigned long long)n, (void*)queue);
    std::lock_guard<std::mutex> lk(g_trackMu);
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) g_semWaited[H(pi->pWaitSemaphores[i])] = buf;
    // VK_EXT/KHR_swapchain_maintenance1: a fence per swapchain, signalled by the driver after the present.
    for (auto* e = static_cast<const VkBaseInStructure*>(pi->pNext); e; e = e->pNext) {
        if (int(e->sType) != 1000275001) continue;
        const auto* f = reinterpret_cast<const PresentChainEntry*>(e);
        const VkFence* fences = static_cast<const VkFence*>(f->values);
        for (uint32_t i = 0; fences && i < f->swapchainCount && i < pi->swapchainCount; ++i) {
            if (!fences[i]) continue;
            char d[192];
            snprintf(d, sizeof(d), "%s: the present fence of image %u of swapchain %p (%u wait semaphores)", buf,
                     pi->pImageIndices[i], (void*)pi->pSwapchains[i], pi->waitSemaphoreCount);
            g_fenceFrom[H(fences[i])] = d;
        }
    }
}

// The result of a tracked submit or present, when it failed: its fence will never be signalled.
static void TrackFailed(VkFence fence, const char* what, VkResult r) {
    if (!fence || !TrackOn()) return;
    std::lock_guard<std::mutex> lk(g_trackMu);
    auto it = g_fenceFrom.find(H(fence));
    char b[96];
    snprintf(b, sizeof(b), " -- which FAILED (%s gave %d)", what, int(r));
    if (it != g_fenceFrom.end()) it->second += b;
}

static void TrackReset(uint32_t n, const VkFence* fences) {
    if (!TrackOn() || !fences) return;
    std::lock_guard<std::mutex> lk(g_trackMu);
    for (uint32_t i = 0; i < n; ++i) {
        auto& d = g_fenceFrom[H(fences[i])];
        if (d.rfind("RESET by the program", 0) == 0) continue;
        d = "RESET by the program and not submitted again since (last before that: " +
            (d.empty() ? std::string("nothing seen") : d) + ")";
    }
}

static void DumpWaitOrigin() {
    const uint64_t h = g_waitingOn.load();
    if (!h) return;
    std::lock_guard<std::mutex> lk(g_trackMu);
    if (g_waitingSem.load()) {
        Log("[watchdog] the program waits on semaphore %s", SemState(h).c_str());
        return;
    }
    auto it = g_fenceFrom.find(h);
    Log("[watchdog] the program waits on fence %#llx, from %s", (unsigned long long)h,
        it != g_fenceFrom.end() ? it->second.c_str() : "nothing the layer saw");
}

// The program waits on its own fence for seconds: is the GPU queue stuck behind something of the layer's?
// A generated frame's copy waits on its swapchain image's acquire semaphore, and a window the compositor
// no longer shows may never give that image back -- then everything queued after it, the program's work
// included, waits too. This says whether the layer's own fences are done.
static void DumpLayerFences() {
    Log("[watchdog] the layer's own GPU work (a fence not signalled = still queued or running):");
    std::lock_guard<std::mutex> gl(g_stateMutex);
    for (auto& kv : g_devices) {
        DeviceChain* dc = kv.second;
        std::unique_lock<std::mutex> lk(dc->lock, std::try_to_lock);
        if (!lk.owns_lock()) {
            Log("[watchdog]   device %p: the layer lock is held (by %s)", (void*)kv.first,
                g_stPresent.what.load() ? g_stPresent.what.load() : "?");
            continue;
        }
        if (!dc->vkGetFenceStatus) continue;
        for (auto& s : dc->swapchains) {
            const SwapchainState& sc = s.second;
            int ringDone = 0, ringNot = 0;
            for (uint32_t i = 0; i < SwapchainState::kRing; ++i)
                if (sc.ringFence[i]) (dc->vkGetFenceStatus(kv.first, sc.ringFence[i]) == VK_SUCCESS ? ringDone : ringNot)++;
            const VkResult g = sc.genFence ? dc->vkGetFenceStatus(kv.first, sc.genFence) : VK_SUCCESS;
            Log("[watchdog]   swapchain %p %ux%u, %zu images: generated frame copy %s (fence %d), frame ring "
                "%d done / %d not signalled, %llu generated shown",
                (void*)s.first, sc.width, sc.height, sc.images.size(),
                sc.genPending ? (g == VK_SUCCESS ? "submitted, done" : "submitted, NOT DONE") : "none pending", int(g),
                ringDone, ringNot, (unsigned long long)sc.genShown);
        }
    }
}

static void StartWatchdog() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* v = getenv("DLSSNR_WATCHDOG");
        if (v && v[0] == '0') return;
        std::thread([] {
            StageMark* marks[] = { &g_stPresent, &g_stAcquire, &g_stSubmit, &g_stWait };
            constexpr int kMarks = 4;
            double reported[kMarks] = { 0.0, 0.0, 0.0, 0.0 };
            bool threadsDumped = false, fencesDumped = false;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                const double now = NowMs();
                bool any = false;
                for (int i = 0; i < kMarks; ++i) {
                    const char* w = marks[i]->what.load(std::memory_order_relaxed);
                    const double since = marks[i]->since.load(std::memory_order_relaxed);
                    if (!w || now - since < 2000.0) {
                        reported[i] = 0.0;
                        if (marks[i] == &g_stWait && !w) fencesDumped = false;
                        continue;
                    }
                    if (reported[i] != 0.0 && now - reported[i] < 5000.0) continue;
                    reported[i] = now;
                    any = true;
                    if (marks[i] == &g_stWait && !fencesDumped && now - since > 3000.0) {
                        fencesDumped = true;
                        DumpWaitOrigin();
                        DumpLayerFences();
                    }
                    Log("[watchdog] %s stuck for %.0f ms: %s", marks[i]->kind, now - since, w);
                }
                // The presents stopped, with nothing of the layer's stuck: say what the application still
                // does. Only while awake and after it has presented at least once.
                static double gapReported = 0.0;
                const double lastP = g_lastPresentAt.load(std::memory_order_relaxed);
                if (Awake() && lastP > 0.0 && now - lastP > 2000.0) {
                    if (gapReported == 0.0 || now - gapReported > 5000.0) {
                        gapReported = now;
                        Log("[watchdog] no present for %.0f ms; since the last one the game made %llu acquires "
                            "(last result %d) and %llu submits; a present is %s",
                            now - lastP,
                            (unsigned long long)(g_nAcquire.load() - g_acqAtPresent.load()), g_lastAcquire.load(),
                            (unsigned long long)(g_nSubmit.load() - g_subAtPresent.load()),
                            g_stPresent.what.load() ? g_stPresent.what.load() : "not in the layer");
                        any = true;
                    }
                    // Ten seconds without a present: once, what each of the program's threads waits on.
                    // When none of it is in the layer, this is the only way to see where it hangs.
                    if (!threadsDumped && now - lastP > 10000.0) {
                        threadsDumped = true;
                        DumpThreads();
                    }
                } else {
                    gapReported = 0.0;
                    threadsDumped = false;
                }
                if (any) {
                    for (int i = 0; i < kMarks; ++i) {
                        const char* w = marks[i]->what.load(std::memory_order_relaxed);
                        Log("[watchdog]   %s: %s", marks[i]->kind, w ? w : "(not in the layer)");
                    }
                }
            }
        }).detach();
    });
}

static VkResult PresentInner(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (g_devices.size() == 1) dc = g_devices.begin()->second;
        else {
            for (auto& kv : g_devices) {
                std::lock_guard<std::mutex> dl(kv.second->lock);
                if (kv.second->queueFamilies.count(queue)) { dc = kv.second; break; }
            }
        }
    }
    if (!dc || !dc->vkQueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;
    StartWatchdog();
    Stage(g_stPresent, "entered the present hook");
    g_nPresent.fetch_add(1, std::memory_order_relaxed);
    g_lastPresentAt.store(NowMs(), std::memory_order_relaxed);
    g_acqAtPresent.store(g_nAcquire.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_subAtPresent.store(g_nSubmit.load(std::memory_order_relaxed), std::memory_order_relaxed);
    const double enterMs = NowMs();
    const double prevMs = dc->lastPresentMs.exchange(enterMs, std::memory_order_relaxed);
    // A frozen picture, found: a present more than a second after the one before, and a present that
    // itself took more than half a second (this hook and the driver's present together).
    if (prevMs > 0.0 && enterMs - prevMs > 1000.0 && Awake())
        Log("[present] %.0f ms since the previous present", enterMs - prevMs);
    dc->presentsInFlight.fetch_add(1, std::memory_order_relaxed);
    struct SlowPresent {
        double start;
        DeviceChain* dc;
        ~SlowPresent() {
            Stage(g_stPresent, nullptr);
            dc->presentsInFlight.fetch_sub(1, std::memory_order_relaxed);
            const double took = NowMs() - start;
            if (took > 500.0 && Awake()) Log("[present] this present took %.0f ms", took);
        }
    } slowPresent{enterMs, dc};

    // Frame generation's present thread. This present may leave its generated frames and its real frame
    // to it (mayDefer): then it only waits for the thread to have taken the job before -- the thread may
    // still be showing that one while the game goes on. Otherwise its real frame comes after everything
    // the thread has, so it waits for all of it. Left out of the measured frame interval, like the old hold.
    DeviceChain::PresentJob asyncJob;
    bool asyncQueued = false;
    bool labelAtPresent = false;  // the labels, the OSD and frame warp go on just before the real present
    const bool mayDefer = AsyncPresentEnabled() && pPresentInfo->swapchainCount == 1 && LayerEnabled() &&
                          !dc->inert && FrameGenWanted(dc) && CopyPresentChain(pPresentInfo, asyncJob);
    VkResult asyncPrev = VK_SUCCESS;
    if (dc->presentThread.joinable()) {
        dc->lastExtraMs += WaitPresentJob(dc, !mayDefer);
        std::lock_guard<std::mutex> jl(dc->jobMutex);
        asyncPrev = dc->asyncResult;
        dc->asyncResult = VK_SUCCESS;
    }

    // Whether this call's wait semaphores have already been consumed by a submit of ours. They are
    // handed to the first swapchain we actually process; every path after that presents with none,
    // because a semaphore signalled once may only be waited on once. Presenting with them a second
    // time is a wait that never completes -- which is what a second layer in the chain, Steam's
    // overlay among them, turns from a latent bug into a hang.
    bool waitsConsumed = false;
    // When the real frame goes out, after a generated one; 0 for now.
    double holdUntilMs = 0.0;
    // 3x-6x: the generated frames still to show after the first, between it and the real frame.
    struct {
        SwapchainState* sc = nullptr;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkImage real = VK_NULL_HANDLE;
        uint32_t next = 0, total = 0;
    } more;
    double extraFromMs = 0.0;  // when this present's generated frame started, for lastExtraMs

    // Held from here to the present at the end, alongside Hook_QueueSubmit{,2}. Vulkan requires
    // external synchronization for every operation on a queue; the repaint uses the application's
    // queue, so its acquire/submit/present must not overlap Dolphin's GPU submission thread.
    std::unique_lock<std::mutex> lk;
    if (!dc->inert && LayerEnabled()) {
        Stage(g_stPresent, "waiting for the layer lock");
        lk = std::unique_lock<std::mutex>(dc->lock);
        Stage(g_stPresent, "in the layer (lock held)");
        // Asleep (auto-inject, not yet woken): the frame goes straight through, after a look for the
        // inject key and the window's button. A program just put back to sleep takes the labelled
        // pass-through below until its ASLEEP label has faded.
        if (!Awake()) {
            InjectPollAsleep(dc);
            if (!Awake() && NowMs() >= g_asleepLabelUntilMs) {
                lk.unlock();
                Stage(g_stPresent, "driver present (asleep)");
                return dc->vkQueuePresentKHR(queue, pPresentInfo);
            }
        }
        if (Awake()) {
            PollHotkeys(dc);
            PollCompareMouse(dc, pPresentInfo);
        }
        if (!Awake() || !ShmNeuralEnabled(dc->shm)) {
            // Nothing is composed, but the frames still count for the OSD.
            for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
                auto sit = dc->swapchains.find(pPresentInfo->pSwapchains[i]);
                if (sit == dc->swapchains.end() || sit->second.passThrough) continue;
                SwapchainState& sc = sit->second;
                // A swapchain made while neural rendering is off (the game makes a new one when frame
                // generation is switched on, or at a resolution change) is set up here too: the OSD, the
                // labels and frame warp draw on it with the command pool this makes, and without it they
                // stayed off on that swapchain until neural rendering was switched on.
                if (Awake() && !sc.ready && !dc->shm.dead && pPresentInfo->pImageIndices[i] < sc.images.size() &&
                    ClaimPrimary(dc->self, pPresentInfo->pSwapchains[i], sc.width, sc.height)) {
                    uint32_t family = 0;
                    auto qit = dc->queueFamilies.find(queue);
                    if (qit != dc->queueFamilies.end()) family = qit->second;
                    sc.queue = queue;
                    if (CreateResources(dc, sc, family)) {
                        sc.ready = true;
                    } else {
                        Log("[layer] staging resources failed for swapchain %p (%ux%u, family %u); passing it through",
                            (void*)pPresentInfo->pSwapchains[i], sc.width, sc.height, family);
                        sc.passThrough = true;
                        ReleasePrimary(dc->self, pPresentInfo->pSwapchains[i]);
                        continue;
                    }
                }
                CountPresent(dc, sc);
            }
            // The toggle key's "OFF" label may still be fading out, and the OSD may be shown.
            DrawToggleLabel(dc, queue, pPresentInfo, &waitsConsumed, 0, 0.0);
            if (!waitsConsumed) return dc->vkQueuePresentKHR(queue, pPresentInfo);
            VkPresentInfoKHR pi = *pPresentInfo;
            pi.waitSemaphoreCount = 0;
            pi.pWaitSemaphores = nullptr;
            return dc->vkQueuePresentKHR(queue, &pi);
        }
        uint32_t family = 0;
        auto qit = dc->queueFamilies.find(queue);
        if (qit != dc->queueFamilies.end()) family = qit->second;
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
            auto sit = dc->swapchains.find(pPresentInfo->pSwapchains[i]);
            if (sit == dc->swapchains.end()) continue;
            SwapchainState& sc = sit->second;
            if (sc.passThrough || pPresentInfo->pImageIndices[i] >= sc.images.size()) continue;
            // One swapchain drives the channel; the rest present raw. See ClaimPrimary.
            if (!ClaimPrimary(dc->self, pPresentInfo->pSwapchains[i], sc.width, sc.height)) {
                static std::atomic<uint32_t> n{0};
                const uint32_t k = n.fetch_add(1);
                if (k < 3) Log("[layer] present: swapchain %p is not primary", (void*)pPresentInfo->pSwapchains[i]);
                continue;
            }
            sc.queue = queue;
            if (!sc.ready && !dc->shm.dead) {
                if (!CreateResources(dc, sc, family)) {
                    Log("[layer] staging resources failed for swapchain %p (%ux%u, family %u); "
                        "passing this swapchain through",
                        (void*)pPresentInfo->pSwapchains[i], sc.width, sc.height, family);
                    sc.passThrough = true;
                    // This swapchain claimed the primary role and just gave it up. Without the
                    // release the claim would sit on a swapchain that never drives the channel,
                    // and no peer of equal or smaller area could take it over.
                    ReleasePrimary(dc->self, pPresentInfo->pSwapchains[i]);
                    continue;
                }
                sc.ready = true;
            }
            if (!sc.ready || dc->shm.dead) {
                ReleasePrimary(dc->self, pPresentInfo->pSwapchains[i]);
                continue;
            }
            const uint32_t waitCount = waitsConsumed ? 0u : pPresentInfo->waitSemaphoreCount;
            bool submittedWaits = false;
            CountPresent(dc, sc);
            LatewarpStamp(dc, sc);  // before the frame goes to the helper
            const double tCompose = NowMs();
            sc.deferGen = mayDefer;
            sc.genLaterReq = 0;
            dc->gameLock = &lk;
            const bool composed = ProcessPresent(dc, sc, queue, sc.images[pPresentInfo->pImageIndices[i]],
                                                 waitCount, pPresentInfo->pWaitSemaphores,
                                                 /*repaint=*/false, &submittedWaits);
            dc->gameLock = nullptr;
            if (FrameGenWanted(dc)) g_frameT[kTCompose] += NowMs() - tCompose;
            waitsConsumed = waitsConsumed || submittedWaits;
            if (composed && sc.deferGen && sc.genLaterReq && waitsConsumed) {
                // Handed to the present thread, with the real frame (see PresentThreadMain).
                asyncJob.queue = queue;
                asyncJob.swapchain = pPresentInfo->pSwapchains[i];
                asyncJob.sc = &sc;
                asyncJob.imageIndex = pPresentInfo->pImageIndices[i];
                asyncJob.real = sc.images[pPresentInfo->pImageIndices[i]];
                asyncJob.total = 0;  // the thread learns it with the frames
                asyncJob.genReq = sc.genLaterReq;
                asyncJob.warpCurMs = sc.warpCurMs;
                asyncJob.warpPrevMs = sc.warpPrevMs;
                asyncQueued = true;
                static std::once_flag said;
                std::call_once(said, [&] {
                    Log("[mfg] generated frames and the real frame go out from the present thread, which waits "
                        "for the helper's frames; the game's present returns at once");
                });
            } else if (sc.genLaterReq && dc->shm.hdr) {
                // Asked for later, then not queued: nobody reads them, the helper may write over them.
                dc->shm.hdr->layerGenUsed.store(sc.genLaterReq);
            } else if (composed && sc.genReady && pPresentInfo->swapchainCount == 1) {
                extraFromMs = NowMs();
                bool shown = false;
                const uint32_t total = sc.genCount;
                sc.warpGenPrevMs = sc.warpPrevMs;
                sc.warpGenCurMs = sc.warpCurMs;
                holdUntilMs = PresentGenerated(dc, sc, queue, pPresentInfo->pSwapchains[i],
                                               sc.images[pPresentInfo->pImageIndices[i]], 0, total + 1, &shown);
                // 3x-6x: the rest go out from the pacing wait below, each after its step.
                if (shown && total > 1) {
                    more.sc = &sc;
                    more.swapchain = pPresentInfo->pSwapchains[i];
                    more.real = sc.images[pPresentInfo->pImageIndices[i]];
                    more.next = 1;
                    more.total = total;
                }
                if (sc.genShown == 1 && !sc.pNextLogged) {
                    // What rides on the game's own present (present ids, Reflex/latency markers): a generated
                    // present carries none of it.
                    sc.pNextLogged = true;
                    std::string types;
                    for (auto* n = static_cast<const VkBaseInStructure*>(pPresentInfo->pNext); n; n = n->pNext)
                        types += (types.empty() ? "" : ", ") + std::to_string(int(n->sType));
                    Log("[mfg] the game's present carries: %s (%u wait semaphores)",
                        types.empty() ? "nothing extra" : types.c_str(), pPresentInfo->waitSemaphoreCount);
                }
            }
            if (!composed) {
                ++dc->framesPassedThrough;
                if (dc->shm.hdr) dc->shm.hdr->layerPassedThrough.store(uint32_t(dc->framesPassedThrough));
            }
            if (VerboseEnabled()) {
                Log("[present] swapchain=%p image=%u seq=%u composed=%d",
                    (void*)pPresentInfo->pSwapchains[i], pPresentInfo->pImageIndices[i],
                    dc->shm.hdr ? dc->shm.hdr->seq_req.load() : 0u, int(composed));
            }
            // On failure before the capture submit, leave the application's waits attached to the
            // original present. Once our first submit accepted them they have been consumed.
        }
        if (TimeEnabled()) {
            static int frameNo = 0;
            if (++frameNo % TimeInterval() == 0) {
                Log("[layer] composed=%llu passed through=%llu",
                    (unsigned long long)dc->framesComposed,
                    (unsigned long long)dc->framesPassedThrough);
            }
        }
        if (asyncQueued) DrawToggleLabel(dc, queue, pPresentInfo, &waitsConsumed, 1);
        else labelAtPresent = true;
    }

    if (asyncQueued) {
        if (!dc->presentThread.joinable()) dc->presentThread = std::thread(PresentThreadMain, dc);
        {
            std::lock_guard<std::mutex> jl(dc->jobMutex);
            dc->job = asyncJob;
            dc->jobQueued = true;
        }
        dc->presentsInFlight.fetch_add(1, std::memory_order_relaxed);  // the repaint keeps away until it is done
        dc->jobCv.notify_all();
        if (lk.owns_lock()) lk.unlock();
        return asyncPrev;
    }

    // A generated frame went out: hold the real one back so the two are evenly spaced. Not under the
    // lock, which the application's other submits take; it is taken again for the present itself.
    {
        // The hold, smoothed for the window: 0 on frames without one, so it fades when frame
        // generation stops.
        const double held = holdUntilMs > 0.0 ? std::max(0.0, holdUntilMs - NowMs()) : 0.0;
        dc->holdEmaMs = dc->holdEmaMs * 0.9 + held * 0.1;
        if (dc->shm.hdr && LayerEnabled() && Awake()) dc->shm.hdr->layerHoldMsBits.store(FloatToBits(float(dc->holdEmaMs)));
    }
    // 3x-6x: each further generated frame at its step, waited for outside the lock (the application's
    // other threads submit meanwhile), presented under it. Without pacing they go out back to back.
    while (more.sc && more.next < more.total) {
        if (holdUntilMs > 0.0) {
            Stage(g_stPresent, "waiting for the next generated frame's turn");
            const bool had = lk.owns_lock();
            if (had) lk.unlock();
            double left = holdUntilMs - NowMs();
            if (left > 25.0) left = 25.0;
            if (left > 1.5) std::this_thread::sleep_for(std::chrono::microseconds(int64_t((left - 1.0) * 1000.0)));
            while (NowMs() < holdUntilMs && NowMs() - holdUntilMs > -25.0) CpuYield();
            if (had) lk.lock();
        }
        bool shown = false;
        holdUntilMs = PresentGenerated(dc, *more.sc, queue, more.swapchain, more.real, more.next, more.total + 1,
                                       &shown);
        ++more.next;
        if (!shown) break;  // no free image, or off: the real frame goes out now
    }
    const double tHold = NowMs();
    if (holdUntilMs > 0.0) {
        Stage(g_stPresent, "holding the real frame for pacing");
        const bool had = lk.owns_lock();
        if (had) lk.unlock();
        double left = holdUntilMs - NowMs();
        if (left > 25.0) left = 25.0;
        if (left > 1.5) std::this_thread::sleep_for(std::chrono::microseconds(int64_t((left - 1.0) * 1000.0)));
        while (NowMs() < holdUntilMs && NowMs() - holdUntilMs > -25.0) CpuYield();
        if (had) lk.lock();
    }

    if (extraFromMs > 0.0) {
        g_frameT[kTHold] += NowMs() - tHold;
        dc->lastExtraMs = NowMs() - extraFromMs;
    }
    // A present that was to go to the thread and did not: after everything the thread still has.
    if (mayDefer && dc->presentThread.joinable()) {
        const bool had = lk.owns_lock();
        if (had) lk.unlock();
        dc->lastExtraMs += WaitPresentJob(dc, true);
        if (had) lk.lock();
    }
    // The labels, the OSD and frame warp on the real frame: last, after any generated frames and the hold,
    // so frame warp takes the newest mouse movement and never goes back behind a generated frame's.
    if (labelAtPresent && lk.owns_lock()) DrawToggleLabel(dc, queue, pPresentInfo, &waitsConsumed, 0, 0.0);
    Stage(g_stPresent, "driver present of the real frame");
    // pNext is carried through untouched: present ids, present timing and the rest belong to the
    // caller and none of them are about semaphores.
    VkPresentInfoKHR pi = *pPresentInfo;
    if (waitsConsumed) {
        pi.waitSemaphoreCount = 0;
        pi.pWaitSemaphores = nullptr;
    }
    const double tReal = NowMs();
    const VkResult realResult = dc->vkQueuePresentKHR(queue, &pi);
    if (extraFromMs > 0.0) g_frameT[kTRealPresent] += NowMs() - tReal;
    // A deferred present that failed (out of date, surface lost) is reported on the next one.
    return realResult == VK_SUCCESS && asyncPrev != VK_SUCCESS ? asyncPrev : realResult;
}

// vkd3d-proton / DXVK swapchains made while the layer slept are left exactly as the game asked (no copy
// usage, no spare image), since giving them those crashed Dune at start. Once the layer is awake, a
// successful present on such a swapchain is answered VK_SUBOPTIMAL_KHR: the translator then makes a new
// Vulkan swapchain on its own (the game does not see it), and that one is set up for neural rendering
// and, with frame generation on, gets its spare image. Only for translators; capped per swapchain.
static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    TrackPresent(queue, pPresentInfo);
    const VkResult res = PresentInner(queue, pPresentInfo);
    if (res < 0 && pPresentInfo && TrackOn()) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 5) Log("[layer] the program's present gave %d", int(res));
    }
    if (res != VK_SUCCESS || !g_anyTranslator.load(std::memory_order_relaxed) || !Awake() || !pPresentInfo)
        return res;
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (g_devices.size() == 1) dc = g_devices.begin()->second;
        else {
            for (auto& kv : g_devices) {
                std::lock_guard<std::mutex> dl(kv.second->lock);
                if (kv.second->queueFamilies.count(queue)) { dc = kv.second; break; }
            }
        }
    }
    if (!dc) return res;
    constexpr uint32_t kMaxAsks = 240;  // about 2-4 s of presents; a translator that ignores it is left alone
    std::lock_guard<std::mutex> lk(dc->lock);
    const bool fgWanted = FrameGenWanted(dc);
    bool ask = false;
    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i) {
        auto it = dc->swapchains.find(pPresentInfo->pSwapchains[i]);
        if (it == dc->swapchains.end()) continue;
        SwapchainState& sc = it->second;
        if (!sc.translator) continue;
        if (!(sc.madeAsleep || (fgWanted && !sc.extraImage))) continue;
        if (sc.recreateAsks >= kMaxAsks) continue;
        if (sc.recreateAsks == 0)
            Log("[layer] vkd3d-proton/DXVK swapchain %ux%u was made %s: asking the game for a new one "
                "(VK_SUBOPTIMAL_KHR)", sc.width, sc.height,
                sc.madeAsleep ? "while the layer slept" : "without the spare image frame generation needs");
        if (++sc.recreateAsks == kMaxAsks)
            Log("[layer] the game kept this swapchain after %u asks; neural rendering waits for a resolution "
                "or window mode change", kMaxAsks);
        ask = true;
    }
    return ask ? VK_SUBOPTIMAL_KHR : res;
}

static DeviceChain* DeviceForQueue(VkQueue queue) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (g_devices.size() == 1) return g_devices.begin()->second;
    for (auto& kv : g_devices) {
        std::lock_guard<std::mutex> dl(kv.second->lock);
        if (kv.second->queueFamilies.count(queue)) return kv.second;
    }
    return nullptr;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueSubmit(VkQueue queue, uint32_t submitCount,
                                                        const VkSubmitInfo* pSubmits, VkFence fence) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueSubmit) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 5) Log("[layer] a submit on queue %p the layer does not know: refused", (void*)queue);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    g_nSubmit.fetch_add(1, std::memory_order_relaxed);
    Stage(g_stSubmit, "waiting for the layer lock");
    std::lock_guard<std::mutex> lk(dc->lock);
    Stage(g_stSubmit, "driver submit");
    for (uint32_t i = 0; i < submitCount; ++i) {
        const VkSubmitInfo& si = pSubmits[i];
        const uint64_t *wv = nullptr, *sv = nullptr;
        for (auto* e = (const VkBaseInStructure*)si.pNext; e; e = e->pNext)
            if (e->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                auto* t = (const VkTimelineSemaphoreSubmitInfo*)e;
                if (t->waitSemaphoreValueCount == si.waitSemaphoreCount) wv = t->pWaitSemaphoreValues;
                if (t->signalSemaphoreValueCount == si.signalSemaphoreCount) sv = t->pSignalSemaphoreValues;
            }
        TrackSubmit(queue, si.waitSemaphoreCount, si.pWaitSemaphores, wv, si.signalSemaphoreCount,
                    si.pSignalSemaphores, sv, i + 1 == submitCount ? fence : VK_NULL_HANDLE, "submit");
    }
    if (!submitCount && fence) TrackSubmit(queue, 0, nullptr, nullptr, 0, nullptr, nullptr, fence, "empty submit");
    const VkResult r = dc->vkQueueSubmit(queue, submitCount, pSubmits, fence);
    if (r != VK_SUCCESS) TrackFailed(fence, "vkQueueSubmit", r);
    Stage(g_stSubmit, nullptr);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueSubmit2(VkQueue queue, uint32_t submitCount,
                                                         const VkSubmitInfo2* pSubmits, VkFence fence) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueSubmit2) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 5) Log("[layer] a submit2 on queue %p the layer does not know: refused", (void*)queue);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    g_nSubmit.fetch_add(1, std::memory_order_relaxed);
    Stage(g_stSubmit, "waiting for the layer lock");
    std::lock_guard<std::mutex> lk(dc->lock);
    Stage(g_stSubmit, "driver submit");
    for (uint32_t i = 0; i < submitCount; ++i) {
        const VkSubmitInfo2& si = pSubmits[i];
        std::vector<VkSemaphore> w(si.waitSemaphoreInfoCount), g(si.signalSemaphoreInfoCount);
        std::vector<uint64_t> wv(w.size()), gv(g.size());
        for (uint32_t k = 0; k < w.size(); ++k) {
            w[k] = si.pWaitSemaphoreInfos[k].semaphore;
            wv[k] = si.pWaitSemaphoreInfos[k].value;
        }
        for (uint32_t k = 0; k < g.size(); ++k) {
            g[k] = si.pSignalSemaphoreInfos[k].semaphore;
            gv[k] = si.pSignalSemaphoreInfos[k].value;
        }
        TrackSubmit(queue, uint32_t(w.size()), w.data(), wv.data(), uint32_t(g.size()), g.data(), gv.data(),
                    i + 1 == submitCount ? fence : VK_NULL_HANDLE, "submit2");
    }
    if (!submitCount && fence) TrackSubmit(queue, 0, nullptr, nullptr, 0, nullptr, nullptr, fence, "empty submit2");
    const VkResult r = dc->vkQueueSubmit2(queue, submitCount, pSubmits, fence);
    if (r != VK_SUCCESS) TrackFailed(fence, "vkQueueSubmit2", r);
    Stage(g_stSubmit, nullptr);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_QueueWaitIdle(VkQueue queue) {
    DeviceChain* dc = DeviceForQueue(queue);
    if (!dc || !dc->vkQueueWaitIdle) return VK_ERROR_INITIALIZATION_FAILED;
    Stage(g_stWait, "vkQueueWaitIdle: waiting for the layer lock");
    std::lock_guard<std::mutex> lk(dc->lock);
    Stage(g_stWait, "vkQueueWaitIdle: the driver waits for the queue to finish");
    const VkResult r = dc->vkQueueWaitIdle(queue);
    Stage(g_stWait, nullptr);
    return r;
}

static DeviceChain* DeviceFor(VkDevice device) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_devices.find(device);
    return it != g_devices.end() ? it->second : nullptr;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_DeviceWaitIdle(VkDevice device) {
    DeviceChain* dc = DeviceFor(device);
    if (!dc || !dc->vkDeviceWaitIdle) return VK_ERROR_INITIALIZATION_FAILED;
    Stage(g_stWait, "vkDeviceWaitIdle: the driver waits for the GPU to finish");
    const VkResult r = dc->vkDeviceWaitIdle(device);
    Stage(g_stWait, nullptr);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_ResetFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences) {
    DeviceChain* dc = DeviceFor(device);
    if (!dc || !dc->vkResetFences) return VK_ERROR_INITIALIZATION_FAILED;
    TrackReset(fenceCount, pFences);
    return dc->vkResetFences(device, fenceCount, pFences);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_WaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences,
                                                          VkBool32 waitAll, uint64_t timeout) {
    DeviceChain* dc = DeviceFor(device);
    if (!dc || !dc->vkWaitForFences) return VK_ERROR_INITIALIZATION_FAILED;
    if (timeout) {
        if (fenceCount && pFences) {
            g_waitingSem.store(false);
            g_waitingOn.store(H(pFences[0]));
        }
        Stage(g_stWait, "vkWaitForFences: the program waits for its own fence");
    }
    const VkResult r = dc->vkWaitForFences(device, fenceCount, pFences, waitAll, timeout);
    if (timeout) Stage(g_stWait, nullptr);
    return r;
}

static VkResult WaitSemaphoresVia(PFN_vkWaitSemaphores fn, VkDevice device, const VkSemaphoreWaitInfo* info,
                                  uint64_t timeout) {
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    if (timeout) {
        if (info && info->semaphoreCount) {
            g_waitingSem.store(true);
            g_waitingOn.store(H(info->pSemaphores[0]));
        }
        Stage(g_stWait, "vkWaitSemaphores: the program waits for its own timeline semaphore");
    }
    const VkResult r = fn(device, info, timeout);
    if (timeout) Stage(g_stWait, nullptr);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL Hook_WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info,
                                                           uint64_t timeout) {
    DeviceChain* dc = DeviceFor(device);
    return WaitSemaphoresVia(dc ? dc->nextWaitSem.load() : nullptr, device, info, timeout);
}
static VKAPI_ATTR VkResult VKAPI_CALL Hook_WaitSemaphoresKHR(VkDevice device, const VkSemaphoreWaitInfo* info,
                                                              uint64_t timeout) {
    DeviceChain* dc = DeviceFor(device);
    return WaitSemaphoresVia(dc ? dc->nextWaitSemKHR.load() : nullptr, device, info, timeout);
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                                uint64_t timeout, VkSemaphore semaphore,
                                                                VkFence fence, uint32_t* pImageIndex) {
    DeviceChain* dc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) dc = it->second;
    }
    if (!dc || !dc->vkAcquireNextImageKHR) return VK_ERROR_INITIALIZATION_FAILED;
    // Not dc->lock: this may block until a present frees an image, and the present takes that lock.
    Stage(g_stAcquire, "waiting for the acquire lock");
    std::lock_guard<std::mutex> lk(dc->acquireLock);
    Stage(g_stAcquire, "driver acquire (the game waits for a free image)");
    VkResult r = dc->vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
    // Frame generation's presents hold images the program would otherwise have free. A program that asks
    // without waiting (chiaki-ng's renderer, timeout 0) then hears "not ready" and stopped presenting for
    // good. The shortage is ours, and the display frees an image within a refresh or two, so the layer
    // waits for it here, up to 100 ms. NOT_READY, and TIMEOUT with no fence or semaphore signalled, leave
    // both untouched, so asking again is allowed.
    if (r == VK_NOT_READY || r == VK_TIMEOUT) {
        // Any swapchain of this device, whatever timeout the program gave: chiaki-ng's first acquire on its
        // stream swapchain comes before that swapchain takes the primary role, and its own timeout already
        // ran out once with frame generation holding the images.
        const bool fg = Awake() && FrameGenWanted(dc);
        static std::atomic<uint32_t> n{0};
        const uint32_t k = n.fetch_add(1);
        if (fg) {
            Stage(g_stAcquire, "driver acquire (waiting for an image frame generation holds)");
            const double t0 = NowMs();
            // In 5 ms steps: each of these took the full 100 ms when asked for in one go (the driver sat out
            // the timeout), a hitch every time. Up to a second in all.
            for (int i = 0; i < 200 && (r == VK_NOT_READY || r == VK_TIMEOUT); ++i)
                r = dc->vkAcquireNextImageKHR(device, swapchain, 5ull * 1000ull * 1000ull, semaphore, fence,
                                              pImageIndex);
            if (k < 5 || (k + 1) % 100 == 0)
                Log("[mfg] the program's acquire (timeout %llu ns) found no free image (%u times); waited %.1f ms: %d",
                    (unsigned long long)timeout, k + 1, NowMs() - t0, int(r));
            if (r == VK_NOT_READY || r == VK_TIMEOUT) {
                // Still none: frame generation off for this swapchain, so it stops taking images, and the
                // program gets one rather than a picture that never moves again.
                {
                    std::lock_guard<std::mutex> dl(dc->lock);
                    auto it = dc->swapchains.find(swapchain);
                    if (it != dc->swapchains.end()) it->second.genOff = true;
                }
                Log("[mfg] NO image for the program after a second: frame generation OFF for swapchain %p so it "
                    "can go on (restart the program to try again)", (void*)swapchain);
                r = dc->vkAcquireNextImageKHR(device, swapchain, 1000ull * 1000ull * 1000ull, semaphore, fence,
                                              pImageIndex);
                Log("[mfg] the program's acquire after that: %d", int(r));
            }
        } else if (k < 5) {
            Log("[layer] the program's acquire gave %d (timeout %llu ns); not waited: awake %d, frame generation %d",
                int(r), (unsigned long long)timeout, int(Awake()), int(FrameGenWanted(dc)));
        }
    }
    Stage(g_stAcquire, nullptr);
    if (pImageIndex) TrackAcquire(swapchain, semaphore, fence, *pImageIndex, r);
    g_nAcquire.fetch_add(1, std::memory_order_relaxed);
    g_lastAcquire.store(int(r), std::memory_order_relaxed);
    return r;
}

// ---------------------------------------------------------------------------
// Surfaces: which window the game presents to (for dragging the compare line, pointer.h)
// ---------------------------------------------------------------------------
// The create-info structures are read through their own layouts rather than the platform headers, so
// the layer needs neither X11 nor xcb headers. Each starts sType, pNext, flags; then:
//   Xlib   Display* dpy, Window window (unsigned long)
//   xcb    xcb_connection_t* connection, xcb_window_t window (uint32_t)
//   Win32  HINSTANCE hinstance, HWND hwnd
struct XlibSurfaceInfo { VkStructureType sType; const void* pNext; VkFlags flags; void* dpy; unsigned long window; };
struct XcbSurfaceInfo { VkStructureType sType; const void* pNext; VkFlags flags; void* connection; uint32_t window; };
struct Win32SurfaceInfo { VkStructureType sType; const void* pNext; VkFlags flags; void* hinstance; void* hwnd; };
typedef VkResult(VKAPI_PTR* PFN_CreateSurface)(VkInstance, const void*, const VkAllocationCallbacks*, VkSurfaceKHR*);

static PFN_CreateSurface NextSurfaceFn(VkInstance instance, const char* name) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_instances.find(instance);
    if (it == g_instances.end() || !it->second.next_gipa) return nullptr;
    return (PFN_CreateSurface) it->second.next_gipa(instance, name);
}

static void NoteSurface(VkSurfaceKHR surface, dlssnr::WindowKind kind, uint64_t handle) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_surfaceWindows[surface] = dlssnr::NativeWindow{kind, handle};
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateXlibSurfaceKHR(VkInstance instance, const void* info,
                                                                const VkAllocationCallbacks* alloc,
                                                                VkSurfaceKHR* surface) {
    PFN_CreateSurface next = NextSurfaceFn(instance, "vkCreateXlibSurfaceKHR");
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult r = next(instance, info, alloc, surface);
    if (r == VK_SUCCESS && info && surface)
        NoteSurface(*surface, dlssnr::WindowKind::X11, static_cast<const XlibSurfaceInfo*>(info)->window);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateXcbSurfaceKHR(VkInstance instance, const void* info,
                                                               const VkAllocationCallbacks* alloc,
                                                               VkSurfaceKHR* surface) {
    PFN_CreateSurface next = NextSurfaceFn(instance, "vkCreateXcbSurfaceKHR");
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult r = next(instance, info, alloc, surface);
    if (r == VK_SUCCESS && info && surface)
        NoteSurface(*surface, dlssnr::WindowKind::X11, static_cast<const XcbSurfaceInfo*>(info)->window);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL Hook_CreateWin32SurfaceKHR(VkInstance instance, const void* info,
                                                                 const VkAllocationCallbacks* alloc,
                                                                 VkSurfaceKHR* surface) {
    PFN_CreateSurface next = NextSurfaceFn(instance, "vkCreateWin32SurfaceKHR");
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult r = next(instance, info, alloc, surface);
    if (r == VK_SUCCESS && info && surface)
        NoteSurface(*surface, dlssnr::WindowKind::Win32,
                    uint64_t(reinterpret_cast<uintptr_t>(static_cast<const Win32SurfaceInfo*>(info)->hwnd)));
    return r;
}

static VKAPI_ATTR void VKAPI_CALL Hook_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                         const VkAllocationCallbacks* alloc) {
    PFN_vkDestroySurfaceKHR next = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_surfaceWindows.erase(surface);
        auto it = g_instances.find(instance);
        if (it != g_instances.end() && it->second.next_gipa)
            next = (PFN_vkDestroySurfaceKHR) it->second.next_gipa(instance, "vkDestroySurfaceKHR");
    }
    if (next) next(instance, surface, alloc);
}

// Only offered when the driver below has the entry point, so the game's own check for the extension
// still sees what it would without the layer.
static PFN_vkVoidFunction LookupSurfaceHook(VkInstance instance, const char* n) {
    PFN_vkVoidFunction mine = nullptr;
    if (!std::strcmp(n, "vkCreateXlibSurfaceKHR")) mine = (PFN_vkVoidFunction) Hook_CreateXlibSurfaceKHR;
    else if (!std::strcmp(n, "vkCreateXcbSurfaceKHR")) mine = (PFN_vkVoidFunction) Hook_CreateXcbSurfaceKHR;
    else if (!std::strcmp(n, "vkCreateWin32SurfaceKHR")) mine = (PFN_vkVoidFunction) Hook_CreateWin32SurfaceKHR;
    else if (!std::strcmp(n, "vkDestroySurfaceKHR")) mine = (PFN_vkVoidFunction) Hook_DestroySurfaceKHR;
    if (!mine || !instance) return nullptr;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_instances.find(instance);
    if (it == g_instances.end() || !it->second.next_gipa || !it->second.next_gipa(instance, n)) return nullptr;
    return mine;
}

// ---------------------------------------------------------------------------
// Loader entry points
// ---------------------------------------------------------------------------
static PFN_vkVoidFunction LookupHook(const char* n) {
    if (!std::strcmp(n, "vkCreateInstance")) return (PFN_vkVoidFunction)Hook_CreateInstance;
    if (!std::strcmp(n, "vkDestroyInstance")) return (PFN_vkVoidFunction)Hook_DestroyInstance;
    if (!std::strcmp(n, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)Hook_EnumeratePhysicalDevices;
    if (!std::strcmp(n, "vkCreateDevice")) return (PFN_vkVoidFunction)Hook_CreateDevice;
    if (!std::strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)Hook_DestroyDevice;
    if (!std::strcmp(n, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue;
    if (!std::strcmp(n, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue2;
    if (!std::strcmp(n, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)Hook_CreateSwapchainKHR;
    if (!std::strcmp(n, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)Hook_DestroySwapchainKHR;
    if (!std::strcmp(n, "vkAcquireNextImageKHR")) return (PFN_vkVoidFunction)Hook_AcquireNextImageKHR;
    if (!std::strcmp(n, "vkQueueSubmit")) return (PFN_vkVoidFunction)Hook_QueueSubmit;
    if (!std::strcmp(n, "vkQueueSubmit2")) return (PFN_vkVoidFunction)Hook_QueueSubmit2;
    if (!std::strcmp(n, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)Hook_QueueWaitIdle;
    if (!std::strcmp(n, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)Hook_DeviceWaitIdle;
    if (!std::strcmp(n, "vkWaitForFences")) return (PFN_vkVoidFunction)Hook_WaitForFences;
    if (!std::strcmp(n, "vkResetFences")) return (PFN_vkVoidFunction)Hook_ResetFences;
    if (!std::strcmp(n, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)Hook_QueuePresentKHR;
    return nullptr;
}

static PFN_vkVoidFunction LookupDeviceHook(const char* n) {
    if (!std::strcmp(n, "vkDestroyDevice")) return (PFN_vkVoidFunction)Hook_DestroyDevice;
    if (!std::strcmp(n, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue;
    if (!std::strcmp(n, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)Hook_GetDeviceQueue2;
    if (!std::strcmp(n, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)Hook_CreateSwapchainKHR;
    if (!std::strcmp(n, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)Hook_DestroySwapchainKHR;
    if (!std::strcmp(n, "vkAcquireNextImageKHR")) return (PFN_vkVoidFunction)Hook_AcquireNextImageKHR;
    if (!std::strcmp(n, "vkQueueSubmit")) return (PFN_vkVoidFunction)Hook_QueueSubmit;
    if (!std::strcmp(n, "vkQueueSubmit2")) return (PFN_vkVoidFunction)Hook_QueueSubmit2;
    if (!std::strcmp(n, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)Hook_QueueWaitIdle;
    if (!std::strcmp(n, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)Hook_DeviceWaitIdle;
    if (!std::strcmp(n, "vkWaitForFences")) return (PFN_vkVoidFunction)Hook_WaitForFences;
    if (!std::strcmp(n, "vkResetFences")) return (PFN_vkVoidFunction)Hook_ResetFences;
    if (!std::strcmp(n, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)Hook_QueuePresentKHR;
    return nullptr;
}

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName);

VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 7) v->loaderLayerInterfaceVersion = 7;
    if (v->loaderLayerInterfaceVersion >= 2) {
        v->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        v->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
        v->pfnGetPhysicalDeviceProcAddr = nullptr;
    }
    // Once per process, not once per negotiate.
    //
    // The loader re-enumerates the implicit layer directory many times during a single instance
    // creation -- 628 times for one 32-bit vkCreateInstance here, and the same for every other
    // manifest in the directory -- and loads this library on each pass. That is the loader's
    // business, but announcing it each time turned one line into 627 in the user's log. Every other
    // layer stays quiet because none of them log from here.
    static std::once_flag announced;
    if (LayerEnabled()) std::call_once(announced, [] {
        const char* mixed = getenv("VKLayer_DLSS5");
        const char* upper = getenv("VKLAYER_DLSS5");
        const char* value = mixed ? mixed : upper;
        // The build time says which build is installed, for comparing a log with the install.
        if (dlssnr::LayerRequested())
            Log("=== %s loaded (VKLayer_DLSS5=%s), built %s %s UTC ===", VK_LAYER_NAME, value ? value : "(unset)",
                __DATE__, __TIME__);
        else
            dlssnr::LogAlways("=== %s loaded asleep (auto-inject), built %s %s UTC: Inject or the inject key wakes it ===",
                              VK_LAYER_NAME, __DATE__, __TIME__);
    });
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pCount,
                                                                  VkLayerProperties* pProperties) {
    if (!pCount) return VK_SUCCESS;
    if (!pProperties) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount < 1) { *pCount = 1; return VK_INCOMPLETE; }
    std::memset(pProperties, 0, sizeof(*pProperties));
    std::strncpy(pProperties->layerName, VK_LAYER_NAME, VK_MAX_EXTENSION_NAME_SIZE - 1);
    std::strncpy(pProperties->description, "DLSS 5 Neural Rendering injection layer",
                 VK_MAX_DESCRIPTION_SIZE - 1);
    pProperties->specVersion = VK_MAKE_VERSION(1, 3, 0);
    pProperties->implementationVersion = 1;
    *pCount = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char*, uint32_t* pCount,
                                                                      VkExtensionProperties*) {
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (!std::strcmp(pName, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (!std::strcmp(pName, "vkNegotiateLoaderLayerInterfaceVersion"))
        return (PFN_vkVoidFunction)vkNegotiateLoaderLayerInterfaceVersion;
    if (!std::strcmp(pName, "vkEnumerateInstanceLayerProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (!std::strcmp(pName, "vkEnumerateInstanceExtensionProperties"))
        return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    if (auto fn = LookupHook(pName)) return fn;
    if (auto fn = LookupSurfaceHook(instance, pName)) return fn;
    if (instance) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_instances.find(instance);
        if (it != g_instances.end() && it->second.next_gipa) return it->second.next_gipa(instance, pName);
    }
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (auto fn = LookupDeviceHook(pName)) return fn;
    // vkWaitSemaphores: only where the driver has it, so a program that checks for it still finds out.
    const bool ws = !std::strcmp(pName, "vkWaitSemaphores"), wsk = !ws && !std::strcmp(pName, "vkWaitSemaphoresKHR");
    if (device && (ws || wsk)) {
        DeviceChain* dc = DeviceFor(device);
        if (!dc || !dc->next_dpa) return nullptr;
        auto next = (PFN_vkWaitSemaphores)dc->next_dpa(device, pName);
        if (!next) return nullptr;
        (ws ? dc->nextWaitSem : dc->nextWaitSemKHR).store(next);
        return ws ? (PFN_vkVoidFunction)Hook_WaitSemaphores : (PFN_vkVoidFunction)Hook_WaitSemaphoresKHR;
    }
    if (device) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_devices.find(device);
        if (it != g_devices.end() && it->second->next_dpa) return it->second->next_dpa(device, pName);
    }
    return nullptr;
}

}  // extern "C"
