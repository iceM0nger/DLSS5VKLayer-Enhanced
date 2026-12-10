// dxgi.dll proxy for DX12 / DX11 games on Windows (stage 1a of the DX hook).
//
// Copied next to a game's .exe, Windows loads it in place of System32's dxgi.dll (dxgi is not a KnownDLL,
// the same way ReShade gets in). Every export goes on to the real dxgi.dll. On the way it wraps the
// factory's swapchain creation, so it sees each swapchain being made and, for D3D12, the command queue it
// presents on, and it hooks the swapchain's Present / Present1 / ResizeBuffers.
//
// Stage 1a only proves the hook: a small green square in the top-left corner of every presented frame,
// and %LOCALAPPDATA%\dlssnr\dx.log (API, size, format, buffers, sync interval, frames per second).
// Neural rendering comes in stage 1b.

#include <windows.h>
#include <dxgi1_6.h>
#include <d3d11_1.h>
#include <d3d12.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

// ── log ──────────────────────────────────────────────────────────────────────────────────────────
std::recursive_mutex g_logLock;  // recursive: the crash logger may fire inside Log()
FILE* g_log = nullptr;

std::wstring LogDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring dir = (n && n < MAX_PATH) ? std::wstring(buf) : std::wstring(L".");
    dir += L"\\dlssnr";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::string ExeName() {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    const char* slash = strrchr(path, '\\');
    return slash ? slash + 1 : path;
}

void Log(const char* fmt, ...) {
    std::lock_guard<std::recursive_mutex> lk(g_logLock);
    if (!g_log) {
        g_log = _wfopen((LogDir() + L"\\dx.log").c_str(), L"a");
        if (!g_log) return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    static const std::string exe = ExeName();
    fprintf(g_log, "%02u:%02u:%02u [dlssnr-dx %lu %s] ", t.wHour, t.wMinute, t.wSecond,
            (unsigned long)GetCurrentProcessId(), exe.c_str());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

// ── the real dxgi.dll ────────────────────────────────────────────────────────────────────────────
HMODULE g_real = nullptr;
bool g_chained = false;  // dxgi.chain.dll was found and loaded

HMODULE Real() {
    static std::once_flag once;
    std::call_once(once, [] {
        // A game folder may already hold a dxgi.dll (ReShade, OptiScaler, a mod). Rename it to
        // dxgi.chain.dll and we load it in place of System32's, so both keep working.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Real), &self);
        wchar_t me[MAX_PATH] = {};
        GetModuleFileNameW(self, me, MAX_PATH);
        std::wstring chain(me);
        size_t slash = chain.find_last_of(L"\\/");
        chain = (slash == std::wstring::npos ? std::wstring() : chain.substr(0, slash + 1)) + L"dxgi.chain.dll";
        if (GetFileAttributesW(chain.c_str()) != INVALID_FILE_ATTRIBUTES) {
            g_real = LoadLibraryW(chain.c_str());
            if (g_real) { g_chained = true; Log("chain-loaded dxgi.chain.dll from the game folder"); return; }
            Log("could not load dxgi.chain.dll (error %lu), using the system dxgi.dll", GetLastError());
        }
        wchar_t sys[MAX_PATH] = {};
        GetSystemDirectoryW(sys, MAX_PATH);
        g_real = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
        if (!g_real) Log("could not load the system dxgi.dll (error %lu)", GetLastError());
    });
    return g_real;
}

template <typename Fn>
Fn RealProc(const char* name) {
    HMODULE m = Real();
    return m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
}

// ── options: %LOCALAPPDATA%\dlssnr\dx.txt, lines "key=value" ─────────────────────────────────────────
bool g_marker = true;  // marker=0 turns the green square off (hook and log only)

void LoadOptions() {
    FILE* f = _wfopen((LogDir() + L"\\dx.txt").c_str(), L"r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        int v = 0;
        if (sscanf(line, " marker = %d", &v) == 1) g_marker = v != 0;
    }
    fclose(f);
}

// ── crash log: a fatal exception is written to dx.log with the module and offset it happened in ────
std::atomic<int> g_crashLogs{0};

std::string ModuleAt(const void* addr, uintptr_t* offset) {
    HMODULE m = nullptr;
    *offset = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCSTR>(addr), &m) || !m)
        return "?";
    char path[MAX_PATH] = {};
    GetModuleFileNameA(m, path, MAX_PATH);
    *offset = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(m);
    const char* slash = strrchr(path, '\\');
    return slash ? slash + 1 : path;
}

