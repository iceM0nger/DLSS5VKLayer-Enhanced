#pragma once
// Minimal NGX Vulkan ABI. Vtable order and Init_Ext signature per verified reference.
#include <windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#define NVSDK_CONV __cdecl

enum NVSDK_NGX_Result
{
    NVSDK_NGX_Result_Success                   = 0x1,
    NVSDK_NGX_Result_Fail                      = (int)0xBAD00000,
    NVSDK_NGX_Result_FAIL_Failure              = (int)0xBAD00001,
    NVSDK_NGX_Result_FAIL_PlatformError        = (int)0xBAD00002,  // caller-module gate
    NVSDK_NGX_Result_FAIL_IncompatibleTypes    = (int)0xBAD00003,
    NVSDK_NGX_Result_FAIL_FeatureNotFound      = (int)0xBAD00004,
    NVSDK_NGX_Result_FAIL_InvalidParameter     = (int)0xBAD00005,
    NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall= (int)0xBAD00006,
    NVSDK_NGX_Result_FAIL_NotInitialized       = (int)0xBAD00007,
    NVSDK_NGX_Result_FAIL_UnsupportedInputFormat=(int)0xBAD00008,
    NVSDK_NGX_Result_FAIL_RWFlagMissing        = (int)0xBAD00009,
    NVSDK_NGX_Result_FAIL_MissingInput         = (int)0xBAD0000A,
    NVSDK_NGX_Result_FAIL_UnableToInitializeFeature=(int)0xBAD0000B,
    NVSDK_NGX_Result_FAIL_OutOfDate            = (int)0xBAD0000C,
    NVSDK_NGX_Result_FAIL_OutOfGPUMemory       = (int)0xBAD0000D,
    NVSDK_NGX_Result_FAIL_UnsupportedFormat    = (int)0xBAD0000E,
    NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath=(int)0xBAD0000F,
    NVSDK_NGX_Result_FAIL_UnsupportedParameter = (int)0xBAD00010,
    NVSDK_NGX_Result_FAIL_Denied               = (int)0xBAD00011,
    NVSDK_NGX_Result_FAIL_NotImplemented       = (int)0xBAD00012,
    NVSDK_NGX_Result_FAIL_SEH                  = (int)0x8BADF00D,
};
#define NVSDK_NGX_SUCCEED(r) (((r) & 0xFFF00000) != 0xBAD00000)

typedef unsigned long long NVSDK_NGX_ULONGLONG;
typedef unsigned int NVSDK_NGX_Version;
#define NVSDK_NGX_Version_API_13 0x00000013u
#define NVSDK_NGX_Version_API_14 0x00000014u

struct NVSDK_NGX_Handle;
struct NVSDK_NGX_FeatureDiscoveryInfo; // opaque; passed as nullptr

// From the public NGX SDK (nvsdk_ngx_defs.h): what the core is told at init -- where to look for
// feature DLLs, and a callback for its own log lines.
struct NVSDK_NGX_PathListInfo {
    const wchar_t* const* Path;
    unsigned int Length;
};
typedef void (NVSDK_CONV* NVSDK_NGX_AppLogCallback)(const char* message, int loggingLevel, int sourceComponent);
struct NVSDK_NGX_LoggingInfo {
    NVSDK_NGX_AppLogCallback LoggingCallback;
    int MinimumLoggingLevel;  // 0 off, 1 on, 2 verbose
    bool DisableOtherLoggingSinks;
};
struct NVSDK_NGX_FeatureCommonInfo {
    NVSDK_NGX_PathListInfo PathListInfo;
    void* InternalData;
    NVSDK_NGX_LoggingInfo LoggingInfo;
};

// Canonical NVIDIA Vulkan resource layout (union of image-view / buffer info).
enum NVSDK_NGX_Resource_VK_Type
{
    NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGE_VIEW = 0,
    NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER = 1,
};

struct NVSDK_NGX_ImageViewInfo_VK
{
    VkImageView ImageView;
    VkImage Image;
    VkImageSubresourceRange SubresourceRange;
    VkFormat Format;
    unsigned int Width;
    unsigned int Height;
};

struct NVSDK_NGX_BufferInfo_VK
{
    VkBuffer Buffer;
    unsigned int SizeInBytes;
};

struct NVSDK_NGX_Resource_VK
{
    union
    {
        NVSDK_NGX_ImageViewInfo_VK ImageViewInfo;
        NVSDK_NGX_BufferInfo_VK BufferInfo;
    } Resource;
    NVSDK_NGX_Resource_VK_Type Type;
    bool ReadWrite;
};

struct NgxD3D11Resource;  // opaque: only their slots matter here
struct NgxD3D12Resource;

