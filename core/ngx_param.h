// Own NVSDK_NGX_Parameter implementation with the verified non-standard
// 16-slot vtable layout (no virtual destructor on base).
// Ported from standalone_runner/main.cpp:134-246.
#pragma once
#include "ngx_abi.h"
#include "logging.h"
#include <map>
#include <set>
#include <string>

namespace dlssnr {

struct OwnParam final : NVSDK_NGX_Parameter {
    struct ParamVal {
        int kind = 0;  // 1=u64/int, 2=float, 3=double, 4=ptr
        unsigned long long u = 0;
        float f = 0.0f;
        double d = 0.0;
        void* p = nullptr;
    };
    mutable std::map<std::string, ParamVal> m;

    // Keyed per object (from DLSS5VKLayer-Plus): one set shared by every parameter block reported a
    // key once for the whole process, so a key set after its first miss went on looking missing, and
    // the denoiser's block and frame generation's could not be told apart.
    NVSDK_NGX_Result miss(const char* n) const {
        if (n && logged.insert(n).second)
            Log("[param-miss] params=%p (%zu keys held) queried missing key: '%s'", (const void*)this, m.size(), n);
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    mutable std::set<std::string> logged;

    void NVSDK_CONV Set(const char* n, void* v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 4; x.p = v; x.u = (unsigned long long)v;
    }
    void NVSDK_CONV Set(const char* n, unsigned long long v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 1; x.u = v; x.f = (float)v; x.d = (double)v;
    }
    void NVSDK_CONV Set(const char* n, float v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 2; x.f = v; x.d = (double)v; x.u = (unsigned long long)v;
    }
    void NVSDK_CONV Set(const char* n, double v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 3; x.d = v; x.f = (float)v; x.u = (unsigned long long)v;
    }
    void NVSDK_CONV Set(const char* n, unsigned int v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 1; x.u = (unsigned long long)v; x.f = (float)v; x.d = (double)v;
    }
    void NVSDK_CONV Set(const char* n, int v) override {
        if (!n) return;
        auto& x = m[n]; x = {}; x.kind = 1; x.u = (unsigned long long)(unsigned int)v; x.f = (float)v; x.d = (double)v;
    }

    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, double* v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) return miss(n);
        *v = (it->second.kind == 3) ? it->second.d : (it->second.kind == 2 ? (double)it->second.f : (double)it->second.u);
        if (Verbose()) Log("[param-get:double] '%s' -> %f", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, unsigned long long* v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) return miss(n);
        *v = it->second.u;
        if (Verbose()) Log("[param-get:ull] '%s' -> %llu", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, void** v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) { *v = nullptr; return miss(n); }
        *v = it->second.p ? it->second.p : (void*)(uintptr_t)it->second.u;
        if (Verbose()) Log("[param-get:void*] '%s' -> %p", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    // D3D resources: never used on this Vulkan path, kept so the slots line up.
    void NVSDK_CONV Set(const char* n, NgxD3D12Resource* v) override { Set(n, (void*)v); }
    void NVSDK_CONV Set(const char* n, NgxD3D11Resource* v) override { Set(n, (void*)v); }
    NVSDK_NGX_Result NVSDK_CONV Get(const char*, NgxD3D12Resource** v) const override {
        if (v) *v = nullptr;
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char*, NgxD3D11Resource** v) const override {
        if (v) *v = nullptr;
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, int* v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) return miss(n);
        *v = (int)it->second.u;
        if (Verbose()) Log("[param-get:int] '%s' -> %d", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, unsigned int* v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) return miss(n);
        *v = (unsigned int)it->second.u;
        if (Verbose()) Log("[param-get:uint] '%s' -> %u", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result NVSDK_CONV Get(const char* n, float* v) const override {
        if (!n || !v) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto it = m.find(n); if (it == m.end()) return miss(n);
        *v = (it->second.kind == 2) ? it->second.f : (it->second.kind == 3 ? (float)it->second.d : (float)it->second.u);
        if (Verbose()) Log("[param-get:float] '%s' -> %f", n, *v);
        return NVSDK_NGX_Result_Success;
    }
    // Values that survive a reset. (Plus added this because frame generation seemed to reset the
    // block at the top of evaluate; that was a Get(ull) landing on the old, wrong Reset slot. Kept,
    // harmless: nothing is persisted unless asked.)
    std::map<std::string, ParamVal> sticky;
    void Persist() { sticky = m; }

    void NVSDK_CONV Reset() override {
        Log("[param-reset] %zu keys cleared, %zu restored", m.size(), sticky.size());
        m = sticky;
    }
};

inline NVSDK_NGX_Result NVSDK_CONV ScalingRatioCallback(NVSDK_NGX_Parameter* parameters) noexcept {
    if (!parameters) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    parameters->Set("DLSSNR.ScalingRatio", 1.0f);
    return NVSDK_NGX_Result_Success;
}

}  // namespace dlssnr