LONG CALLBACK CrashLogger(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Only the kinds that end a process; C++ throws, debugger messages and the like are left alone.
    const bool fatal = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                       code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
                       code == EXCEPTION_PRIV_INSTRUCTION || code == 0xC0000409 /* stack buffer overrun */ ||
                       code == 0xC0000374 /* heap corruption */;
    if (!fatal || g_crashLogs.fetch_add(1) >= 8) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t off = 0;
    const std::string mod = ModuleAt(ep->ExceptionRecord->ExceptionAddress, &off);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        Log("EXCEPTION 0x%08lx (access violation, %s address %p) at %s+0x%llx, thread %lu", (unsigned long)code,
            ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "reading" :
            ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "writing" : "executing",
            (void*)ep->ExceptionRecord->ExceptionInformation[1], mod.c_str(), (unsigned long long)off,
            (unsigned long)GetCurrentThreadId());
    else
        Log("EXCEPTION 0x%08lx at %s+0x%llx, thread %lu", (unsigned long)code, mod.c_str(), (unsigned long long)off,
            (unsigned long)GetCurrentThreadId());
    return EXCEPTION_CONTINUE_SEARCH;
}

// ── vtable patching ──────────────────────────────────────────────────────────────────────────────
// The vtables live in dxgi.dll and are shared by every object of the class, so one patch covers every
// swapchain and factory the game makes. Returns the original entry.
void* PatchVtable(void* object, int index, void* hook) {
    void** vtable = *reinterpret_cast<void***>(object);
    if (vtable[index] == hook) return nullptr;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    void* orig = vtable[index];
    vtable[index] = hook;
    VirtualProtect(&vtable[index], sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtable[index], sizeof(void*));
    return orig;
}

// IDXGIFactory2 vtable slots.
constexpr int kFactoryCreateSwapChain = 10, kFactoryCreateForHwnd = 15, kFactoryCreateForCoreWindow = 16,
              kFactoryCreateForComposition = 24;
// IDXGISwapChain / IDXGISwapChain1 vtable slots.
constexpr int kSwapPresent = 8, kSwapResizeBuffers = 13, kSwapPresent1 = 22;

using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                         IDXGISwapChain**);
using PFN_CreateForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                       IDXGISwapChain1**);
using PFN_CreateForCoreWindow = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*,
                                                             const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                                             IDXGISwapChain1**);
using PFN_CreateForComposition = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                              IDXGIOutput*, IDXGISwapChain1**);

PFN_Present g_origPresent = nullptr;
PFN_Present1 g_origPresent1 = nullptr;
PFN_ResizeBuffers g_origResize = nullptr;
PFN_CreateSwapChain g_origCreate = nullptr;
PFN_CreateForHwnd g_origCreateHwnd = nullptr;
PFN_CreateForCoreWindow g_origCreateCore = nullptr;
PFN_CreateForComposition g_origCreateComp = nullptr;

// ── per swapchain ────────────────────────────────────────────────────────────────────────────────
constexpr UINT kRing = 8;  // command allocators in flight for the marker

struct D3D12Marker {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;  // the queue the swapchain presents on (as given at creation)
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12CommandAllocator* alloc[kRing] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    UINT64 fenceValue = 0, slotValue[kRing] = {};
    UINT slot = 0;
    bool broken = false;
};

struct SwapState {
    bool d3d12 = false, d3d11 = false;
    IUnknown* creator = nullptr;  // D3D12: the command queue; D3D11: the device
    D3D12Marker m12;
    // FPS log
    LARGE_INTEGER lastLog{};
    unsigned frames = 0;
    UINT lastSync = 0, lastFlags = 0;
    bool described = false;
    UINT traced = 0;
    bool removedLogged = false;
    LARGE_INTEGER lastStatus{};
    unsigned statusFrames = 0;  // the first presents are logged step by step
};

