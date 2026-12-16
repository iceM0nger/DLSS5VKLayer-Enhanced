#pragma once
// The DX bridge's mailbox: how the dxgi.dll proxy in a DX12 game hands its frames to the helper.
//
// The game stays pure D3D. At each Present the proxy copies the back buffer into a texture it shares (an
// NT handle with a name), signals a fence it shares the same way, and waits on the CPU for the helper to
// signal the next value; then it copies the texture back and presents. The helper imports both by name
// into its own Vulkan device (VK_KHR_external_memory_win32 / external_semaphore_win32, D3D12 handle types)
// and does the work there, so every frame-processing step stays one Vulkan copy, the layer's.
//
// The mailbox is a small named file mapping, separate from the main shared memory (whose layout the
// Linux side shares). Both sides open it; the helper owns it. One game at a time.
//
// Fence values per frame: the proxy signals 2k+1 when the frame is in the texture; the helper signals
// 2k+2 when the texture holds the result. Increment 1 (test): the result is the frame with a quarter-size
// copy of itself in the top-left corner.
#ifdef _WIN32
#include <windows.h>
#endif
#include <atomic>
#include <cstdint>

namespace dlssnr::dxbridge {

constexpr uint32_t kMagic = 0x44584252;  // "DXBR"
constexpr uint32_t kVersion = 1;
constexpr wchar_t kBoxName[] = L"Local\\dlssnr-dx-bridge";
constexpr wchar_t kFrameEvent[] = L"Local\\dlssnr-dx-frame";  // auto-reset: the proxy sets it per frame
constexpr uint32_t kNameChars = 96;

// What the bridge does with a frame.
enum Mode : uint32_t {
    kModeTest = 1,  // picture-in-picture: proves sharing, sync and layouts (increment 1)
};

struct Box {
    uint32_t magic;
    uint32_t version;
    // ── the helper's side ──
    std::atomic<uint32_t> bridgePid;     // the helper's process id; 0 when it has stopped
    std::atomic<uint32_t> heartbeat;     // counts up while the bridge runs (about 10 per second idle)
    std::atomic<uint32_t> genAccepted;   // the resource generation it imported
    std::atomic<uint32_t> genFailed;     // the resource generation it could not import (see error)
    std::atomic<uint64_t> doneValue;     // the last value it queued a signal for
    std::atomic<uint32_t> mode;          // Mode
    std::atomic<uint32_t> framesDone;
    char error[160];                     // why genFailed, for the proxy's log
    // ── the proxy's side ──
    std::atomic<uint32_t> gamePid;
    std::atomic<uint32_t> gen;           // bumped when the texture or fence below changes
    uint32_t width, height;
    uint32_t dxgiFormat;                 // DXGI_FORMAT of the shared texture (the back buffer's)
    uint32_t adapterLuidLow;             // the game's adapter, so the helper picks the same GPU
    int32_t adapterLuidHigh;
    wchar_t textureName[kNameChars];
    wchar_t fenceName[kNameChars];
    std::atomic<uint64_t> frameValue;    // the value signalled once the frame is in the texture
    char gameExe[64];
};

constexpr size_t kBoxBytes = 4096;
static_assert(sizeof(Box) <= kBoxBytes, "the mailbox outgrew its mapping");

}  // namespace dlssnr::dxbridge
