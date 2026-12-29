// SPDX-License-Identifier: MIT
#include "frostbite/EngineLoadingOptInternal.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/ThreadSlotTable.h"
#include "core/Time.h"

#include <windows.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite::loading_detail {
namespace {

// 1. fb::Thread::sleep (0x1401341F0 -> 0x1401B4060 -> SleepEx(ms, TRUE)) & 11 verified synchronous
//    bundle-load / compartment-flush / boot-init polling loops that sleep 5-100 ms (~15.6 ms OS timer
//    quantum) prior to calling ResourceManager::update (0x140179660) or retrying initialization.
constexpr uintptr_t kAddrThreadSleep         = 0x1401341F0ULL;
constexpr uintptr_t kAddrThreadSleepEnd      = 0x14013420AULL;
constexpr uintptr_t kServerStartSleepRetAddr = 0x1403F5AC1ULL;

constexpr uint8_t kSigThreadSleep[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x8B, 0xC1, 0x48, 0x8D,
    0x4C, 0x24, 0x38, 0x48, 0x89, 0x44, 0x24, 0x38,
};

struct SyncPollCallSite {
    uintptr_t movInsnAddr;
    uintptr_t returnAddr;
    uint8_t   expectedBytes[10];
};

constexpr SyncPollCallSite kSyncPollSites[11] = {
    // Main::initSettings sync bundle load (0x14000AF30..0x14000BD6F)
    {0x14000B590ULL, 0x14000B59AULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x56, 0x8C, 0x12, 0x00}},
    // ResourceManager::flushCompartment (0x140177550..0x140177722)
    {0x1401775B0ULL, 0x1401775BAULL, {0xB9, 0x0A, 0x00, 0x00, 0x00, 0xE8, 0x36, 0xCC, 0xFB, 0xFF}},
    // Client::ctor sync startup/UI bundle load (0x1402752B0..0x140275E16)
    {0x140275C55ULL, 0x140275C5FULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x91, 0xE5, 0xEB, 0xFF}},
    // Client level unload flush (0x140280C10..0x140280D7C)
    {0x140280C43ULL, 0x140280C4DULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xA3, 0x35, 0xEB, 0xFF}},
    // UIBundleManager::cancelAndUnmountPendingBundle (0x14037CCB0..0x14037CD68)
    {0x14037CCF0ULL, 0x14037CCFAULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xF6, 0x74, 0xDB, 0xFF}},
    // Server::ctor sync level load (0x1403EC260..0x1403ECB14)
    {0x1403EC671ULL, 0x1403EC67BULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x75, 0x7B, 0xD4, 0xFF}},
    // UiLoadingScreen pre-load compartment flush (0x1407AD0F0..0x1407AD16D)
    {0x1407AD11FULL, 0x1407AD129ULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xC7, 0x70, 0x98, 0xFF}},
    // UiLoadingScreen %s_UiLoadingSp sync bundle wait (0x1407AD170..0x1407AD304)
    {0x1407AD1E0ULL, 0x1407AD1EAULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x06, 0x70, 0x98, 0xFF}},
    // Main::init PatchFramework poll (0x1400091E0..0x1400097E6)
    {0x140009330ULL, 0x14000933AULL, {0xB9, 0x0A, 0x00, 0x00, 0x00, 0xE8, 0xB6, 0xAE, 0x12, 0x00}},
    // Common::initStreamingPools retry poll (0x1403B6319..0x1403B638C)
    {0x1403B6374ULL, 0x1403B637EULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x72, 0xDE, 0xD7, 0xFF}},
    // Server::start socket retry poll (0x1403F57A0..0x1403F5B95)
    {0x1403F5AB7ULL, kServerStartSleepRetAddr, {0xB9, 0x64, 0x00, 0x00, 0x00, 0xE8, 0x2F, 0xE7, 0xD3, 0xFF}},
};

// 2. FileSuperBundleManager::updateConfig cas.cat SHA-1 index sort replacement.
constexpr uintptr_t kAddrUpdateConfig     = 0x1401906B0ULL;
constexpr uintptr_t kAddrUpdateConfigEnd  = 0x140190F2DULL;
constexpr uintptr_t kAddrCasCatSortMid    = 0x14019099BULL;
constexpr uintptr_t kAddrCasCatSortResume = 0x140190A8EULL;
constexpr uint8_t   kSigCasCatSortMid[12] = {
    0x4C, 0x3B, 0xE0, 0x0F, 0x84, 0xEA, 0x00, 0x00, 0x00, 0x41, 0x8B, 0xDD,
};

ru::NoDestruct<SafetyHookInline> g_threadSleepHook{};
ru::NoDestruct<SafetyHookMid>    g_casCatSortHook{};
std::atomic<uint16_t>            g_verifiedPollSiteMask{0};

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) ThreadPollSlot {
    std::atomic<DWORD>    tid{0u};
    std::atomic<uint32_t> count{0u};
};
#pragma warning(pop)

