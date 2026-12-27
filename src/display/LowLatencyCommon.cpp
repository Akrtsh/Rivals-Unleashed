// SPDX-License-Identifier: MIT
#include "display/LowLatencyCommon.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineSettings.h"

#include <windows.h>
#include <dxgi.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 Client::update bounds and prologue (.pdata 0x140281470..0x140281D07).
// Runs once per frame on Thread 1 right after GameTime::tick(), before Client::simulationUpdate
// (which calls Client::updateInput on sim ticks, and on no-tick frames when paused/UI-active).
constexpr uintptr_t kAddrClientUpdate    = 0x140281470ULL;
constexpr uintptr_t kAddrClientUpdateEnd = 0x140281D07ULL;
constexpr uint8_t kPrologClientUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
};

constexpr size_t kMaxLowLatencyHandlers = 4u;

struct ClientUpdateSlot {
    std::atomic<LowLatencyPreInputFn> preInput{nullptr};
    std::atomic<LowLatencyPostSimFn>  postSim{nullptr};
};

struct SwapChainTransitionSlot {
    std::atomic<LowLatencyTransitionBeginFn> onBegin{nullptr};
    std::atomic<LowLatencyTransitionEndFn>   onEnd{nullptr};
};

SRWLOCK g_registryLock = SRWLOCK_INIT;
ClientUpdateSlot        g_clientUpdateSlots[kMaxLowLatencyHandlers]{};
std::atomic<size_t>     g_clientUpdateCount{0u};
SwapChainTransitionSlot g_transitionSlots[kMaxLowLatencyHandlers]{};
std::atomic<size_t>     g_transitionCount{0u};

std::atomic<bool>     g_hookInstalled{false};
std::atomic<uint32_t> g_activeCalls{0u};
ru::NoDestruct<SafetyHookInline> g_clientUpdateHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_clientUpdateHook)>);
ru::seh::FaultSite g_dxgiAdapterFault{"LowLatencyCommon::DxgiAdapter"};

void __fastcall Hooked_ClientUpdate(void* self, void* updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    ru::events::DispatchClientUpdate(self);

    LowLatencyPostSimFn postSimToCall[kMaxLowLatencyHandlers]{};
    size_t postSimCount = 0u;

    if (!ru::state::IsLoadingVisualCapActive()) {
        size_t n = g_clientUpdateCount.load(std::memory_order_acquire);
        if (n > kMaxLowLatencyHandlers) {
            n = kMaxLowLatencyHandlers;
        }
        for (size_t i = 0u; i < n; ++i) {
            const LowLatencyPreInputFn preFn = g_clientUpdateSlots[i].preInput.load(std::memory_order_acquire);
            if (preFn != nullptr && preFn()) {
                const LowLatencyPostSimFn postFn = g_clientUpdateSlots[i].postSim.load(std::memory_order_acquire);
                if (postFn != nullptr) {
                    postSimToCall[postSimCount++] = postFn;
                }
                break;
            }
        }
    }

    if (*g_clientUpdateHook) {
        g_clientUpdateHook->call<void>(self, updateInfo);
    }

    for (size_t i = postSimCount; i > 0u; --i) {
        postSimToCall[i - 1u]();
    }
}

} // namespace

void InstallLowLatencyCommon() {
    if (g_hookInstalled.load(std::memory_order_acquire)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200u);
    if (!tx.AddInlineVerified(
            g_clientUpdateHook,
            kAddrClientUpdate,
            kAddrClientUpdateEnd,
            kPrologClientUpdate,
            sizeof(kPrologClientUpdate),
            reinterpret_cast<void*>(&Hooked_ClientUpdate),
            "Client::update (LowLatency)",
            true)) {
        tx.Rollback();
        ru::log::Warn("LowLatencyCommon: failed to hook Client::update @ 0x140281470; low-latency pacing disabled.");
        return;
    }

    tx.Commit();
    g_hookInstalled.store(true, std::memory_order_release);
    ru::log::Debug("LowLatencyCommon: armed Client::update pre-input hook @ 0x140281470 (awaiting DX11 driver probe).");
}

bool IsLowLatencyHookArmed() noexcept {
    return g_hookInstalled.load(std::memory_order_acquire);
}

void RegisterLowLatencyClientUpdate(
    LowLatencyPreInputFn preInput,
    LowLatencyPostSimFn postSim) noexcept {
    if (preInput == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&g_registryLock);
    const size_t current = g_clientUpdateCount.load(std::memory_order_relaxed);
    for (size_t i = 0u; i < current && i < kMaxLowLatencyHandlers; ++i) {
        if (g_clientUpdateSlots[i].preInput.load(std::memory_order_relaxed) == preInput) {
            g_clientUpdateSlots[i].postSim.store(postSim, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_registryLock);
            return;
        }
    }
    if (current < kMaxLowLatencyHandlers) {
        g_clientUpdateSlots[current].postSim.store(postSim, std::memory_order_release);
        g_clientUpdateSlots[current].preInput.store(preInput, std::memory_order_release);
        g_clientUpdateCount.store(current + 1u, std::memory_order_release);
    } else {
        ru::log::Error(
            "LowLatencyCommon: client-update handler capacity (%zu) exceeded; handler dropped.",
            kMaxLowLatencyHandlers);
    }
    ReleaseSRWLockExclusive(&g_registryLock);
}

