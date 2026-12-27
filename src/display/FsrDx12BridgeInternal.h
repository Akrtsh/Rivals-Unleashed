// SPDX-License-Identifier: MIT
#pragma once

#include "display/FsrDx12Bridge.h"
#include "display/D3d11Helpers.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::display::fsr_detail {

using ru::mem::SafeRelease;

constexpr uint32_t kAllocatorSlots = 3u;

struct FfxApiHeader {
    uint64_t      type  = 0ULL;
    FfxApiHeader* pNext = nullptr;
};

using FnD3D12CreateDevice = HRESULT(WINAPI*)(
    IUnknown* pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    REFIID riid,
    void** ppDevice);

using FnD3D12GetInterface = HRESULT(WINAPI*)(
    REFCLSID rclsid,
    REFIID riid,
    void** ppvDebug);

using FnFfxCreateContext  = uint32_t(__cdecl*)(void** context, FfxApiHeader* desc, const void* memCb);
using FnFfxDestroyContext = uint32_t(__cdecl*)(void** context, const void* memCb);
using FnFfxConfigure      = uint32_t(__cdecl*)(void** context, const FfxApiHeader* desc);
using FnFfxQuery          = uint32_t(__cdecl*)(void** context, FfxApiHeader* desc);
using FnFfxDispatch       = uint32_t(__cdecl*)(void** context, const FfxApiHeader* desc);

struct SharedTexPair {
    ID3D11Texture2D*           d3d11Tex = nullptr;
    ID3D11ShaderResourceView*  d3d11Srv = nullptr;
    ID3D11UnorderedAccessView* d3d11Uav = nullptr;
    ID3D12Resource*            d3d12Res = nullptr;
};

struct ExternalSharedTexEntry {
    ID3D11Texture2D* d3d11Tex = nullptr;
    ID3D12Resource*  d3d12Res = nullptr;
    uint32_t         w        = 0u;
    uint32_t         h        = 0u;
    DXGI_FORMAT      fmt      = DXGI_FORMAT_UNKNOWN;
    bool             failed   = false;
};

struct LastFsrDispatchSnapshot {
    uint64_t         dispatchSeq      = 0ULL;
    AntiAliasingMode mode             = AntiAliasingMode::None;
    uint64_t         versionId        = 0ULL;
    uint32_t         intW             = 0u;
    uint32_t         intH             = 0u;
    uint32_t         dspW             = 0u;
    uint32_t         dspH             = 0u;
    bool             useR11G11B10     = false;
    bool             sharedMv         = false;
    bool             sharedReact      = false;
    bool             fuseStage24      = false;
    bool             depthIsRawNdc    = false;
    bool             enableSharpening = false;
    bool             reset            = false;
    float            jitterX          = 0.0f;
    float            jitterY          = 0.0f;
    float            dtMs             = 0.0f;
    float            nearPlane        = 0.0f;
    float            farPlane         = 0.0f;
    float            fovY             = 0.0f;
    float            sharpness        = 0.0f;
    uint32_t         flags            = 0u;
    uint64_t         signalD3d11      = 0ULL;
    uint64_t         signalD3d12      = 0ULL;
};

struct FsrPrepCB {
    uint32_t internalDims[2]{};
    float    rcpInternal[2]{};
    float    nearPlane            = 0.1f;
    float    farPlane             = 1000.0f;
    uint32_t hasReactive          = 0u;
    uint32_t stage24HalfRes       = 0u;
    float    stage24DiffGain      = 5.0f;
    float    stage24DiffThreshold = 0.015f;
    float    stage24MaxClamp      = 1.0f;
    uint32_t pad0                 = 0u;
};
static_assert(sizeof(FsrPrepCB) == 48, "FsrPrepCB size mismatch");

struct FsrPrepObjects {
    ID3D11ComputeShader* csVariants[32]{};
    ID3D11Buffer*        cb         = nullptr;
    ID3D11SamplerState*  sampLinear = nullptr;
    ID3D11SamplerState*  sampPoint  = nullptr;
    FsrPrepCB            lastCb{};
    bool                 hasLastCb  = false;

    void Release() noexcept {
        SafeRelease(sampPoint);
        SafeRelease(sampLinear);
        SafeRelease(cb);
        for (auto*& cs : csVariants) {
            SafeRelease(cs);
        }
        lastCb    = FsrPrepCB{};
        hasLastCb = false;
    }
};
static_assert(std::is_trivially_destructible_v<FsrPrepObjects>);

struct FsrBridgeState {
    SRWLOCK lock = SRWLOCK_INIT;