std::mutex g_swapLock;
std::unordered_map<IDXGISwapChain*, SwapState> g_swaps;
LARGE_INTEGER g_freq{};

const char* FormatName(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM (HDR10 or 10-bit)";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT (scRGB HDR)";
        default: return "other";
    }
}

void Describe(IDXGISwapChain* sc, SwapState& st) {
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d))) return;
    st.described = true;
    Log("swapchain %p: %s, %ux%u, %s (%d), %u buffers, swap effect %d, flags 0x%x, %s", (void*)sc,
        st.d3d12 ? "D3D12" : st.d3d11 ? "D3D11" : "unknown API", d.BufferDesc.Width, d.BufferDesc.Height,
        FormatName(d.BufferDesc.Format), int(d.BufferDesc.Format), d.BufferCount, int(d.SwapEffect), d.Flags,
        d.Windowed ? "windowed" : "fullscreen");
}

SwapState& StateFor(IDXGISwapChain* sc) {
    std::lock_guard<std::mutex> lk(g_swapLock);
    auto it = g_swaps.find(sc);
    if (it != g_swaps.end()) return it->second;
    SwapState& st = g_swaps[sc];
    // A swapchain we did not see being made (made before we were loaded, or through another path).
    ID3D12Device* d12 = nullptr;
    ID3D11Device* d11 = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d12))) && d12) {
        st.d3d12 = true;
        d12->Release();
    } else if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d11))) && d11) {
        st.d3d11 = true;
        d11->Release();
    }
    return st;
}

// ── the marker: a small green square in the top-left corner ───────────────────────────────────────
constexpr LONG kMarkX = 24, kMarkY = 24, kMarkSize = 48;
const float kGreen[4] = {0.46f, 0.73f, 0.0f, 1.0f};  // NVIDIA green

void Mark12(IDXGISwapChain* sc, SwapState& st) {
    D3D12Marker& m = st.m12;
    if (m.broken || !st.creator) return;
    if (!m.device) {
        if (FAILED(st.creator->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&m.queue))) ||
            FAILED(m.queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&m.device)))) {
            Log("D3D12: no command queue for this swapchain; the marker is off");
            m.broken = true;
            return;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        bool ok = SUCCEEDED(m.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                                                           reinterpret_cast<void**>(&m.rtvHeap)));
        for (UINT i = 0; ok && i < kRing; ++i)
            ok = SUCCEEDED(m.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                            __uuidof(ID3D12CommandAllocator),
                                                            reinterpret_cast<void**>(&m.alloc[i])));
        ok = ok && SUCCEEDED(m.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m.alloc[0], nullptr,
                                                         __uuidof(ID3D12GraphicsCommandList),
                                                         reinterpret_cast<void**>(&m.list)));
        if (ok) m.list->Close();
        ok = ok && SUCCEEDED(m.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                                   reinterpret_cast<void**>(&m.fence)));
        m.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_COMMAND_QUEUE_DESC qd = m.queue->GetDesc();
        Log("D3D12: marker %s (queue type %d)", ok ? "ready" : "could not be set up", int(qd.Type));
        if (!ok || qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            m.broken = true;
            return;
        }
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc3)))) return;
    const UINT index = sc3->GetCurrentBackBufferIndex();
    sc3->Release();
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc->GetBuffer(index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb)))) return;

    // The allocator kRing frames back must be done on the GPU before it is reset. Resetting one the GPU
    // still reads crashes the driver (first Dune run: a 100 ms timeout at ~900 presents per second on a
    // loading screen, then an access violation in nvwgf2umx.dll), so wait for real, and give the marker up
    // rather than reset early.
    const UINT s = m.slot;
    if (m.slotValue[s] && m.fence->GetCompletedValue() < m.slotValue[s]) {
        m.fence->SetEventOnCompletion(m.slotValue[s], m.event);
        WaitForSingleObject(m.event, 2000);
        if (m.fence->GetCompletedValue() < m.slotValue[s]) {
            Log("D3D12: the GPU did not finish the marker in 2 s; the marker is off from now on");
            m.broken = true;
            bb->Release();
            return;
        }
    }
    m.slot = (m.slot + 1) % kRing;
    if (FAILED(m.alloc[s]->Reset()) || FAILED(m.list->Reset(m.alloc[s], nullptr))) {
        Log("D3D12: could not reset the marker's command list; the marker is off from now on");
        m.broken = true;
        bb->Release();
        return;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    m.device->CreateRenderTargetView(bb, nullptr, rtv);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    m.list->ResourceBarrier(1, &b);
    const D3D12_RECT r{kMarkX, kMarkY, kMarkX + kMarkSize, kMarkY + kMarkSize};
    m.list->ClearRenderTargetView(rtv, kGreen, 1, &r);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    m.list->ResourceBarrier(1, &b);
    m.list->Close();
    ID3D12CommandList* lists[] = {m.list};
    m.queue->ExecuteCommandLists(1, lists);
    m.queue->Signal(m.fence, ++m.fenceValue);
    m.slotValue[s] = m.fenceValue;
    bb->Release();
}