// NVIDIA's parameter interface, in the vtable order its DLLs actually use.
//
// The DLLs are built with MSVC, which places a group of overloaded virtual functions in reverse
// declaration order. Applied to nvsdk_ngx_params.h (Set: ull, float, double, uint, int, D3D11*, D3D12*,
// void*; Get likewise; then Reset) that gives the order below, 17 slots. This layout used to be a
// guess that matched only at the slots first tested (0, 4, 8-14): every Set(float) landed in the
// D3D11-resource setter and was dropped, every Set(ull) in the D3D12 one, and a Get(ull) arrived at
// what was taken for Reset -- the "reset at the top of evaluate" frame generation seemed to perform.
// This compiler (Itanium ABI) lays the vtable out in declaration order, so declaring it in the MSVC
// order makes the two agree.
struct NVSDK_NGX_Parameter
{
    virtual void NVSDK_CONV Set(const char* InName, void* InValue) = 0;                    // 0
    virtual void NVSDK_CONV Set(const char* InName, NgxD3D12Resource* InValue) = 0;        // 1
    virtual void NVSDK_CONV Set(const char* InName, NgxD3D11Resource* InValue) = 0;        // 2
    virtual void NVSDK_CONV Set(const char* InName, int InValue) = 0;                      // 3
    virtual void NVSDK_CONV Set(const char* InName, unsigned int InValue) = 0;             // 4
    virtual void NVSDK_CONV Set(const char* InName, double InValue) = 0;                   // 5
    virtual void NVSDK_CONV Set(const char* InName, float InValue) = 0;                    // 6
    virtual void NVSDK_CONV Set(const char* InName, unsigned long long InValue) = 0;       // 7

    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, void** OutValue) const = 0;               // 8
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, NgxD3D12Resource** OutValue) const = 0;   // 9
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, NgxD3D11Resource** OutValue) const = 0;   // 10
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, int* OutValue) const = 0;                 // 11
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, unsigned int* OutValue) const = 0;        // 12
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, double* OutValue) const = 0;              // 13
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, float* OutValue) const = 0;               // 14
    virtual NVSDK_NGX_Result NVSDK_CONV Get(const char* InName, unsigned long long* OutValue) const = 0;  // 15

    virtual void NVSDK_CONV Reset() = 0;                                                    // 16

    // Inline helpers to route resource pointers directly through Slot 0 and Slot 8
    void Set(const char* InName, const NVSDK_NGX_Resource_VK* InValue) {
        Set(InName, (void*)InValue);
    }
    NVSDK_NGX_Result Get(const char* InName, const NVSDK_NGX_Resource_VK** OutValue) const {
        return Get(InName, (void**)OutValue);
    }
};

typedef NVSDK_NGX_Result (NVSDK_CONV* PFN_NVSDK_NGX_ProgressCallback)(float progress);

// Feature 18: DLSS Neural Rendering (DLSS 5 NR)
#define FEATURE_DLSSNR 18
#define DLSSNR_SIGNED_SNIPPET_APPLICATION_ID 0x0876232Cull

// NVSDK_NGX_DLSS_Feature_Flags (public SDK values; "Feature_Flags" create param).
enum NVSDK_NGX_DLSS_Feature_Flags {
    NVSDK_NGX_DLSS_Feature_Flags_IsHDR              = 0x1,
    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted      = 0x2,
    NVSDK_NGX_DLSS_Feature_Flags_DoSharpening       = 0x4,
    NVSDK_NGX_DLSS_Feature_Flags_AutoExposure       = 0x8,
    NVSDK_NGX_DLSS_Feature_Flags_MVLowRes           = 0x10,
    NVSDK_NGX_DLSS_Feature_Flags_MVJittered         = 0x20,
    NVSDK_NGX_DLSS_Feature_Flags_ResetRenderProfile = 0x100,
};

// ---- snippet (nvngx_dlssnr.dll) Vulkan export signatures ----
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkInitExt)(
    unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
    VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice,
    NVSDK_NGX_Version InSDKVersion, const NVSDK_NGX_FeatureDiscoveryInfo* InFeatureInfo);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkCreateFeature)(
    VkCommandBuffer InCmdList, int feature, NVSDK_NGX_Parameter* parameters,
    NVSDK_NGX_Handle** handle);
// The device-taking create. Frame generation on Vulkan is built through this one (the SDK's
// NGX_VULKAN_CREATE_DLSSG calls it); the plain call is refused at once with InvalidParameter.
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkCreateFeature1)(
    VkDevice InDevice, VkCommandBuffer InCmdList, int InFeatureID,
    NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkEvaluateFeature)(
    VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* parameters, PFN_NVSDK_NGX_ProgressCallback callback);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkReleaseFeature)(NVSDK_NGX_Handle* handle);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkShutdown1)(VkDevice InDevice);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkGetScratchBufferSize)(
    int feature, NVSDK_NGX_Parameter* parameters, size_t* size);

// ---- core (nvngx.dll) Vulkan export signatures ----
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkAllocateParameters)(NVSDK_NGX_Parameter** parameters);
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkDestroyParameters)(NVSDK_NGX_Parameter* parameters);typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkGetFeatureRequirements)(VkInstance, VkPhysicalDevice, NVSDK_NGX_Parameter*);

struct NVSDK_NGX_SDK_VERSION { unsigned int Major; unsigned int Minor; };
struct NVSDK_NGX_FeatureRequirements {
    NVSDK_NGX_SDK_VERSION Version;
    unsigned int FeatureFlags;
    unsigned int MinGPUMode;
    unsigned int InGPUMode;
    unsigned int MinCSMajorVersion;
    unsigned int MinCSMinorVersion;
};
typedef NVSDK_NGX_Result (NVSDK_CONV* FnVkGetFeatureReqs2)(VkInstance, VkPhysicalDevice, NVSDK_NGX_FeatureRequirements*);
