// SPDX-License-Identifier: MIT
#include "display/lighting/TiledLightsFix.h"
#include "display/rhi/D3d11Helpers.h"
#include "shaders/PassShaders.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/RendererLayout.h"

#include <d3d11.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::display {
namespace {

// WorldRenderer::validateSettings (.pdata 0x1406F5850..0x1406F5E6E):
//   0x1406F5938: 81 78 04 86 80 00 00  cmp dword ptr [rax+4], 0x8086 ; Intel vendor ID
//   0x1406F593F: 75 0E                 jne 0x1406F594F
//   0x1406F5941: ... mov byte ptr [rax+0x296], 0 ; disables LightTileCsEnable on Intel GPUs
constexpr uintptr_t kAddrValidateSettingsBegin   = 0x1406F5850ULL;
constexpr uintptr_t kAddrValidateSettingsEnd     = 0x1406F5E6EULL;
constexpr uintptr_t kAddrIntelBlacklistCmp       = 0x1406F5938ULL;
constexpr uintptr_t kAddrIntelBlacklistJne       = 0x1406F593FULL;

constexpr uint8_t kExpectedIntelBlacklist[9] = {
    0x81, 0x78, 0x04, 0x86, 0x80, 0x00, 0x00, // cmp dword ptr [rax+4], 0x8086
    0x75, 0x0E,                               // jne 0x1406F594F
};
constexpr uint8_t kExpectedIntelJne[2] = {0x75, 0x0E};
constexpr uint8_t kPatchedIntelJmp[2]  = {0xEB, 0x0E};

// LightRenderer::drawTiledLightsCs (body chunk .pdata 0x1406DD7B4..0x1406DE284):
//   0x1406DE1E7: FF 90 20 02 00 00  call qword ptr [rax+0x220] ; Dx11RenderContext::dispatch
// At 0x1406DE1E7:
//   rcx / rbx            = Dx11RenderContext* (+0x18 = ID3D11DeviceContext*, +0x1D18 = cached CS wrapper, +0x1F4C = shaderId)
//   r14                  = LightTilePassParams* (+0xD1 = uint8 twoUavSsssEnable)
//   shaderId == 0x89     = single-pass DeferredPointLightCS (f9f34547 1-UAV / 2db676e3 2-UAV SSSS)
constexpr uintptr_t kAddrDrawTiledCsChunkBegin   = 0x1406DD7B4ULL;
constexpr uintptr_t kAddrDrawTiledCsChunkEnd     = 0x1406DE284ULL;
constexpr uintptr_t kAddrDrawTiledCsDispatchCall = 0x1406DE1E7ULL;

constexpr uint8_t kSigDrawTiledCsDispatch[8] = {
    0xFF, 0x90, 0x20, 0x02, 0x00, 0x00, // call qword ptr [rax+0x220]
    0x8B, 0xF7,                         // mov esi, edi
};

constexpr uint32_t  kShaderIdDeferredPointLightCs = 0x89u;
constexpr uintptr_t kOffDx11CtxD3dContext         = ru::frostbite::render::kOffDx11CtxD3dContext;
constexpr uintptr_t kOffDx11CtxCachedCs           = ru::frostbite::render::kOffDx11CtxCachedCS;
constexpr uintptr_t kOffDx11CtxShaderId           = 0x1F4CULL;
constexpr uintptr_t kOffPassParamsTwoUav          = 0x00D1ULL;
constexpr uintptr_t kOffLightRendererWrs          = 0x0218ULL;
constexpr uintptr_t kOffWrsMultisampleCount       = 0x00A0ULL;
constexpr uintptr_t kOffWrsGBufferLayout          = 0x0188ULL; // 0/1 = 4-MRT retail layout, 2 = split-specular 2-MRT

ru::NoDestruct<SafetyHookMid> g_dispatchMidHook{};
std::atomic<uint32_t>         g_activeCalls{0u};
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_shuttingDown{false};
std::atomic<bool>             g_loggedActive{false};

SRWLOCK              g_shaderLock = SRWLOCK_INIT;
ID3D11Device*        g_cachedDevice = nullptr;
ID3D11ComputeShader* g_csOneUav = nullptr;
ID3D11ComputeShader* g_csTwoUav = nullptr;
bool                 g_compileFailed = false;

void ReleaseShadersLocked() noexcept {
    SafeRelease(g_csTwoUav);
    SafeRelease(g_csOneUav);
    g_cachedDevice = nullptr;
}

bool EnsureShadersReady(ID3D11DeviceContext* d3dCtx, bool twoUav, ID3D11ComputeShader*& outCs) noexcept {
    outCs = nullptr;
    if (!d3dCtx || g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    ru::SrwExclusiveLock lock(g_shaderLock);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        dev->Release();
        return false;
    }
    if (g_cachedDevice != dev) {
        ReleaseShadersLocked();
        g_cachedDevice  = dev;
        g_compileFailed = false;
    }

    if (!g_compileFailed && (g_csOneUav == nullptr || g_csTwoUav == nullptr)) {
        ID3D11ComputeShader* targets[2] = {nullptr, nullptr};
        const bool ok1 = CreateComputeShader(dev, "TiledLightsFix", "CS_DeferredPointLight_1UAV", shaders::kTiledLightsCs[0], targets[0]);
        const bool ok2 = ok1 && CreateComputeShader(dev, "TiledLightsFix", "CS_DeferredPointLight_2UAV", shaders::kTiledLightsCs[1], targets[1]);

        if (ok1 && ok2) {
            g_csOneUav = targets[0];
            g_csTwoUav = targets[1];
        } else {
            SafeRelease(targets[1]);
            SafeRelease(targets[0]);
            g_compileFailed = true;
            ru::log::Warn("TiledLightsFix: failed to compile/create replacement compute shaders; falling back to stock CS.");
        }
    }

    ID3D11ComputeShader* chosen = twoUav ? g_csTwoUav : g_csOneUav;
    if (chosen) {
        chosen->AddRef();
        outCs = chosen;
    }
    dev->Release();
    return outCs != nullptr;
}

void OnDrawTiledCsDispatchMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const uintptr_t renderCtx = ctx.rcx;
    const uintptr_t passParams = ctx.r14;
    const uintptr_t lightRenderer = ctx.r15;
    if (!ru::seh::IsPlausibleUserPtr(renderCtx) ||
        !ru::seh::IsPlausibleUserPtr(passParams) ||
        !ru::seh::IsPlausibleUserPtr(lightRenderer)) {
        return;
    }

