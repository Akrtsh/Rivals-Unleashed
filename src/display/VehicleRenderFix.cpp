// SPDX-License-Identifier: MIT
#include "display/VehicleRenderFix.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses, .pdata bounds, and signatures:
// 1. VehicleRenderHandler::selectLod (0x1407C8860..0x1407C8920) is the sole choke point
//    calling MeshRenderer::computeLodAndScreenArea (0x1406B0230) for both composite vehicle
//    meshes (m_renderMode == 0 via 0x1407C8760) and attached ClientMeshComponent sub-parts
//    (m_renderMode == 4/5 via submitVehicleMesh). It also scales *(float**)(snap + 0x60)
//    in place on every pass.
constexpr uintptr_t kAddrVehicleSelectLod         = 0x1407C8860ULL;
constexpr uintptr_t kAddrVehicleSelectLodEnd      = 0x1407C8920ULL;
constexpr uint8_t   kPrologueVehicleSelectLod[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x49
};

// 2. VehicleRenderHandler::submitVehicleMesh chunk (0x1407BBDD2..0x1407BCBE6) calls
//    0x1406094F0 which copies 16 bytes from rdx ([rsp + 0x30..0x3F]), while the caller
//    only initializes 12 bytes ([rsp + 0x30..0x3B]).
constexpr uintptr_t kAddrVehicleStencilChunkBegin = 0x1407BBDD2ULL;
constexpr uintptr_t kAddrVehicleStencilChunkEnd   = 0x1407BCBE6ULL;
constexpr uintptr_t kAddrVehicleStencilCallSite   = 0x1407BCB51ULL;
constexpr uint8_t   kSigVehicleStencilCall[5]     = { 0xE8, 0x9A, 0xC9, 0xE4, 0xFF }; // call 0x1406094f0

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline>            g_vehicleSelectLodHook{};
ru::NoDestruct<SafetyHookMid>               g_vehicleStencilZeroHook{};
std::atomic<bool>                           g_installed{false};
std::atomic<uint32_t>                       g_activeHookCalls{0u};
std::atomic<VehicleSelectLodPostCallback>   g_selectLodPostCallback{nullptr};

// Per-frame deduplication for in-place SH probe scaling in VehicleRenderHandler::selectLod.
struct ShScaleDedupSlot {
    uint64_t  epoch = 0u;
    uintptr_t shPtr = 0u;
};

constexpr size_t      kShDedupTableSize = 256u;
SRWLOCK               g_shDedupLock = SRWLOCK_INIT;
std::atomic<uint64_t> g_shDedupFrameEpoch{1u};
ShScaleDedupSlot      g_shDedupTable[kShDedupTableSize]{};

size_t ShDedupHashSlot(uintptr_t shPtr) noexcept {
    return ((shPtr >> 4) ^ (shPtr >> 11) ^ (shPtr >> 18)) & (kShDedupTableSize - 1u);
}

bool ShDedupContainsLocked(uint64_t epoch, uintptr_t shPtr) noexcept {
    const size_t start = ShDedupHashSlot(shPtr);
    for (size_t i = 0u; i < kShDedupTableSize; ++i) {
        const ShScaleDedupSlot& slot = g_shDedupTable[(start + i) & (kShDedupTableSize - 1u)];
        if (slot.epoch != epoch) {
            return false;
        }
        if (slot.shPtr == shPtr) {
            return true;
        }
    }
    return false;
}

void ShDedupInsertLocked(uint64_t epoch, uintptr_t shPtr) noexcept {
    const size_t start = ShDedupHashSlot(shPtr);
    for (size_t i = 0u; i < kShDedupTableSize; ++i) {
        ShScaleDedupSlot& slot = g_shDedupTable[(start + i) & (kShDedupTableSize - 1u)];
        if (slot.epoch != epoch || slot.shPtr == shPtr) {
            slot.epoch = epoch;
            slot.shPtr = shPtr;
            return;
        }
    }
}

bool ReadVehicleShScaleInfoSeh(
    void* renderBatch,
    void* snap,
    uintptr_t& outShPtr,
    float& outScale,
    float (&outSaved)[12]) noexcept {
    outShPtr = 0u;
    outScale = 1.0f;
    const uintptr_t batchAddr = reinterpret_cast<uintptr_t>(renderBatch);
    const uintptr_t snapAddr  = reinterpret_cast<uintptr_t>(snap);
    if (!ru::seh::IsPlausibleUserPtr(batchAddr) || !ru::seh::IsPlausibleUserPtr(snapAddr)) {
        return false;
    }
    __try {
        const uintptr_t shPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x60ULL);
        if (!ru::seh::IsPlausibleUserPtr(shPtr) || (shPtr & 0xFULL) != 0ULL) {
            return false;
        }
        const uintptr_t ctx10 = *reinterpret_cast<const uintptr_t*>(batchAddr + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(ctx10)) {
            return false;
        }
        const uintptr_t ctx18 = *reinterpret_cast<const uintptr_t*>(ctx10 + 0x18ULL);
        if (!ru::seh::IsPlausibleUserPtr(ctx18)) {
            return false;
        }
        const float scale = *reinterpret_cast<const float*>(ctx18 + 0xD44ULL);
        if (!std::isfinite(scale) || scale == 1.0f) {
            return false;
        }
        std::memcpy(outSaved, reinterpret_cast<const void*>(shPtr), sizeof(outSaved));
        outShPtr = shPtr;
        outScale = scale;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outShPtr = 0u;
        outScale = 1.0f;
        return false;
    }
}

