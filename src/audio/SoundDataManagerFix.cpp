// SPDX-License-Identifier: MIT
#include "audio/SoundDataManagerFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Singletons.h"
#include "frostbite/BlueprintPatcher.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::audio {
namespace {

ru::NoDestruct<SafetyHookMid> g_soundDataMgrPostUpdateHook{};
ru::NoDestruct<SafetyHookMid> g_waveCacheLruMinHook{};
ru::NoDestruct<SafetyHookMid> g_waveCacheBudgetHook{};
ru::NoDestruct<SafetyHookMid> g_musicManagerDtorWaitHook{};
ru::NoDestruct<SafetyHookMid> g_audioCoreShutdownWaitHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_soundDataMgrPostUpdateHook)>);

ru::hooks::StripedCallCounter g_activeHookCalls{};

std::atomic<bool> g_installed{false};
std::atomic<bool> g_primeChunkVerified{false};
std::atomic<bool> g_pendingUiWavePrime{false};

// Verified SoundDataManager & SoundWaveAsset ABI for UI_Playback Priority-7 async pre-priming (NFS14.exe v1.4.0.0 x64):
// - UI waves (audio/ui/fe/ui_wave_*) use SoundDataPolicy '_CompatWave_' (RequestBehavior=Explicit,
//   ReleaseBehavior=Bundle), so Frostbite skips pre-loading them on HP2 mount and starves Priority-2
//   SamplerNode requests behind world/texture/mesh CAS I/O for the first 4-5 seconds in Hideout.
// - Must use Priority 7 (NOT 8): Priority 8 sets Bit 0 (0x01) on chunkEntry+0x28, which blocks
//   SoundDataManager bundle-mount barrier (0x141089360 case 2 @ 0x1410898FC) against ResourceManager
//   Shard 0 State 18 (0x140171BE0) and triggers mode=2 superbundle probing (0x14017DE50) if *0x141CC2BE0 != 0.
//   Priority 7 still gets promoted to ResourceManager Shard 1's high-priority queue (+0x1A8) via 0x1401793E0
//   and receives the burst bypass at 0x14108D762 without joining the synchronous bundle barrier.
constexpr uint32_t  kUiWavePrimePriority             = 7u;
constexpr uintptr_t kGlobalSoundDataManagerPtr       = 0x141DF3EB8ULL;
constexpr uintptr_t kGlobalResourceMgrSuppressPtr    = 0x141CBCDBCULL; // uint32_t read by 0x140179140
constexpr uintptr_t kAddrSoundDataMgrPrimeChunk      = 0x141088400ULL; // .pdata 0x141088400..0x141088585
constexpr uintptr_t kAddrSoundDataMgrPrimeChunkEnd   = 0x141088585ULL;
constexpr uintptr_t kAddrSoundDataMgrUpdateBegin     = 0x14108CEB0ULL; // .pdata 0x14108CEB0..0x14108D907
constexpr uintptr_t kAddrSoundDataMgrUpdateEnd       = 0x14108D907ULL;
constexpr uintptr_t kAddrSoundDataMgrPostUpdateHook  = 0x14108D8CDULL; // post-unlock `mov rcx,[rbp+0x98]; xor rcx,rsp`
// Verified SoundDataManager::update WaveCache LRU & budget sites (.pdata 0x14108CEB0..0x14108D907):
// - 0x14108D35D (27B clear to 0x14108D378): unsigned 8-bit min(r12b, wave->lruGen) inverts LRU into LIFO after 255 epoch wraps.
// - 0x14108D5E2 (29B clear to 0x14108D5FF): unsigned `budget - used` underflows to 0xFFFFxxxx when used > budget, skipping eviction.
constexpr uintptr_t kAddrWaveCacheLruMinSite         = 0x14108D35DULL;
constexpr uintptr_t kAddrWaveCacheLruMinResume       = 0x14108D372ULL;
constexpr uintptr_t kAddrWaveCacheBudgetSite         = 0x14108D5E2ULL;
constexpr uintptr_t kAddrWaveCacheBudgetNoEvict      = 0x14108D5F2ULL;
constexpr uintptr_t kAddrWaveCacheBudgetEvict        = 0x14108D5FFULL;
constexpr uint8_t kExpectedWaveCacheLruMin[21] = {
    0x41, 0x0F, 0xB6, 0x55, 0x26, // movzx edx, byte ptr [r13 + 0x26]
    0x8B, 0xCA,                   // mov ecx, edx
    0x41, 0x0F, 0xB6, 0xC4,       // movzx eax, r12b
    0x44, 0x3A, 0xE2,             // cmp r12b, dl
    0x0F, 0x42, 0xC8,             // cmovb ecx, eax
    0x44, 0x0F, 0xB6, 0xE1,       // movzx r12d, cl
};
constexpr uint8_t kExpectedWaveCacheBudget[16] = {
    0x8B, 0x8E, 0x50, 0x03, 0x00, 0x00, // mov ecx, dword ptr [rsi + 0x350]
    0x2B, 0x8E, 0x58, 0x03, 0x00, 0x00, // sub ecx, dword ptr [rsi + 0x358]
    0x3B, 0xCF,                         // cmp ecx, edi
    0x72, 0x0D,                         // jb 0x14108d5ff
};
constexpr uintptr_t kVtableSoundEntityData           = 0x14176CBD0ULL;
constexpr uintptr_t kVtableSoundPatchConfigAsset     = 0x141777840ULL;
constexpr uintptr_t kVtableAudioGraphAssetParamCfg   = 0x141776350ULL;
constexpr uintptr_t kVtableSoundWaveAsset            = 0x1417776C8ULL;