    // Only replace non-MSAA Texture2D 4-MRT permutations (f9f34547 1-UAV / 2db676e3 2-UAV SSSS).
    // Verified at 0x1406DE11C..0x1406DE14B: perm = (([wrs+0x188] << 4 | [wrs+0xA0]) << 1) | twoUav.
    // Retail NFS Rivals uses GBufferLayout (+0x188) = 1 (layout 2 is split-specular 2-MRT).
    uintptr_t wrsAddr = 0u;
    uint32_t msaaCount = 0u;
    uint32_t gbufLayout = 0u;
    if (!ru::seh::SafeReadPtr(lightRenderer + kOffLightRendererWrs, wrsAddr) ||
        !ru::seh::IsPlausibleUserPtr(wrsAddr) ||
        !ru::seh::SafeReadU32(wrsAddr + kOffWrsMultisampleCount, msaaCount) ||
        !ru::seh::SafeReadU32(wrsAddr + kOffWrsGBufferLayout, gbufLayout) ||
        msaaCount > 1u ||
        (gbufLayout & 0xFFFFu) >= 2u) {
        return;
    }

    uint32_t shaderId = 0u;
    uintptr_t d3dCtxPtr = 0u;
    uint8_t twoUavFlag = 0u;
    if (!ru::seh::SafeReadU32(renderCtx + kOffDx11CtxShaderId, shaderId) ||
        shaderId != kShaderIdDeferredPointLightCs ||
        !ru::seh::SafeReadPtr(renderCtx + kOffDx11CtxD3dContext, d3dCtxPtr) ||
        !ru::seh::IsPlausibleUserPtr(d3dCtxPtr) ||
        !ru::seh::SafeReadU8(passParams + kOffPassParamsTwoUav, twoUavFlag)) {
        return;
    }