void RegisterLowLatencySwapChainTransition(
    LowLatencyTransitionBeginFn onBegin,
    LowLatencyTransitionEndFn onEnd) noexcept {
    if (onBegin == nullptr && onEnd == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&g_registryLock);
    const size_t current = g_transitionCount.load(std::memory_order_relaxed);
    for (size_t i = 0u; i < current && i < kMaxLowLatencyHandlers; ++i) {
        if (g_transitionSlots[i].onBegin.load(std::memory_order_relaxed) == onBegin &&
            g_transitionSlots[i].onEnd.load(std::memory_order_relaxed) == onEnd) {
            ReleaseSRWLockExclusive(&g_registryLock);
            return;
        }
    }
    if (current < kMaxLowLatencyHandlers) {
        g_transitionSlots[current].onEnd.store(onEnd, std::memory_order_release);
        g_transitionSlots[current].onBegin.store(onBegin, std::memory_order_release);
        g_transitionCount.store(current + 1u, std::memory_order_release);
    } else {
        ru::log::Error(
            "LowLatencyCommon: swapchain transition handler capacity (%zu) exceeded; handler dropped.",
            kMaxLowLatencyHandlers);
    }
    ReleaseSRWLockExclusive(&g_registryLock);
}

void BeginLowLatencySwapChainTransition(IUnknown* pSwapChain) noexcept {
    size_t n = g_transitionCount.load(std::memory_order_acquire);
    if (n > kMaxLowLatencyHandlers) {
        n = kMaxLowLatencyHandlers;
    }
    for (size_t i = 0u; i < n; ++i) {
        const LowLatencyTransitionBeginFn fn = g_transitionSlots[i].onBegin.load(std::memory_order_acquire);
        if (fn != nullptr) {
            fn(pSwapChain);
        }
    }
}

void EndLowLatencySwapChainTransition() noexcept {
    size_t n = g_transitionCount.load(std::memory_order_acquire);
    if (n > kMaxLowLatencyHandlers) {
        n = kMaxLowLatencyHandlers;
    }
    for (size_t i = n; i > 0u; --i) {
        const LowLatencyTransitionEndFn fn = g_transitionSlots[i - 1u].onEnd.load(std::memory_order_acquire);
        if (fn != nullptr) {
            fn();
        }
    }
}

bool QueryDxgiAdapterInfoSeh(
    IUnknown* pDevice,
    unsigned int& outVendorId,
    unsigned int& outDeviceId,
    char (&outDesc)[128]) noexcept {
    outVendorId = 0u;
    outDeviceId = 0u;
    outDesc[0]  = '\0';
    if (!pDevice) {
        return false;
    }

    __try {
        IDXGIDevice* dxgiDevice = nullptr;
        if (FAILED(pDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) ||
            !dxgiDevice) {
            return false;
        }

        IDXGIAdapter* adapter = nullptr;
        const HRESULT adapterHr = dxgiDevice->GetAdapter(&adapter);
        dxgiDevice->Release();
        if (FAILED(adapterHr) || !adapter) {
            return false;
        }

        DXGI_ADAPTER_DESC desc{};
        const HRESULT descHr = adapter->GetDesc(&desc);
        adapter->Release();
        if (FAILED(descHr)) {
            return false;
        }

        outVendorId = static_cast<unsigned int>(desc.VendorId);
        outDeviceId = static_cast<unsigned int>(desc.DeviceId);
        size_t i    = 0;
        for (; i + 1 < sizeof(outDesc) && desc.Description[i] != L'\0'; ++i) {
            const wchar_t wc = desc.Description[i];
            outDesc[i] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
        }
        outDesc[i] = '\0';
        return true;
    } __except (ru::seh::RecordFaultFilter(g_dxgiAdapterFault, GetExceptionCode())) {
        outVendorId = 0u;
        outDeviceId = 0u;
        outDesc[0]  = '\0';
        return false;
    }
}

unsigned int ResolveDriverTargetFps(const Config& cfg) noexcept {
    if (cfg.maxFps == 0) {
        return 0u;
    }
    if (cfg.maxFps < 0) {
        const double hz    = ru::frostbite::GetPrimaryDisplayRefreshHz();
        const long rounded = std::lround((hz >= 30.0 && hz <= 10000.0) ? hz : 60.0);
        return static_cast<unsigned int>(std::clamp<long>(rounded, 30L, 10000L));
    }
    return static_cast<unsigned int>(std::clamp(cfg.maxFps, 30, 10000));
}

} // namespace ru::display