constexpr size_t    kOffPrefabBlueprintObjects       = 0x40ULL;  // PrefabBlueprint::Objects
constexpr size_t    kOffSoundEntitySound             = 0x18ULL;  // SoundEntityData::Sound
constexpr size_t    kOffSoundPatchCfgParamConfigs    = 0x48ULL;  // SoundPatchConfigurationAsset::ParameterConfigs
constexpr size_t    kOffAudioGraphAssetParamAsset    = 0x18ULL;  // AudioGraphAssetParameterConfigData::Asset
constexpr size_t    kOffAssetName                    = 0x10ULL;  // Asset::Name
constexpr size_t    kOffSoundDataAssetChunks         = 0x18ULL;  // SoundDataAsset::Chunks
constexpr size_t    kSoundDataChunkStride            = 0x14ULL;  // 16B Guid + uint32_t ChunkSize
constexpr size_t    kOffSoundDataChunkSize           = 0x10ULL;
constexpr size_t    kOffSoundDataMgrAssetBuckets     = 0x68ULL;  // SoundDataManager + 0x60 hash table buckets ptr
constexpr size_t    kOffSoundDataMgrAssetBucketCnt   = 0x70ULL;  // SoundDataManager + 0x60 bucket count (uint32_t)
constexpr size_t    kOffSoundDataMgrAssetNodeWave    = 0x10ULL;  // Bucket node SoundWaveAsset*
constexpr size_t    kOffSoundDataMgrAssetNodeNext    = 0x48ULL;  // Bucket chain next node* (0x1410894C1)
constexpr size_t    kOffSoundDataMgrSuppressCnt      = 0x36CULL; // SoundDataManager::m_suppressPrimeCount

constexpr uint8_t kExpectedSoundDataMgrPrimeChunk[16] = {
    0x40, 0x57, 0x41, 0x54, 0x41, 0x57, 0x48, 0x83,
    0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE,
};
constexpr uint8_t kExpectedSoundDataMgrPostUpdate[10] = {
    0x48, 0x8B, 0x8D, 0x98, 0x00, 0x00, 0x00, 0x48,
    0x33, 0xCC,
};

using FnSoundDataMgrPrimeChunk = uint8_t(__fastcall*)(
    void* soundDataMgr,
    const void* soundDataAsset,
    const void* soundDataChunk,
    uint32_t chunkSize,
    int32_t priority,
    int32_t target,
    int8_t allowEvict,
    uint8_t flag8);

constexpr bool IsPlausibleUserAddr(uintptr_t addr) noexcept {
    return ru::seh::IsPlausibleUserPtr(addr);
}

struct UiWavePrimeList {
    uintptr_t waves[128]{};
    uint32_t  waveCount = 0;