    auto* d3dCtx = reinterpret_cast<ID3D11DeviceContext*>(d3dCtxPtr);
    ID3D11ShaderResourceView* srv0 = nullptr;
    d3dCtx->CSGetShaderResources(0u, 1u, &srv0);
    bool isTexture2D = false;
    if (srv0 != nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srv0->GetDesc(&srvDesc);
        isTexture2D = (srvDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D);
        srv0->Release();
    }
    if (!isTexture2D) {
        return;
    }

    ID3D11ComputeShader* replacementCs = nullptr;
    if (!EnsureShadersReady(d3dCtx, twoUavFlag != 0u, replacementCs)) {
        return;
    }

    d3dCtx->CSSetShader(replacementCs, nullptr, 0u);
    replacementCs->Release();

    // Invalidate Dx11RenderContext's cached CS wrapper pointer so subsequent setComputeShader
    // calls never skip CSSetShader thinking the stock shader is still bound.
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(renderCtx + kOffDx11CtxCachedCs, 0ULL);

    if (!g_loggedActive.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Debug("TiledLightsFix: optimized DeferredPointLightCS active (6-plane + 2.5D Z-mask, %s).",
                      twoUavFlag != 0u ? "2-UAV SSSS" : "1-UAV");
    }
}

void ShutdownTiledLightsFix() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        ru::log::Warn("TiledLightsFix: active hook calls did not drain within 200 ms; retaining D3D11 resources.");
        return;
    }
    ru::SrwExclusiveLock lock(g_shaderLock);
    ReleaseShadersLocked();
    g_compileFailed = false;
}

} // namespace

void InstallTiledLightsFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    bool anyInstalled = false;

    // 1. Un-blacklist Intel Arc GPUs (0x8086) in WorldRenderer::validateSettings.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrIntelBlacklistCmp,
            kAddrValidateSettingsBegin,
            kAddrValidateSettingsEnd,
            "TiledLightsFix::validateSettings",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrIntelBlacklistCmp,
            kExpectedIntelBlacklist,
            sizeof(kExpectedIntelBlacklist),
            "TiledLightsFix::intelBlacklist")) {
        if (ru::mem::PatchBytesVerified(
                kAddrIntelBlacklistJne,
                kExpectedIntelJne,
                kPatchedIntelJmp,
                sizeof(kPatchedIntelJmp),
                "TiledLightsFix::unblacklistIntel")) {
            anyInstalled = true;
            ru::log::Debug("TiledLightsFix: un-blacklisted Intel GPUs (0x8086) for tiled compute point lights @ 0x%llX.",
                          static_cast<unsigned long long>(kAddrIntelBlacklistJne));
        }
    }

    // 2. Hook LightRenderer::drawTiledLightsCs dispatch to bind optimized 1-UAV / 2-UAV CS.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawTiledCsDispatchCall,
            kAddrDrawTiledCsChunkBegin,
            kAddrDrawTiledCsChunkEnd,
            "TiledLightsFix::drawTiledLightsCs",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCalls, 200);
        if (tx.AddMidVerified(
                g_dispatchMidHook,
                kAddrDrawTiledCsDispatchCall,
                kSigDrawTiledCsDispatch,
                sizeof(kSigDrawTiledCsDispatch),
                &OnDrawTiledCsDispatchMid,
                "TiledLightsFix::dispatch")) {
            g_shuttingDown.store(false, std::memory_order_release);
            tx.Commit();
            ru::events::RegisterOnCleanExit(&ShutdownTiledLightsFix);
            anyInstalled = true;
            ru::log::Debug("TiledLightsFix: armed DeferredPointLightCS replacement @ 0x%llX.",
                          static_cast<unsigned long long>(kAddrDrawTiledCsDispatchCall));
        } else {
            tx.Rollback();
            ru::log::Warn("TiledLightsFix: drawTiledLightsCs dispatch verification failed; rolled back.");
        }
    }

    if (!anyInstalled) {
        g_installed.store(false, std::memory_order_release);
    }
}

} // namespace ru::display