void Mark11(IDXGISwapChain* sc, SwapState& st) {
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev)))) return;
    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) &&
        SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv))) {
        dev->GetImmediateContext(&ctx);
        if (ctx && SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1)))) {
            const D3D11_RECT r{kMarkX, kMarkY, kMarkX + kMarkSize, kMarkY + kMarkSize};
            ctx1->ClearView(rtv, kGreen, &r, 1);
        }
    }
    if (ctx1) ctx1->Release();
    if (ctx) ctx->Release();
    if (rtv) rtv->Release();
    if (bb) bb->Release();
    dev->Release();
}

// ── status for the GUI: %LOCALAPPDATA%\dlssnr\dx_status.txt, rewritten about once a second ────────
// The GUI's Info tab ("Hooked via") reads it; a file that is old or names a dead process is ignored.
void WriteStatus(IDXGISwapChain* sc, const SwapState& st, double fps) {
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d))) return;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    const unsigned long long unixSec =
        ((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000ULL - 11644473600ULL;
    const std::wstring dir = LogDir();
    const std::wstring tmp = dir + L"\\dx_status.tmp", dst = dir + L"\\dx_status.txt";
    FILE* f = _wfopen(tmp.c_str(), L"w");
    if (!f) return;
    fprintf(f, "pid=%lu\nexe=%s\napi=%s\nwidth=%u\nheight=%u\nformat=%s\nbuffers=%u\nfps=%.1f\nchain=%d\nmarker=%d\ntime=%llu\n",
            (unsigned long)GetCurrentProcessId(), ExeName().c_str(), st.d3d12 ? "D3D12" : st.d3d11 ? "D3D11" : "other",
            d.BufferDesc.Width, d.BufferDesc.Height, FormatName(d.BufferDesc.Format), d.BufferCount, fps,
            g_chained ? 1 : 0, g_marker ? 1 : 0, unixSec);
    fclose(f);
    MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
}

thread_local int t_inPresent = 0;

void OnPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return;
    SwapState& st = StateFor(sc);
    if (!st.described) Describe(sc, st);
    const bool trace = st.traced < 3;
    if (trace) Log("present %u: start (marker %s)", st.traced + 1, g_marker ? "on" : "off by dx.txt");
    if (g_marker) {
        if (st.d3d12) Mark12(sc, st);
        else if (st.d3d11) Mark11(sc, st);
        if (trace) Log("present %u: marker recorded", st.traced + 1);
    }

    ++st.frames;
    ++st.statusFrames;
    st.lastSync = sync;
    st.lastFlags = flags;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!st.lastLog.QuadPart) st.lastLog = now;
    if (!st.lastStatus.QuadPart) st.lastStatus = now;
    const double ds = double(now.QuadPart - st.lastStatus.QuadPart) / double(g_freq.QuadPart);
    if (ds >= 1.0 || st.traced == 0) {
        WriteStatus(sc, st, ds > 0.0 ? st.statusFrames / ds : 0.0);
        st.statusFrames = 0;
        st.lastStatus = now;
    }
    const double dt = double(now.QuadPart - st.lastLog.QuadPart) / double(g_freq.QuadPart);
    if (dt >= 5.0) {
        Log("swapchain %p: %.1f presents per second (sync interval %u, flags 0x%x)", (void*)sc, st.frames / dt,
            st.lastSync, st.lastFlags);
        st.frames = 0;
        st.lastLog = now;
    }
}