    void AddUnique(uintptr_t waveAddr) noexcept {
        if (!IsPlausibleUserAddr(waveAddr)) {
            return;
        }
        for (uint32_t i = 0; i < waveCount; ++i) {
            if (waves[i] == waveAddr) {
                return;
            }
        }
        if (waveCount < 128u) {
            waves[waveCount++] = waveAddr;
        }
    }
};

void CollectUiPlaybackWavesSeh(uintptr_t bpAddr, UiWavePrimeList& outList) noexcept {
    if (!IsPlausibleUserAddr(bpAddr)) {
        return;
    }
    __try {
        const uintptr_t objectsArr = *reinterpret_cast<const uintptr_t*>(bpAddr + kOffPrefabBlueprintObjects);
        if (!IsPlausibleUserAddr(objectsArr)) {
            return;
        }
        const int32_t objCount = *reinterpret_cast<const int32_t*>(objectsArr - sizeof(int32_t));
        if (objCount <= 0 || objCount > 512) {
            return;
        }
        const auto* objects = reinterpret_cast<const uintptr_t*>(objectsArr);
        for (int32_t i = 0; i < objCount; ++i) {
            const uintptr_t obj = objects[i];
            if (!IsPlausibleUserAddr(obj)) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(obj) != kVtableSoundEntityData) {
                continue;
            }
            const uintptr_t soundAsset = *reinterpret_cast<const uintptr_t*>(obj + kOffSoundEntitySound);
            if (!IsPlausibleUserAddr(soundAsset)) {
                continue;
            }
            const uintptr_t soundVft = *reinterpret_cast<const uintptr_t*>(soundAsset);
            if (soundVft == kVtableSoundWaveAsset) {
                outList.AddUnique(soundAsset);
                continue;
            }
            if (soundVft != kVtableSoundPatchConfigAsset) {
                continue;
            }
            const uintptr_t paramCfgsArr =
                *reinterpret_cast<const uintptr_t*>(soundAsset + kOffSoundPatchCfgParamConfigs);
            if (!IsPlausibleUserAddr(paramCfgsArr)) {
                continue;
            }
            const int32_t cfgCount = *reinterpret_cast<const int32_t*>(paramCfgsArr - sizeof(int32_t));
            if (cfgCount <= 0 || cfgCount > 64) {
                continue;
            }
            const auto* cfgs = reinterpret_cast<const uintptr_t*>(paramCfgsArr);
            for (int32_t j = 0; j < cfgCount; ++j) {
                const uintptr_t cfg = cfgs[j];
                if (!IsPlausibleUserAddr(cfg) ||
                    *reinterpret_cast<const uintptr_t*>(cfg) != kVtableAudioGraphAssetParamCfg) {
                    continue;
                }
                const uintptr_t wave = *reinterpret_cast<const uintptr_t*>(cfg + kOffAudioGraphAssetParamAsset);
                if (IsPlausibleUserAddr(wave) &&
                    *reinterpret_cast<const uintptr_t*>(wave) == kVtableSoundWaveAsset) {
                    outList.AddUnique(wave);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void PrimeWaveChunksSeh(
    void* soundDataMgr,
    uintptr_t waveAddr,
    uint32_t& ioPrimedChunks,
    uint32_t& ioSkippedChunks,
    bool& outPrimedWave) noexcept {
    outPrimedWave = false;
    if (!soundDataMgr || !IsPlausibleUserAddr(waveAddr)) {
        return;
    }
    auto primeChunk = reinterpret_cast<FnSoundDataMgrPrimeChunk>(kAddrSoundDataMgrPrimeChunk);
    __try {
        if (*reinterpret_cast<const uintptr_t*>(waveAddr) != kVtableSoundWaveAsset) {
            return;
        }
        const uintptr_t chunksArr = *reinterpret_cast<const uintptr_t*>(waveAddr + kOffSoundDataAssetChunks);
        if (!IsPlausibleUserAddr(chunksArr)) {
            return;
        }
        const int32_t chunkCount = *reinterpret_cast<const int32_t*>(chunksArr - sizeof(int32_t));
        if (chunkCount <= 0 || chunkCount > 16) {
            return;
        }
        for (int32_t c = 0; c < chunkCount; ++c) {
            const uintptr_t chunkPtr = chunksArr + static_cast<size_t>(c) * kSoundDataChunkStride;
            const uint32_t chunkSize = *reinterpret_cast<const uint32_t*>(chunkPtr + kOffSoundDataChunkSize);
            if (chunkSize == 0u || chunkSize > (16u * 1024u * 1024u)) {
                continue;
            }
            const uint8_t accepted = primeChunk(
                soundDataMgr,
                reinterpret_cast<const void*>(waveAddr),
                reinterpret_cast<const void*>(chunkPtr),
                chunkSize,
                static_cast<int32_t>(kUiWavePrimePriority),
                1,
                0,
                0);
            if (accepted != 0u) {
                ++ioPrimedChunks;
                outPrimedWave = true;
            } else {
                ++ioSkippedChunks;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void CollectMountedUiWavesSeh(uintptr_t soundDataMgrAddr, UiWavePrimeList& outList) noexcept {
    if (!IsPlausibleUserAddr(soundDataMgrAddr)) {
        return;
    }
    __try {
        const uintptr_t bucketsArr =
            *reinterpret_cast<const uintptr_t*>(soundDataMgrAddr + kOffSoundDataMgrAssetBuckets);
        const uint32_t bucketCount =
            *reinterpret_cast<const uint32_t*>(soundDataMgrAddr + kOffSoundDataMgrAssetBucketCnt);
        if (!IsPlausibleUserAddr(bucketsArr) || bucketCount == 0u || bucketCount > 4096u) {
            return;
        }
        const auto* buckets = reinterpret_cast<const uintptr_t*>(bucketsArr);
        for (uint32_t bi = 0; bi < bucketCount; ++bi) {
            uintptr_t node = buckets[bi];
            for (uint32_t guard = 0; IsPlausibleUserAddr(node) && guard < 64u; ++guard) {
                const uintptr_t wave = *reinterpret_cast<const uintptr_t*>(node + kOffSoundDataMgrAssetNodeWave);
                if (IsPlausibleUserAddr(wave) &&
                    *reinterpret_cast<const uintptr_t*>(wave) == kVtableSoundWaveAsset) {
                    const uintptr_t nameAddr = *reinterpret_cast<const uintptr_t*>(wave + kOffAssetName);
                    if (IsPlausibleUserAddr(nameAddr)) {
                        const auto* namePtr = reinterpret_cast<const char*>(nameAddr);
                        if (_strnicmp(namePtr, "Audio/UI/", 9) == 0) {
                            outList.AddUnique(wave);
                        }
                    }
                }
                node = *reinterpret_cast<const uintptr_t*>(node + kOffSoundDataMgrAssetNodeNext);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ReadSoundDataMgrIdleForPrimeSeh(uintptr_t soundDataMgrAddr) noexcept {
    if (!IsPlausibleUserAddr(soundDataMgrAddr)) {
        return false;
    }
    __try {
        const uint32_t sdmSuppress =
            *reinterpret_cast<const uint32_t*>(soundDataMgrAddr + kOffSoundDataMgrSuppressCnt);
        const uint32_t rmSuppress = *reinterpret_cast<const uint32_t*>(kGlobalResourceMgrSuppressPtr);
        return (sdmSuppress == 0u) && (rmSuppress == 0u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnSoundDataMgrPostUpdate(SafetyHookContext& ctx) {
    if (!g_pendingUiWavePrime.load(std::memory_order_relaxed)) {
        return;
    }
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!g_installed.load(std::memory_order_acquire) ||
        !g_primeChunkVerified.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t soundDataMgrAddr = ctx.rsi;
    if (!IsPlausibleUserAddr(soundDataMgrAddr) || !ReadSoundDataMgrIdleForPrimeSeh(soundDataMgrAddr)) {
        return;
    }
    if (!g_pendingUiWavePrime.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    UiWavePrimeList waveList{};
    CollectMountedUiWavesSeh(soundDataMgrAddr, waveList);
    if (waveList.waveCount == 0u) {
        return;
    }

    uint32_t primedChunks  = 0;
    uint32_t skippedChunks = 0;
    uint32_t primedWaves   = 0;
    for (uint32_t i = 0; i < waveList.waveCount; ++i) {
        bool waveOk = false;
        PrimeWaveChunksSeh(
            reinterpret_cast<void*>(soundDataMgrAddr),
            waveList.waves[i],
            primedChunks,
            skippedChunks,
            waveOk);
        if (waveOk) {
            ++primedWaves;
        }
    }

    if (primedChunks > 0u) {
        if (skippedChunks > 0u) {
            log::Debug(
                "SoundDataManagerFix: deferred-primed %u UI SoundWave chunk(s) across %u wave(s) at Priority %u (skipped=%u).",
                primedChunks,
                primedWaves,
                kUiWavePrimePriority,
                skippedChunks);
        } else {
            log::Debug(
                "SoundDataManagerFix: deferred-primed %u UI SoundWave chunk(s) across %u wave(s) at Priority %u.",
                primedChunks,
                primedWaves,
                kUiWavePrimePriority);
        }
    }
}

void OnPreInstantiateUiAudioBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (!dataBusPtr || !rawAssetName ||
        !g_installed.load(std::memory_order_acquire) ||
        !g_primeChunkVerified.load(std::memory_order_acquire)) {
        return;
    }
    if (_stricmp(rawAssetName, "Audio/UI/UI_Playback") != 0) {
        return;
    }

    uintptr_t soundDataMgrAddr = 0;
    if (!seh::SafeReadPtr(kGlobalSoundDataManagerPtr, soundDataMgrAddr) ||
        !IsPlausibleUserAddr(soundDataMgrAddr)) {
        return;
    }

    UiWavePrimeList waveList{};
    CollectUiPlaybackWavesSeh(reinterpret_cast<uintptr_t>(dataBusPtr), waveList);
    if (waveList.waveCount == 0u) {
        return;
    }

    uint32_t primedChunks  = 0;
    uint32_t skippedChunks = 0;
    uint32_t primedWaves   = 0;
    for (uint32_t i = 0; i < waveList.waveCount; ++i) {
        bool waveOk = false;
        PrimeWaveChunksSeh(
            reinterpret_cast<void*>(soundDataMgrAddr),
            waveList.waves[i],
            primedChunks,
            skippedChunks,
            waveOk);
        if (waveOk) {
            ++primedWaves;
        }
    }

    if (skippedChunks > 0u) {
        g_pendingUiWavePrime.store(true, std::memory_order_release);
    }

    if (primedChunks > 0u) {
        if (skippedChunks > 0u) {
            log::Debug(
                "SoundDataManagerFix: pre-primed %u UI SoundWave chunk(s) across %u wave(s) from '%s' at Priority %u (skipped=%u).",
                primedChunks,
                primedWaves,
                rawAssetName,
                kUiWavePrimePriority,
                skippedChunks);
        } else {
            log::Debug(
                "SoundDataManagerFix: pre-primed %u UI SoundWave chunk(s) across %u wave(s) from '%s' at Priority %u.",
                primedChunks,
                primedWaves,
                rawAssetName,
                kUiWavePrimePriority);
        }
    } else if (skippedChunks > 0u) {
        log::Debug(
            "SoundDataManagerFix: skipped %u UI SoundWave chunk(s) from '%s' at Priority %u (bundle load barrier active; deferred post-update prime armed).",
            skippedChunks,
            rawAssetName,
            kUiWavePrimePriority);
    }
}

// ============================================================================
// Audio Shutdown Hang Fixes (MusicManager::~MusicManager & AudioCore::System::shutdown)
// ============================================================================
// - MusicManager::~MusicManager (.pdata 0x14105C750..0x14105C969) spins indefinitely at 0x14105C850
//   waiting on pending track-load requests ([rbp+0xC0]) even though ResourceManager::update no
//   longer pumps during shutdown. Cap wait to 3000 ms (polling every 100 ms) and resume cleanly at
//   0x14105C86A (which frees the remaining list nodes).
// - EA::Audio::Core::System::shutdown (.pdata 0x140FF39A0..0x140FF3C6A) spins indefinitely at
//   0x140FF3AE0 waiting for mix-thread m_state == 2 (e.g. if a USB/BT audio endpoint disconnects
//   at exit). When process shutdown ([0x141A7A134] != 0) exceeds 3000 ms, jump to epilogue
//   0x140FF3C57 (nulling g_audioCoreSystem and leaking internal mixer buffers to OS teardown
//   rather than freeing them under a stalled mix thread).
constexpr uintptr_t kGlobalAudioShutdownFlag        = ru::frostbite::kGlobalGameShutdownFlag;
constexpr uintptr_t kAddrMusicManagerDtorStart      = 0x14105C750ULL;
constexpr uintptr_t kAddrMusicManagerDtorEnd        = 0x14105C969ULL;
constexpr uintptr_t kAddrMusicManagerWaitSite       = 0x14105C850ULL;
constexpr uintptr_t kAddrMusicManagerWaitCall       = 0x14105C855ULL;
constexpr uintptr_t kAddrMusicManagerWaitBreak      = 0x14105C86AULL;

constexpr uintptr_t kAddrAudioCoreShutdownStart     = 0x140FF39A0ULL;
constexpr uintptr_t kAddrAudioCoreShutdownEnd       = 0x140FF3C6AULL;
constexpr uintptr_t kAddrAudioCoreShutdownWaitSite  = 0x140FF3AE0ULL;
constexpr uintptr_t kAddrAudioCoreShutdownEpilogue  = 0x140FF3C57ULL;

constexpr ULONGLONG kAudioShutdownWaitTimeoutMs     = 3000ULL;

SRWLOCK   g_audioShutdownWaitLock = SRWLOCK_INIT;
uintptr_t g_musicDtorWaitSelf     = 0ULL;
ULONGLONG g_musicDtorWaitStartMs  = 0ULL;
ULONGLONG g_musicDtorWaitLastMs   = 0ULL;
uintptr_t g_audioShutWaitSelf     = 0ULL;
ULONGLONG g_audioShutWaitStartMs  = 0ULL;
ULONGLONG g_audioShutWaitLastMs   = 0ULL;

void OnMusicManagerDtorWaitMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const ULONGLONG nowMs = GetTickCount64();
    bool timedOut = false;

    AcquireSRWLockExclusive(&g_audioShutdownWaitLock);
    if (g_musicDtorWaitSelf != ctx.rbp ||
        g_musicDtorWaitStartMs == 0ULL ||
        (nowMs > g_musicDtorWaitLastMs && (nowMs - g_musicDtorWaitLastMs) > 5000ULL)) {
        g_musicDtorWaitSelf    = ctx.rbp;
        g_musicDtorWaitStartMs = nowMs;
    }
    g_musicDtorWaitLastMs = nowMs;
    if (nowMs >= g_musicDtorWaitStartMs &&
        (nowMs - g_musicDtorWaitStartMs) >= kAudioShutdownWaitTimeoutMs) {
        timedOut = true;
        g_musicDtorWaitSelf    = 0ULL;
        g_musicDtorWaitStartMs = 0ULL;
        g_musicDtorWaitLastMs  = 0ULL;
    }
    ReleaseSRWLockExclusive(&g_audioShutdownWaitLock);

    if (timedOut) {
        log::Warn("SoundDataManagerFix: MusicManager::~MusicManager pending track-load wait exceeded %llu ms; breaking cleanly.",
                  static_cast<unsigned long long>(kAudioShutdownWaitTimeoutMs));
        ctx.rip = kAddrMusicManagerWaitBreak;
        return;
    }
    ctx.rcx = 100ULL;
    ctx.rip = kAddrMusicManagerWaitCall;
}

void OnAudioCoreShutdownWaitMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint8_t shutdownFlag = 0u;
    if (!ru::seh::SafeReadU8(kGlobalAudioShutdownFlag, shutdownFlag) || shutdownFlag == 0u) {
        return;
    }
    const ULONGLONG nowMs = GetTickCount64();
    bool timedOut = false;

    AcquireSRWLockExclusive(&g_audioShutdownWaitLock);
    if (g_audioShutWaitSelf != ctx.rbx ||
        g_audioShutWaitStartMs == 0ULL ||
        (nowMs > g_audioShutWaitLastMs && (nowMs - g_audioShutWaitLastMs) > 5000ULL)) {
        g_audioShutWaitSelf    = ctx.rbx;
        g_audioShutWaitStartMs = nowMs;
    }
    g_audioShutWaitLastMs = nowMs;
    if (nowMs >= g_audioShutWaitStartMs &&
        (nowMs - g_audioShutWaitStartMs) >= kAudioShutdownWaitTimeoutMs) {
        timedOut = true;
        g_audioShutWaitSelf    = 0ULL;
        g_audioShutWaitStartMs = 0ULL;
        g_audioShutWaitLastMs  = 0ULL;
    }
    ReleaseSRWLockExclusive(&g_audioShutdownWaitLock);

    if (timedOut) {
        log::Warn("SoundDataManagerFix: AudioCore::System::shutdown stalled waiting for mix thread after %llu ms; exiting cleanly.",
                  static_cast<unsigned long long>(kAudioShutdownWaitTimeoutMs));
        ctx.rip = kAddrAudioCoreShutdownEpilogue;
    }
}

void InstallAudioShutdownHangFixes() {
    static constexpr uint8_t kSigMusicWait[10] = {
        0xB9, 0xE8, 0x03, 0x00, 0x00, // mov ecx, 0x3e8
        0xE8, 0x96, 0x79, 0x0D, 0xFF, // call Sleep
    };
    static constexpr uint8_t kSigMusicBreak[7] = {
        0x4C, 0x8D, 0xB5, 0x40, 0x01, 0x00, 0x00, // lea r14, [rbp + 0x140]
    };
    static constexpr uint8_t kSigAudioShutWait[14] = {
        0x48, 0x8D, 0x4C, 0x24, 0x58,                   // lea rcx, [rsp + 0x58]
        0x48, 0xC7, 0x44, 0x24, 0x58, 0x01, 0x00, 0x00, 0x00, // mov qword ptr [rsp + 0x58], 1
    };
    static constexpr uint8_t kSigAudioShutEpilogue[11] = {
        0x48, 0xC7, 0x05, 0x5E, 0xE6, 0xDF, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    bool musicOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrMusicManagerWaitSite, kAddrMusicManagerDtorStart, kAddrMusicManagerDtorEnd, "MusicManager::~MusicManager", true) &&
        mem::IsMemoryReadable(kAddrMusicManagerWaitBreak, sizeof(kSigMusicBreak)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrMusicManagerWaitBreak), kSigMusicBreak, sizeof(kSigMusicBreak)) == 0) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_musicManagerDtorWaitHook,
                kAddrMusicManagerWaitSite,
                kSigMusicWait,
                sizeof(kSigMusicWait),
                &OnMusicManagerDtorWaitMid,
                "MusicManager::~MusicManager bounded wait")) {
            tx.Commit();
            musicOk = true;
        } else {
            tx.Rollback();
        }
    }

    bool audioCoreOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrAudioCoreShutdownWaitSite, kAddrAudioCoreShutdownStart, kAddrAudioCoreShutdownEnd, "AudioCore::System::shutdown", true) &&
        mem::IsMemoryReadable(kAddrAudioCoreShutdownEpilogue, sizeof(kSigAudioShutEpilogue)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrAudioCoreShutdownEpilogue), kSigAudioShutEpilogue, sizeof(kSigAudioShutEpilogue)) == 0) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_audioCoreShutdownWaitHook,
                kAddrAudioCoreShutdownWaitSite,
                kSigAudioShutWait,
                sizeof(kSigAudioShutWait),
                &OnAudioCoreShutdownWaitMid,
                "AudioCore::System::shutdown bounded wait")) {
            tx.Commit();
            audioCoreOk = true;
        } else {
            tx.Rollback();
        }
    }

    log::Debug("SoundDataManagerFix: shutdown hang guards installed (MusicManagerDtor=%d, AudioCoreShutdown=%d).",
              musicOk ? 1 : 0, audioCoreOk ? 1 : 0);
}

void OnWaveCacheLruMinMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint8_t waveGen  = 0u;
    uint8_t evictGen = 0u;
    if (!ru::seh::SafeReadU8(ctx.r13 + 0x26ULL, waveGen) ||
        !ru::seh::SafeReadU8(ctx.rsi + 0x372ULL, evictGen)) {
        return;
    }

    // Vanilla initializes r12 = 0x000000FF (bit 16 == 0) before the wave scan and only reads r12b
    // at 0x14108D624. Bit 16 distinguishes "first candidate seen" from an unvisited initial 0xFF.
    const bool hasBest     = (ctx.r12 & 0x10000ULL) != 0ULL;
    const uint8_t bestGen  = static_cast<uint8_t>(ctx.r12 & 0xFFULL);
    const uint8_t distNew  = static_cast<uint8_t>(waveGen - evictGen);
    const uint8_t distBest = static_cast<uint8_t>(bestGen - evictGen);
    if (!hasBest || distNew < distBest) {
        ctx.r12 = 0x10000ULL | static_cast<uint64_t>(waveGen);
    }

    ctx.rdx = static_cast<uint64_t>(waveGen);
    ctx.rip = kAddrWaveCacheLruMinResume;
}

void OnWaveCacheBudgetMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint32_t budget = 0u;
    uint32_t used   = 0u;
    if (!ru::seh::SafeReadU32(ctx.rsi + 0x350ULL, budget) ||
        !ru::seh::SafeReadU32(ctx.rsi + 0x358ULL, used) ||
        used < budget) {
        return;
    }

    // Saturate (budget - used) to 0 instead of letting unsigned subtraction underflow to 0xFFFFxxxx.
    ctx.rip = (static_cast<uint32_t>(ctx.rdi) > 0u) ? kAddrWaveCacheBudgetEvict : kAddrWaveCacheBudgetNoEvict;
}