static_assert(std::atomic<DWORD>::is_always_lock_free);
static_assert(std::is_trivially_destructible_v<ThreadPollSlot>);

ru::ThreadSlotTable<ThreadPollSlot, 8u> g_pollSlots{};
std::atomic<uint32_t>                   g_pollSlotVictimCursor{0u};

bool IsVerifiedSyncBundlePollCaller(uintptr_t retAddr) noexcept {
    const uint16_t mask = g_verifiedPollSiteMask.load(std::memory_order_relaxed);
    if (mask == 0) {
        return false;
    }
    for (size_t i = 0; i < std::size(kSyncPollSites); ++i) {
        if ((mask & static_cast<uint16_t>(1U << i)) != 0 && kSyncPollSites[i].returnAddr == retAddr) {
            return true;
        }
    }
    return false;
}

uint32_t NextSyncPollCountForCurrentThread() noexcept {
    const DWORD tid = GetCurrentThreadId();
    if (ThreadPollSlot* slot = g_pollSlots.Acquire(tid)) {
        return slot->count.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }
    const size_t victimIdx = static_cast<size_t>(g_pollSlotVictimCursor.fetch_add(1U, std::memory_order_relaxed)) & 7ULL;
    g_pollSlots[victimIdx].tid.store(tid, std::memory_order_release);
    return g_pollSlots[victimIdx].count.fetch_add(1U, std::memory_order_relaxed) + 1U;
}

void __fastcall Hooked_ThreadSleep(uint32_t milliseconds) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_engineLoadingOptEnabled.load(std::memory_order_acquire)) {
        const auto retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
        if (IsVerifiedSyncBundlePollCaller(retAddr)) {
            if (retAddr == kServerStartSleepRetAddr) {
                SleepEx(1, TRUE);
                return;
            }
            const uint32_t pollCount = NextSyncPollCountForCurrentThread();
            if ((pollCount & 31U) == 0U) {
                SleepEx(1, TRUE);
            } else {
                SleepEx(0, TRUE);
                if (!SwitchToThread()) {
                    YieldProcessor();
                }
            }
            return;
        }
    }
    if (*g_threadSleepHook) {
        g_threadSleepHook->call<void>(milliseconds);
    }
}

struct CasSha1Pair {
    uintptr_t key;
    uintptr_t val;
};
static_assert(sizeof(CasSha1Pair) == 16u);

int CompareCasSha1(uintptr_t a, uintptr_t b) noexcept {
    uint64_t a0 = 0, b0 = 0, a1 = 0, b1 = 0;
    uint32_t a2 = 0, b2 = 0;
    std::memcpy(&a0, reinterpret_cast<const void*>(a), sizeof(a0));
    std::memcpy(&b0, reinterpret_cast<const void*>(b), sizeof(b0));
    a0 = _byteswap_uint64(a0);
    b0 = _byteswap_uint64(b0);
    if (a0 != b0) {
        return (a0 < b0) ? -1 : 1;
    }
    std::memcpy(&a1, reinterpret_cast<const void*>(a + 8u), sizeof(a1));
    std::memcpy(&b1, reinterpret_cast<const void*>(b + 8u), sizeof(b1));
    a1 = _byteswap_uint64(a1);
    b1 = _byteswap_uint64(b1);
    if (a1 != b1) {
        return (a1 < b1) ? -1 : 1;
    }
    std::memcpy(&a2, reinterpret_cast<const void*>(a + 16u), sizeof(a2));
    std::memcpy(&b2, reinterpret_cast<const void*>(b + 16u), sizeof(b2));
    a2 = _byteswap_ulong(a2);
    b2 = _byteswap_ulong(b2);
    if (a2 != b2) {
        return (a2 < b2) ? -1 : 1;
    }
    return 0;
}