void AfterPresent(IDXGISwapChain* sc, HRESULT hr) {
    std::unique_lock<std::mutex> lk(g_swapLock);
    auto it = g_swaps.find(sc);
    if (it == g_swaps.end()) return;
    SwapState& st = it->second;
    if (st.traced < 3) {
        ++st.traced;
        Log("present %u: the game's Present returned 0x%08lx", st.traced, (unsigned long)hr);
    }
    if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && !st.removedLogged) {
        st.removedLogged = true;
        HRESULT why = hr;
        ID3D12Device* d12 = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d12))) && d12) {
            why = d12->GetDeviceRemovedReason();
            d12->Release();
        }
        Log("DEVICE REMOVED: Present 0x%08lx, reason 0x%08lx", (unsigned long)hr, (unsigned long)why);
    }
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    const bool outer = !t_inPresent++;
    if (outer) OnPresent(sc, sync, flags);
    const HRESULT hr = g_origPresent(sc, sync, flags);
    if (outer && !(flags & DXGI_PRESENT_TEST)) AfterPresent(sc, hr);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                       const DXGI_PRESENT_PARAMETERS* params) {
    const bool outer = !t_inPresent++;
    if (outer) OnPresent(sc, sync, flags);
    const HRESULT hr = g_origPresent1(sc, sync, flags, params);
    if (outer && !(flags & DXGI_PRESENT_TEST)) AfterPresent(sc, hr);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                            UINT flags) {
    const HRESULT hr = g_origResize(sc, count, w, h, fmt, flags);
    Log("swapchain %p: resized to %ux%u, %u buffers, format %d -> 0x%08lx", (void*)sc, w, h, count, int(fmt),
        (unsigned long)hr);
    std::lock_guard<std::mutex> lk(g_swapLock);
    auto it = g_swaps.find(sc);
    if (it != g_swaps.end()) it->second.described = false;
    return hr;
}

void HookSwapchain(IDXGISwapChain* sc, IUnknown* creator, const char* how) {
    if (!sc) return;
    {
        std::lock_guard<std::mutex> lk(g_swapLock);
        SwapState& st = g_swaps[sc];
        st = SwapState{};
        ID3D12CommandQueue* q = nullptr;
        ID3D11Device* d11 = nullptr;
        if (creator && SUCCEEDED(creator->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q)))) {
            st.d3d12 = true;
            st.creator = q;  // kept: the queue the swapchain presents on
        } else if (creator &&
                   SUCCEEDED(creator->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d11)))) {
            st.d3d11 = true;
            d11->Release();
        }
        Log("swapchain %p made with %s (%s)", (void*)sc, how, st.d3d12 ? "D3D12" : st.d3d11 ? "D3D11" : "other API");
    }
    static std::once_flag once;
    std::call_once(once, [sc] {
        g_origPresent = reinterpret_cast<PFN_Present>(PatchVtable(sc, kSwapPresent, reinterpret_cast<void*>(&HookPresent)));
        g_origResize = reinterpret_cast<PFN_ResizeBuffers>(
            PatchVtable(sc, kSwapResizeBuffers, reinterpret_cast<void*>(&HookResizeBuffers)));
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1)))) {
            g_origPresent1 =
                reinterpret_cast<PFN_Present1>(PatchVtable(sc1, kSwapPresent1, reinterpret_cast<void*>(&HookPresent1)));
            sc1->Release();
        }
        Log("Present hooked (%s, Present1 %s)", g_origPresent ? "ok" : "FAILED", g_origPresent1 ? "ok" : "not hooked");
    });
}