    bool bridgeDead       = false;
    bool loggedActive     = false;
    bool loggedDeviceFail = false;
    bool dredAttempted    = false;
    bool dredEnabled      = false;

    HMODULE             hUpscalerDll        = nullptr;
    HMODULE             hD3d12Dll           = nullptr;
    HMODULE             hAmdxcffxDll        = nullptr;
    FnD3D12CreateDevice pfnD3d12Create      = nullptr;
    FnD3D12GetInterface pfnD3d12GetInterface = nullptr;
    FnFfxCreateContext  pfnCreateContext    = nullptr;
    FnFfxDestroyContext pfnDestroyContext   = nullptr;
    FnFfxConfigure      pfnConfigure        = nullptr;
    FnFfxQuery          pfnQuery            = nullptr;
    FnFfxDispatch       pfnDispatch         = nullptr;

    void*               ffxContext           = nullptr;
    uint64_t            activeVersionId      = 0ULL;
    bool                contextHasDebugViz   = false;
    bool                contextHasDebugCheck = false;

    ID3D11Device*         d3d11Dev             = nullptr;
    ID3D11Device5*        d3d11Dev5            = nullptr;
    ID3D11DeviceContext*  cachedCtxKey         = nullptr;
    ID3D11DeviceContext4* cachedCtx4           = nullptr;
    ID3D11Device*         cachedProbeD3d11Dev  = nullptr;
    ID3D12Device*         cachedProbeD3d12Dev  = nullptr;
    FsrPrepObjects      prep{};
    bool                useR11G11B10     = true;
    bool                colorFmtChecked  = false;
    bool                r11TestedForCtx  = false;

    ID3D12Device*              d3d12Dev     = nullptr;
    ID3D12CommandQueue*        d3d12Queue   = nullptr;
    ID3D12CommandAllocator*    d3d12Allocs[kAllocatorSlots]{};
    uint64_t                   allocFenceValues[kAllocatorSlots]{};
    uint32_t                   allocIndex   = 0u;
    ID3D12GraphicsCommandList* d3d12CmdList = nullptr;

    ID3D11Fence*        d3d11Fence       = nullptr;
    ID3D12Fence*        d3d12Fence       = nullptr;
    HANDLE              fenceEvent       = nullptr;
    uint64_t            fenceValue       = 0ULL;

    SharedTexPair          inColor{};
    SharedTexPair          inDepth{};
    SharedTexPair          inMv{};
    SharedTexPair          inReactive{};
    SharedTexPair          outColor{};
    ExternalSharedTexEntry extCache[4]{};
    uint32_t               extCacheCursor      = 0u;
    bool                   loggedZeroCopyMv    = false;
    bool                   loggedZeroCopyReact = false;
    bool                   loggedFusedStage24  = false;

    uint32_t            intW             = 0u;
    uint32_t            intH             = 0u;
    uint32_t            dspW             = 0u;
    uint32_t            dspH             = 0u;

    int64_t                 lastQpc          = 0;
    bool                    hasLastQpc       = false;
    LastFsrDispatchSnapshot lastDispatch{};
};

extern ru::NoDestruct<FsrBridgeState> g_bridge;
extern std::atomic<bool>              g_loggedDredReport;
extern std::atomic<bool>              g_bypassAmdxcSigCheck;

class ScopedAmdxcBypassArm {
public:
    ScopedAmdxcBypassArm() noexcept
        : m_prev(g_bypassAmdxcSigCheck.exchange(true, std::memory_order_acq_rel)) {}
    ~ScopedAmdxcBypassArm() noexcept {
        g_bypassAmdxcSigCheck.store(m_prev, std::memory_order_release);
    }
    ScopedAmdxcBypassArm(const ScopedAmdxcBypassArm&) = delete;
    ScopedAmdxcBypassArm& operator=(const ScopedAmdxcBypassArm&) = delete;

private:
    bool m_prev = false;
};

// DRED enablement and device-removed reporting (FsrDx12Dred.cpp).
void EnableD3d12DredLocked(FsrBridgeState& b) noexcept;
void LogDredReportSehLocked(const FsrBridgeState& b, const char* sourceTag, HRESULT d3d11Reason) noexcept;

// FidelityFX DLL lookup and amdxcffx64.dll signature validator bypass (FsrDx12AmdBypass.cpp).
HMODULE FindAndLoadFidelityFxDllLocked(const wchar_t* dllName) noexcept;
void ResetAmdxcVerifyBypassLocked() noexcept;
void TryArmAmdDriverBypassIfAmdLocked(FsrBridgeState& b, uint32_t vendorId) noexcept;

} // namespace ru::display::fsr_detail