bool PopulateCasSha1EntriesSeh(
    uintptr_t baseBegin,
    size_t count,
    CasSha1Pair* out,
    uint32_t& outMaxCasId) noexcept {
    outMaxCasId = 0u;
    __try {
        uint32_t maxCas = 0u;
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t entryAddr = baseBegin + i * 32u;
            const uint32_t casId = *reinterpret_cast<const uint8_t*>(entryAddr + 0x1Cu);
            if (casId > maxCas) {
                maxCas = casId;
            }
            out[i].key = entryAddr;
            out[i].val = entryAddr;
        }
        outMaxCasId = maxCas;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnCasCatSortMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (!g_engineLoadingOptEnabled.load(std::memory_order_acquire)) {
        return;
    }

    const auto baseBegin = static_cast<uintptr_t>(ctx.r12);
    const auto baseEnd   = static_cast<uintptr_t>(ctx.rax);
    const auto sortedVec = static_cast<uintptr_t>(ctx.r14);
    if (!ru::seh::IsPlausibleUserPtr(baseBegin) ||
        !ru::seh::IsPlausibleUserPtr(baseEnd) ||
        !ru::seh::IsPlausibleUserPtr(sortedVec) ||
        baseEnd <= baseBegin ||
        ((baseEnd - baseBegin) & 0x1FULL) != 0ULL) {
        return;
    }

    const size_t count = static_cast<size_t>((baseEnd - baseBegin) >> 5);
    if (count == 0u || count > (1u << 24)) {
        return;
    }

    uintptr_t vecBegin = 0;
    uintptr_t vecEnd   = 0;
    uintptr_t vecCap   = 0;
    if (!ru::seh::SafeReadPtr(sortedVec + 0x00ULL, vecBegin) ||
        !ru::seh::SafeReadPtr(sortedVec + 0x08ULL, vecEnd) ||
        !ru::seh::SafeReadPtr(sortedVec + 0x10ULL, vecCap) ||
        !ru::seh::IsPlausibleUserPtr(vecBegin) ||
        vecEnd != vecBegin ||
        vecCap < vecBegin ||
        static_cast<size_t>((vecCap - vecBegin) >> 4) < count) {
        return;
    }

    const int64_t freq = ru::time::QpcFreq();
    const int64_t t0 = ru::time::NowQpc();

    auto* out = reinterpret_cast<CasSha1Pair*>(vecBegin);
    uint32_t maxCasId = 0u;
    if (!PopulateCasSha1EntriesSeh(baseBegin, count, out, maxCasId)) {
        return;
    }

    std::sort(out, out + count, [](const CasSha1Pair& lhs, const CasSha1Pair& rhs) noexcept {
        const int cmp = CompareCasSha1(lhs.key, rhs.key);
        if (cmp != 0) {
            return cmp < 0;
        }
        return lhs.key < rhs.key;
    });

    size_t uniqueCount = 1u;
    for (size_t i = 1u; i < count; ++i) {
        if (CompareCasSha1(out[i].key, out[uniqueCount - 1u].key) != 0) {
            out[uniqueCount++] = out[i];
        }
    }

    if (!ru::seh::WriteFieldSafeNoProtect<uintptr_t>(
            sortedVec + 0x08ULL, vecBegin + uniqueCount * sizeof(CasSha1Pair))) {
        return;
    }

    const int64_t t1 = ru::time::NowQpc();
    const double ms = (freq > 0)
                          ? (static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(freq))
                          : 0.0;

    ctx.r13 = maxCasId;
    ctx.rip = kAddrCasCatSortResume;
    log::Debug("EngineLoadingOpt: sorted cas.cat (%zu entries, %zu unique, maxCas=%u) in %.2f ms.",
               count, uniqueCount, maxCasId, ms);
}

} // namespace

bool InstallSyncPollSleepHook(size_t& outValidSites, size_t& outTotalSites) noexcept {
    outTotalSites = std::size(kSyncPollSites);
    uint16_t validPollMask = 0;
    outValidSites = 0;
    for (size_t i = 0; i < std::size(kSyncPollSites); ++i) {
        if (ru::mem::VerifyBytesEqual(kSyncPollSites[i].movInsnAddr, kSyncPollSites[i].expectedBytes, sizeof(kSyncPollSites[i].expectedBytes))) {
            validPollMask = static_cast<uint16_t>(validPollMask | static_cast<uint16_t>(1U << i));
            ++outValidSites;
        }
    }
    g_verifiedPollSiteMask.store(validPollMask, std::memory_order_release);

    if (validPollMask == 0) {
        log::Warn("EngineLoadingOpt: Thread::sleep or sync-poll signature mismatch (sites=%zu/%zu); skipping poll speedup.", outValidSites, outTotalSites);
        return false;
    }

    ru::hooks::HookTransaction txB;
    txB.SetDrainCounter(&g_activeHookCalls, 200);
    if (txB.AddInlineVerified(g_threadSleepHook, kAddrThreadSleep, kAddrThreadSleepEnd, kSigThreadSleep, sizeof(kSigThreadSleep), reinterpret_cast<void*>(&Hooked_ThreadSleep), "EngineLoadingOpt(Thread::sleep)", true)) {
        txB.Commit();
        return true;
    }
    log::Warn("EngineLoadingOpt: Failed to hook Thread::sleep at 0x%llX.", static_cast<unsigned long long>(kAddrThreadSleep));
    return false;
}

bool InstallCasCatSortHook() noexcept {
    ru::hooks::HookTransaction txCat;
    txCat.SetDrainCounter(&g_activeHookCalls, 200);
    if (txCat.AddMidInFunctionVerified(g_casCatSortHook, kAddrCasCatSortMid, kAddrUpdateConfig, kAddrUpdateConfigEnd, kSigCasCatSortMid, sizeof(kSigCasCatSortMid), &OnCasCatSortMid, "EngineLoadingOpt(cas.cat O(N log N) sort)")) {
        txCat.Commit();
        log::Debug("EngineLoadingOpt: O(N log N) cas.cat SHA-1 index sort armed at 0x%llX.", static_cast<unsigned long long>(kAddrCasCatSortMid));
        return true;
    }
    txCat.Rollback();
    log::Warn("EngineLoadingOpt: cas.cat sort hook verification failed; rolled back.");
    return false;
}

} // namespace ru::frostbite::loading_detail
