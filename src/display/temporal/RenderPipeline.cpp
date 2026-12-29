// SPDX-License-Identifier: MIT
#include "display/temporal/RenderPipeline.h"

#include "core/Locks.h"
#include "core/Logger.h"

#include <atomic>
#include <cstddef>

namespace ru::display {
namespace {

constexpr size_t kMaxPreTransparentCallbacks = 8u;

struct PreTransparentList {
    SRWLOCK                                  lock = SRWLOCK_INIT;
    std::atomic<PreTransparentPassCallback>  slots[kMaxPreTransparentCallbacks]{};
    std::atomic<size_t>                      count{0u};

    void Register(PreTransparentPassCallback fn) noexcept {
        if (fn == nullptr) {
            return;
        }
        ru::SrwExclusiveLock guard(lock);
        const size_t n = count.load(std::memory_order_relaxed);
        for (size_t i = 0u; i < n; ++i) {
            if (slots[i].load(std::memory_order_relaxed) == fn) {
                return;
            }
        }
        if (n < kMaxPreTransparentCallbacks) {
            slots[n].store(fn, std::memory_order_release);
            count.store(n + 1u, std::memory_order_release);
        } else {
            log::Error("RenderPipeline: pre-transparent callback capacity (%zu) exceeded.", kMaxPreTransparentCallbacks);
        }
    }

    void Dispatch(void* wr, void* view, void* renderCtx, void* drawViewOutput) const noexcept {
        size_t n = count.load(std::memory_order_acquire);
        if (n > kMaxPreTransparentCallbacks) {
            n = kMaxPreTransparentCallbacks;
        }
        for (size_t i = 0u; i < n; ++i) {
            const PreTransparentPassCallback fn = slots[i].load(std::memory_order_acquire);
            if (fn != nullptr) {
                fn(wr, view, renderCtx, drawViewOutput);
            }
        }
    }
};

std::atomic<bool>                       g_installed{false};
PreTransparentList                      g_beforeRadial{};
PreTransparentList                      g_afterRadial{};
std::atomic<DofPassthroughCallback>     g_dofPassthroughCb{nullptr};
std::atomic<const Stage24Delegate*>     g_stage24Delegate{nullptr};
std::atomic<PreResampleCaptureCallback> g_preResampleCaptureCb{nullptr};

} // namespace

void InstallRenderPipeline() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    log::Debug("RenderPipeline: initialized pass coordination hub.");
}

void RegisterPreTransparentBeforeRadial(PreTransparentPassCallback fn) noexcept {
    g_beforeRadial.Register(fn);
}

void DispatchPreTransparentBeforeRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept {
    g_beforeRadial.Dispatch(worldRenderer, view, renderCtx, drawViewOutput);
}

void RegisterPreTransparentAfterRadial(PreTransparentPassCallback fn) noexcept {
    g_afterRadial.Register(fn);
}

void DispatchPreTransparentAfterRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept {
    g_afterRadial.Dispatch(worldRenderer, view, renderCtx, drawViewOutput);
}

void RegisterDofPassthroughCallback(DofPassthroughCallback fn) noexcept {
    g_dofPassthroughCb.store(fn, std::memory_order_release);
}

void NotifyPipelineDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept {
    const DofPassthroughCallback fn = g_dofPassthroughCb.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(viewIndex, passthrough);
    }
}

void RegisterStage24Delegate(const Stage24Delegate* del) noexcept {
    g_stage24Delegate.store(del, std::memory_order_release);
}

bool IsPipelineStage24FgDeferralActive() noexcept {
    const Stage24Delegate* del = g_stage24Delegate.load(std::memory_order_acquire);
    return (del != nullptr && del->isDeferralActive != nullptr) ? del->isDeferralActive() : false;
}

bool TryPipelineDeferStage24FgTransparent(uintptr_t viewAddr, uintptr_t drawViewOutAddr) noexcept {
    const Stage24Delegate* del = g_stage24Delegate.load(std::memory_order_acquire);
    return (del != nullptr && del->tryDeferFgTransparent != nullptr)
        ? del->tryDeferFgTransparent(viewAddr, drawViewOutAddr)
        : false;
}

bool RunPipelinePreFinalPostHdrMbAndDof(uintptr_t viewAddr, uintptr_t renderCtxAddr) noexcept {
    const Stage24Delegate* del = g_stage24Delegate.load(std::memory_order_acquire);
    return (del != nullptr && del->runPreFinalPostHdrMbAndDof != nullptr)
        ? del->runPreFinalPostHdrMbAndDof(viewAddr, renderCtxAddr)
        : false;
}

void RegisterPreResampleCaptureCallback(PreResampleCaptureCallback fn) noexcept {
    g_preResampleCaptureCb.store(fn, std::memory_order_release);
}

void DispatchPreResampleCapture(
    uintptr_t viewAddr,
    uintptr_t worldRendererAddr,
    uintptr_t renderCtxAddr,
    uint32_t  ldrIdx) noexcept {
    const PreResampleCaptureCallback fn = g_preResampleCaptureCb.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(viewAddr, worldRendererAddr, renderCtxAddr, ldrIdx);
    }
}

} // namespace ru::display