void RestoreVehicleShCoeffsSeh(uintptr_t shPtr, const float (&saved)[12]) noexcept {
    __try {
        std::memcpy(reinterpret_cast<void*>(shPtr), saved, sizeof(saved));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool VehicleShCoeffsChangedSeh(uintptr_t shPtr, const float (&saved)[12]) noexcept {
    __try {
        return std::memcmp(reinterpret_cast<const void*>(shPtr), saved, sizeof(saved)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnVehicleStencilZeroMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> guard(g_activeHookCalls);
    // Zero the 4 uninitialized trailing bytes [rdx+0x0C..0x0F] of the 16B stencil descriptor.
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rdx + 0x0CULL, 0u);
}

void __fastcall Hooked_VehicleSubmit_SelectLod(
    void* vehicleRenderHandler,
    void* renderBatch,
    void* snap,
    void* meshDrawArgs,
    void* passInfo,
    uint64_t passDrawFlags) {
    ru::hooks::ScopedActiveCall<uint32_t> guard(g_activeHookCalls);

    // VehicleRenderHandler::selectLod scales *(float**)(snap+0x60) in place on every pass.
    // Deduplicate per frame epoch so multi-pass views (envmap/planar/main) do not apply scale^N.
    uintptr_t shPtr = 0u;
    float shScale = 1.0f;
    float savedSh[12]{};
    bool restoreShAfter = false;
    bool checkRecordSh  = false;
    const uint64_t epoch = g_shDedupFrameEpoch.load(std::memory_order_acquire);
    if (ReadVehicleShScaleInfoSeh(renderBatch, snap, shPtr, shScale, savedSh)) {
        AcquireSRWLockShared(&g_shDedupLock);
        const bool alreadyScaled = ShDedupContainsLocked(epoch, shPtr);
        ReleaseSRWLockShared(&g_shDedupLock);
        if (alreadyScaled) {
            restoreShAfter = true;
        } else {
            checkRecordSh = true;
        }
    }

    if (*g_vehicleSelectLodHook) {
        g_vehicleSelectLodHook->fastcall<void>(
            vehicleRenderHandler, renderBatch, snap, meshDrawArgs, passInfo, passDrawFlags);
    }

    if (restoreShAfter) {
        RestoreVehicleShCoeffsSeh(shPtr, savedSh);
    } else if (checkRecordSh && VehicleShCoeffsChangedSeh(shPtr, savedSh)) {
        AcquireSRWLockExclusive(&g_shDedupLock);
        ShDedupInsertLocked(epoch, shPtr);
        ReleaseSRWLockExclusive(&g_shDedupLock);
    }

    if (const auto postCb = g_selectLodPostCallback.load(std::memory_order_acquire)) {
        postCb(vehicleRenderHandler, snap, meshDrawArgs, passInfo);
    }
}

} // namespace

void InstallVehicleRenderFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    bool okVehLod = false;
    {
        ru::hooks::HookTransaction lodTx;
        lodTx.SetDrainCounter(&g_activeHookCalls, 200);
        if (lodTx.AddInlineVerified(
                g_vehicleSelectLodHook,
                kAddrVehicleSelectLod,
                kAddrVehicleSelectLodEnd,
                kPrologueVehicleSelectLod,
                sizeof(kPrologueVehicleSelectLod),
                reinterpret_cast<void*>(&Hooked_VehicleSubmit_SelectLod),
                "VehicleRenderHandler::selectVehicleLod",
                false)) {
            lodTx.Commit();
            okVehLod = true;
            ru::events::RegisterOnPresentFrame(&NotifyVehicleShRenderFrame);
        } else {
            lodTx.Rollback();
        }
    }

    bool okVehStencil = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVehicleStencilCallSite,
            kAddrVehicleStencilChunkBegin,
            kAddrVehicleStencilChunkEnd,
            "VehicleRenderHandler::submitVehicleMesh(stencilDesc)",
            true)) {
        ru::hooks::HookTransaction stencilTx;
        stencilTx.SetDrainCounter(&g_activeHookCalls, 200);
        if (stencilTx.AddMidVerified(
                g_vehicleStencilZeroHook,
                kAddrVehicleStencilCallSite,
                kSigVehicleStencilCall,
                sizeof(kSigVehicleStencilCall),
                &OnVehicleStencilZeroMid,
                "VehicleRenderHandler::submitVehicleMesh(stencilDesc)")) {
            stencilTx.Commit();
            okVehStencil = true;
        } else {
            stencilTx.Rollback();
        }
    }

    if (!okVehLod && !okVehStencil) {
        g_installed.store(false, std::memory_order_release);
    }

    log::Debug(
        "VehicleRenderFix: installed hooks (selectLod=%d @ 0x%llX, stencilDesc=%d @ 0x%llX).",
        okVehLod ? 1 : 0,
        static_cast<unsigned long long>(kAddrVehicleSelectLod),
        okVehStencil ? 1 : 0,
        static_cast<unsigned long long>(kAddrVehicleStencilCallSite));
}

void NotifyVehicleShRenderFrame() noexcept {
    g_shDedupFrameEpoch.fetch_add(1u, std::memory_order_release);
}

void SetVehicleSelectLodPostCallback(VehicleSelectLodPostCallback callback) noexcept {
    g_selectLodPostCallback.store(callback, std::memory_order_release);
}

} // namespace ru::display