void InstallSoundDataWaveCacheLruFixes() {
    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrWaveCacheLruMinSite,
            kAddrSoundDataMgrUpdateBegin,
            kAddrSoundDataMgrUpdateEnd,
            "SoundDataManager::update",
            true)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (tx.AddMidVerified(
            g_waveCacheLruMinHook,
            kAddrWaveCacheLruMinSite,
            kExpectedWaveCacheLruMin,
            sizeof(kExpectedWaveCacheLruMin),
            &OnWaveCacheLruMinMid,
            "SoundDataManager::waveCacheLruMin") &&
        tx.AddMidVerified(
            g_waveCacheBudgetHook,
            kAddrWaveCacheBudgetSite,
            kExpectedWaveCacheBudget,
            sizeof(kExpectedWaveCacheBudget),
            &OnWaveCacheBudgetMid,
            "SoundDataManager::waveCacheBudget")) {
        tx.Commit();
        log::Debug("SoundDataManagerFix: SoundDataManager WaveCache 8-bit LRU wrap & budget underflow guards installed.");
    } else {
        tx.Rollback();
        log::Warn("SoundDataManagerFix: SoundDataManager WaveCache LRU/budget verification failed; rolled back.");
    }
}

void InstallUiPlaybackChunkPrePrime() {
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrSoundDataMgrPrimeChunk, kAddrSoundDataMgrPrimeChunk, kAddrSoundDataMgrPrimeChunkEnd, "SoundDataManagerFix", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrSoundDataMgrPrimeChunk,
            kExpectedSoundDataMgrPrimeChunk,
            sizeof(kExpectedSoundDataMgrPrimeChunk),
            "SoundDataManager::primeChunk")) {
        log::Warn("SoundDataManagerFix: SoundDataManager::primeChunk verification failed; skipping UI wave pre-priming.");
        return;
    }

    if (ru::hooks::VerifyFunctionPdataContaining(kAddrSoundDataMgrPostUpdateHook, kAddrSoundDataMgrUpdateBegin, kAddrSoundDataMgrUpdateEnd, "SoundDataManagerFix", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_soundDataMgrPostUpdateHook,
                kAddrSoundDataMgrPostUpdateHook,
                kExpectedSoundDataMgrPostUpdate,
                sizeof(kExpectedSoundDataMgrPostUpdate),
                &OnSoundDataMgrPostUpdate,
                "SoundDataManager::postUpdate")) {
            tx.Commit();
        } else {
            tx.Rollback();
            log::Warn("SoundDataManagerFix: deferred SoundDataManager::postUpdate hook failed verification; direct pre-priming only.");
        }
    } else {
        log::Warn("SoundDataManagerFix: SoundDataManager::update .pdata bounds mismatch; direct pre-priming only.");
    }

    g_primeChunkVerified.store(true, std::memory_order_release);
    frostbite::RegisterPreInstantiateCallback(&OnPreInstantiateUiAudioBlueprint);
    frostbite::InstallBlueprintPatcher();
}

} // namespace

void InstallSoundDataManagerFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    try {
        InstallAudioShutdownHangFixes();
        InstallSoundDataWaveCacheLruFixes();
        InstallUiPlaybackChunkPrePrime();
    } catch (...) {
        log::Error("SoundDataManagerFix: unexpected exception during install.");
    }
}

} // namespace ru::audio