// ── factory hooks ────────────────────────────────────────────────────────────────────────────────
HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc,
                                              IDXGISwapChain** out) {
    const HRESULT hr = g_origCreate(f, dev, desc, out);
    if (SUCCEEDED(hr) && out) HookSwapchain(*out, dev, "CreateSwapChain");
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd,
                                            const DXGI_SWAP_CHAIN_DESC1* desc,
                                            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* output,
                                            IDXGISwapChain1** out) {
    const HRESULT hr = g_origCreateHwnd(f, dev, hwnd, desc, fs, output, out);
    if (SUCCEEDED(hr) && out) HookSwapchain(*out, dev, "CreateSwapChainForHwnd");
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateForCoreWindow(IDXGIFactory2* f, IUnknown* dev, IUnknown* window,
                                                  const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* output,
                                                  IDXGISwapChain1** out) {
    const HRESULT hr = g_origCreateCore(f, dev, window, desc, output, out);
    if (SUCCEEDED(hr) && out) HookSwapchain(*out, dev, "CreateSwapChainForCoreWindow");
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateForComposition(IDXGIFactory2* f, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                   IDXGIOutput* output, IDXGISwapChain1** out) {
    const HRESULT hr = g_origCreateComp(f, dev, desc, output, out);
    if (SUCCEEDED(hr) && out) HookSwapchain(*out, dev, "CreateSwapChainForComposition");
    return hr;
}

void HookFactory(void* factory) {
    if (!factory) return;
    static std::once_flag once;
    std::call_once(once, [factory] {
        IUnknown* unk = static_cast<IUnknown*>(factory);
        IDXGIFactory2* f2 = nullptr;
        g_origCreate = reinterpret_cast<PFN_CreateSwapChain>(
            PatchVtable(factory, kFactoryCreateSwapChain, reinterpret_cast<void*>(&HookCreateSwapChain)));
        if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2)))) {
            g_origCreateHwnd = reinterpret_cast<PFN_CreateForHwnd>(
                PatchVtable(f2, kFactoryCreateForHwnd, reinterpret_cast<void*>(&HookCreateForHwnd)));
            g_origCreateCore = reinterpret_cast<PFN_CreateForCoreWindow>(
                PatchVtable(f2, kFactoryCreateForCoreWindow, reinterpret_cast<void*>(&HookCreateForCoreWindow)));
            g_origCreateComp = reinterpret_cast<PFN_CreateForComposition>(
                PatchVtable(f2, kFactoryCreateForComposition, reinterpret_cast<void*>(&HookCreateForComposition)));
            f2->Release();
        }
        Log("factory hooked (CreateSwapChain %s, ForHwnd %s)", g_origCreate ? "ok" : "FAILED",
            g_origCreateHwnd ? "ok" : "FAILED");
    });
}

}  // namespace

// ── exports (dxgi.def maps the real names onto these) ───────────────────────────────────────────
extern "C" {

HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** out) {
    auto fn = RealProc<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory");
    if (!fn) return E_FAIL;
    const HRESULT hr = fn(riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}

HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** out) {
    auto fn = RealProc<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory1");
    if (!fn) return E_FAIL;
    const HRESULT hr = fn(riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}

HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
    auto fn = RealProc<HRESULT(WINAPI*)(UINT, REFIID, void**)>("CreateDXGIFactory2");
    if (!fn) return E_FAIL;
    const HRESULT hr = fn(flags, riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}

HRESULT WINAPI Proxy_DXGIGetDebugInterface1(UINT flags, REFIID riid, void** out) {
    auto fn = RealProc<HRESULT(WINAPI*)(UINT, REFIID, void**)>("DXGIGetDebugInterface1");
    return fn ? fn(flags, riid, out) : E_NOINTERFACE;
}

HRESULT WINAPI Proxy_DXGIDeclareAdapterRemovalSupport() {
    auto fn = RealProc<HRESULT(WINAPI*)()>("DXGIDeclareAdapterRemovalSupport");
    return fn ? fn() : S_OK;
}

HRESULT WINAPI Proxy_DXGIDisableVBlankVirtualization() {
    auto fn = RealProc<HRESULT(WINAPI*)()>("DXGIDisableVBlankVirtualization");
    return fn ? fn() : S_OK;
}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        QueryPerformanceFrequency(&g_freq);
        LoadOptions();
        AddVectoredExceptionHandler(0, CrashLogger);
        Log("=== dlssnr dxgi.dll proxy loaded, built %s %s UTC (stage 1a: hook test, green square %s) ===", __DATE__,
            __TIME__, g_marker ? "on" : "off by dx.txt");
    }
    return TRUE;
}
