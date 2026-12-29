// SPDX-License-Identifier: MIT
#include "gameplay/SinglePlayerPauseAudio.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/EngineAddresses.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::gameplay::pause_audio {
namespace {

// MixManager & AudioCore voice pause subsystem
constexpr uintptr_t kGlobalSoundSystemPtr          = ru::frostbite::kGlobalSoundSystem; // SoundSystem*
constexpr uintptr_t kGlobalMixManagerPtr           = 0x141DF2C28ULL; // MixManager*
constexpr uintptr_t kVtablePau0Plugin              = 0x14171DD50ULL; // 'Pau0' plugin vtable
constexpr uintptr_t kAddrMixManagerSetPaused       = 0x141080C70ULL; // void __fastcall MixManager::setPaused(MixManager*, MixGroup*, bool)
constexpr uintptr_t kAddrMixManagerSetPausedEnd    = 0x141080D38ULL;
constexpr uintptr_t kAddrMutexLock                 = ru::frostbite::kAddrMutexLock; // EnterCriticalSection thunk
constexpr uintptr_t kAddrMutexUnlock               = ru::frostbite::kAddrMutexUnlock; // LeaveCriticalSection thunk
constexpr uintptr_t kAddrUpdateGraphVoices         = 0x141077CF0ULL; // SoundGraphVoiceUpdater::update(graphRunner*)
constexpr uintptr_t kAddrUpdateGraphVoicesEnd      = 0x141077D03ULL;
constexpr uintptr_t kAddrAudioCoreAllocCmd         = 0x140FF2AB0ULL; // void* __fastcall AudioCoreAllocCmd(audioCoreSys*, uint32 bytes)
constexpr uintptr_t kAddrAudioCoreAllocCmdEnd      = 0x140FF2C02ULL;
constexpr uintptr_t kAddrAudioVoiceSetPauseState   = 0x140FF63B0ULL; // void __fastcall AudioCore::Voice::setPauseState(voice*, int32 state)
constexpr uintptr_t kAddrAudioVoiceSetPauseStateEnd = 0x140FF644DULL;
constexpr uintptr_t kAddrCallbackNodeCtor          = 0x140FF4EC0ULL; // AudioCoreCallbackNode* __fastcall CallbackNode::ctor(node*) (leaf)
constexpr uintptr_t kAddrCallbackArrayAddNode      = 0x140FF5170ULL; // bool __fastcall CallbackListArray::addNode(...) (returns false on success)
constexpr uintptr_t kAddrCallbackArrayAddNodeEnd   = 0x140FF51E1ULL;
constexpr uintptr_t kAddrAudioCoreActivateCb       = 0x140FF6840ULL; // void __fastcall AudioCore::System::activateCallback(sys*, node*) (leaf)
constexpr uintptr_t kAddrAudioCoreDeactivateCb     = 0x140FF5FE0ULL; // void __fastcall AudioCore::System::deactivateCallback(sys*, node*)
constexpr uintptr_t kAddrAudioCoreDeactivateCbEnd  = 0x140FF6017ULL;

constexpr size_t    kOffSoundSystemMutex           = 0x20ULL;        // SoundSystem::m_mutex (CRITICAL_SECTION)
constexpr size_t    kOffMixMgrTable                = 0x16F0ULL;      // live MixGroup entry array (slot 0 = global root)
constexpr size_t    kOffMixMgrStride               = 0x16F8ULL;      // uint32 stride
constexpr size_t    kOffMixMgrCount                = 0x1700ULL;      // uint32 count (slots 1..count)
constexpr size_t    kOffMixEntryGroup              = 0x00ULL;        // MixGroup*
constexpr size_t    kOffMixEntryPauseRef           = 0x0CULL;        // int32 pauseRefCount
constexpr size_t    kOffMixGroupName               = 0x10ULL;        // const char* Name

constexpr size_t    kOffGraphRunnerSoundGraph      = 0x160ULL;       // SoundGraph*
constexpr size_t    kOffSoundGraphFlags            = 0x5AULL;        // uint8 (bit 2 == 0x04 == graph paused)
constexpr size_t    kOffGraphRunnerVoices          = 0x178ULL;       // VoiceEntry* array
constexpr size_t    kOffGraphRunnerVoiceCount      = 0x19AULL;       // uint16 voiceCount
constexpr size_t    kVoiceEntryStride              = 0x28ULL;        // sizeof(VoiceEntry)
constexpr size_t    kOffVoiceEntryDesc             = 0x00ULL;        // PluginDesc** (firstFourCC = *(*(uint32_t**)desc))
constexpr size_t    kOffVoiceEntryAudioCoreVoice   = 0x08ULL;        // AudioCore::Voice*
constexpr size_t    kOffVoiceEntryActiveInstances  = 0x1CULL;        // uint16 activeInstanceCount (spawn gate @ 0x141077E4C)
constexpr size_t    kOffVoiceEntryPluginCount      = 0x20ULL;        // uint8 pluginCount
constexpr size_t    kOffVoiceEntryPausePluginIdx   = 0x21ULL;        // uint8 pausePluginIndex (0 == no 'Pau0' plugin)
constexpr size_t    kOffVoiceEntryFlags            = 0x22ULL;        // uint8 (bit 2 == 0x04 == voice paused)
constexpr size_t    kOffAudioCoreVoiceSystem       = 0x10ULL;        // AudioCore::System*
constexpr size_t    kOffAudioCoreVoicePluginCount  = 0x7CULL;        // uint8 pluginCount
constexpr size_t    kOffAudioCoreVoiceListState    = 0x7FULL;        // uint8 (0=active, 3=pendingPause, 4=paused, 5=pendingResume)
constexpr size_t    kOffAudioCoreVoicePauseState   = 0x80ULL;        // uint8 (0=PAUSED, 1=PAUSING, 2=RUNNING, 3=UNPAUSING)
constexpr size_t    kOffAudioCoreVoicePlugins      = 0x90ULL;        // void* plugins[pluginCount]
constexpr size_t    kOffAudioCoreSysPendResumeHead = 0x28ULL;        // Voice+0x28 doubly-linked list (listState == 5)
constexpr size_t    kOffAudioCoreSysActiveVoices   = 0x130ULL;       // ActiveVoiceSlot* (stride 0x10: [0]=Voice*, [8]=sortKey)
constexpr size_t    kOffAudioCoreActiveVoiceStride = 0x10ULL;        // sizeof(ActiveVoiceSlot)
constexpr size_t    kOffAudioCoreSysCallbackArray  = 0x150ULL;       // CallbackListArray (slot 0 @ +0x150, stride 0x38)
constexpr size_t    kOffAudioCoreSysActiveCount    = 0x238ULL;       // uint16 activeVoiceCount
constexpr uint32_t  kFourCCSub0                    = 0x53756230u;    // 'Sub0' submix bus
constexpr uint32_t  kFourCCDac0                    = 0x44616330u;    // 'Dac0' DAC output bus


constexpr uint8_t kSigMixManagerSetPaused[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x7C,
    0x24, 0x10, 0x4C, 0x8B, 0xD9, 0x48, 0x85, 0xD2,
};
constexpr uint8_t kSigMutexLock[7]   = {0x48, 0xFF, 0x25, 0xE1, 0x71, 0x24, 0x01};
constexpr uint8_t kSigMutexUnlock[7] = {0x48, 0xFF, 0x25, 0x19, 0x59, 0x24, 0x01};
constexpr uint8_t kSigUpdateGraphVoices[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x91,
    0x90, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, 0xB5,
};
constexpr uint8_t kSigAudioCoreAllocCmd[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigAudioVoiceSetPauseState[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x85, 0xD2, 0x0F, 0x84, 0xFA, 0x00, 0x00,
};
constexpr uint8_t kSigCallbackNodeCtor[16] = {
    0x48, 0x8D, 0x05, 0x21, 0x78, 0x3D, 0x00, 0x33,
    0xD2, 0x48, 0x89, 0x11, 0x48, 0x89, 0x41, 0x18,
};
constexpr uint8_t kSigCallbackArrayAddNode[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigAudioCoreActivateCb[16] = {
    0x0F, 0xB6, 0x42, 0x28, 0x4C, 0x8B, 0xC1, 0x3C,
    0x03, 0x74, 0x13, 0x0F, 0xB6, 0xC8, 0x48, 0x83,
};
constexpr uint8_t kSigAudioCoreDeactivateCb[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xDA, 0x48, 0x8B, 0xD1, 0x0F, 0xB6, 0x43, 0x28,
};

// Audio MixGroup exclusions (all direct siblings under "[1] All"; zero parent/child overlap):
// - "UI/HUD"        ([7]): Pause/Map/Settings clicks & fe_showmap/fe_maphide swooshes
// - "UI_FullScreen" ([8]): fullscreen UI cues
// - "Music"         ([6]): native -11.5 dB ducked Pause Menu music
constexpr const char* kExcludedMixGroupNames[3] = {
    "UI/HUD",
    "UI_FullScreen",
    "Music",
};


using FnMixManagerSetPaused     = void(__fastcall*)(void* mixMgr, void* mixGroup, bool paused);
using FnMutexOp                 = void(__fastcall*)(void* mutexPtr);
using FnAudioCoreAllocCmd       = void*(__fastcall*)(void* audioCoreSys, uint32_t bytes);
using FnAudioVoiceSetPauseState = void(__fastcall*)(void* audioCoreVoice, int32_t state);
using FnAudioCorePreMixCb       = void(__fastcall*)(void* userData, float deltaSec);
struct AudioCoreCallbackNode;
using FnCallbackNodeCtor        = AudioCoreCallbackNode*(__fastcall*)(AudioCoreCallbackNode* node);
using FnCallbackArrayAddNode    = bool(__fastcall*)(
    void* callbackListArray,
    AudioCoreCallbackNode* node,
    FnAudioCorePreMixCb callback,
    void* userData,
    const char* name,
    int32_t slot,
    uint32_t flags);
using FnAudioCoreCallbackOp     = void(__fastcall*)(void* audioCoreSys, AudioCoreCallbackNode* node);

struct PauseVoiceCmd {
    uint32_t(__fastcall* exec)(const PauseVoiceCmd*);
    void*   voice;
    int32_t targetState;
    int32_t pad;
};
static_assert(sizeof(PauseVoiceCmd) == 0x18, "Unexpected PauseVoiceCmd size!");

// Native AudioCore pre-mix callback node (embedded at [Pau0 + 0x60..0x8F], verified @ 0x140FF4EC0/0x140FF5170)
struct AudioCoreCallbackNode {
    void*               link          = nullptr; // +0x00: internal pool CallbackLink* (NULL if uninitialized or cleared by 0x141006840)
    FnAudioCorePreMixCb callback      = nullptr; // +0x08: invoked @ 0x140FF5D67 with rcx=userData, xmm1=deltaSec
    void*               userData      = nullptr; // +0x10: AudioCore::System*
    const char*         name          = nullptr; // +0x18: static ASCII literal ("Pause")
    uint32_t            costTicks     = 0;       // +0x20
    uint32_t            overheadTicks = 0;       // +0x24
    uint8_t             slot          = 3u;      // +0x28: 0 = slot-0 pre-mix, 3 = unregistered sentinel
    uint8_t             flags         = 0u;      // +0x29: 1
    uint8_t             pad[6]{};                // +0x2A..+0x2F
};
static_assert(sizeof(AudioCoreCallbackNode) == 0x30, "Unexpected AudioCoreCallbackNode size!");
static_assert(offsetof(AudioCoreCallbackNode, slot) == 0x28, "Unexpected AudioCoreCallbackNode::slot offset!");

struct SavedSpawnGate {
    uint16_t index           = 0;
    uint16_t activeInstances = 0;
};


ru::NoDestruct<SafetyHookInline> g_updateGraphVoicesHook{};
std::atomic<bool>                g_audioInstalled{false};
std::atomic<bool>                g_simulationPaused{false};
std::atomic<uint32_t>            g_activeAudioHookCalls{0};

// Audio ref-count tracking (main thread only, always restored symmetrically).
std::atomic<bool>     g_audioPausedRoot{false};
std::atomic<uint64_t> g_nonPau0DrainUntilTick{0ULL};
uintptr_t             g_audioPausedMixMgr = 0;
uintptr_t             g_audioPausedTableAddr = 0;
uintptr_t             g_audioPausedExcluded[3]{};
size_t                g_audioPausedExcludedCount = 0;

// AudioCore slot-0 pre-mix callback node for 1-block non-'Pau0' voice fades (guarded by [audioCoreSys + 0x118]).
AudioCoreCallbackNode  g_nonPau0CbNode{};
std::atomic<uintptr_t> g_registeredAudioCoreSys{0};

ru::seh::FaultSite g_audioPauseFault{"SinglePlayerPauseAudio::Memory"};

uint8_t ReadVolatileU8(uintptr_t addr) noexcept {
    return static_cast<uint8_t>(__iso_volatile_load8(reinterpret_cast<const volatile char*>(addr)));
}

bool ReadPtrSeh(uintptr_t addr, uintptr_t& outVal) noexcept {
    outVal = 0;
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outVal = 0;
        return false;
    }
}

// ============================================================================
// 2. Native MixManager Audio Pause & Symmetric Ref-Count Restoration
// ============================================================================

class SoundSystemLockGuard {
public:
    explicit SoundSystemLockGuard(uintptr_t soundSysAddr) noexcept {
        if (ru::seh::IsPlausibleUserPtr(soundSysAddr)) {
            m_mutex = reinterpret_cast<void*>(soundSysAddr + kOffSoundSystemMutex);
            reinterpret_cast<FnMutexOp>(kAddrMutexLock)(m_mutex);
        }
    }

    ~SoundSystemLockGuard() noexcept {
        if (m_mutex) {
            reinterpret_cast<FnMutexOp>(kAddrMutexUnlock)(m_mutex);
        }
    }

    SoundSystemLockGuard(const SoundSystemLockGuard&) = delete;
    SoundSystemLockGuard& operator=(const SoundSystemLockGuard&) = delete;

private:
    void* m_mutex = nullptr;
};

struct MixTableInfo {
    uintptr_t tableAddr = 0;
    uint32_t  stride    = 0;
    uint32_t  count     = 0;
};

bool ReadMixTableInfoSeh(uintptr_t mixMgrAddr, MixTableInfo& outInfo) noexcept {
    outInfo = {};
    if (!ru::seh::IsPlausibleUserPtr(mixMgrAddr)) {
        return false;
    }
    __try {
        const uintptr_t tableAddr = *reinterpret_cast<const uintptr_t*>(mixMgrAddr + kOffMixMgrTable);
        const uint32_t  stride    = *reinterpret_cast<const uint32_t*>(mixMgrAddr + kOffMixMgrStride);
        const uint32_t  count     = *reinterpret_cast<const uint32_t*>(mixMgrAddr + kOffMixMgrCount);
        if (!ru::seh::IsPlausibleUserPtr(tableAddr) || stride < 0x14u || stride > 0x200u || count > 512u) {
            return false;
        }
        outInfo.tableAddr = tableAddr;
        outInfo.stride    = stride;
        outInfo.count     = count;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outInfo = {};
        return false;
    }
}

bool FindExcludedMixGroupsSeh(
    const MixTableInfo& info,
    uintptr_t (&outGroups)[3],
    size_t& outCount) noexcept {
    outCount = 0;
    for (size_t i = 0; i < 3; ++i) {
        outGroups[i] = 0;
    }
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr) || info.count == 0u) {
        return false;
    }

    __try {
        for (uint32_t slot = 1u; slot <= info.count; ++slot) {
            const uintptr_t entryAddr = info.tableAddr + static_cast<uintptr_t>(slot) * info.stride;
            const uintptr_t groupAddr = *reinterpret_cast<const uintptr_t*>(entryAddr + kOffMixEntryGroup);
            if (!ru::seh::IsPlausibleUserPtr(groupAddr)) {
                continue;
            }
            const char* namePtr = *reinterpret_cast<const char* const*>(groupAddr + kOffMixGroupName);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(namePtr))) {
                continue;
            }

            for (const char* targetName : kExcludedMixGroupNames) {
                if (!ru::mem::AsciiEqualsIgnoreCase(namePtr, targetName)) {
                    continue;
                }
                bool duplicate = false;
                for (size_t j = 0; j < outCount; ++j) {
                    if (outGroups[j] == groupAddr) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate && outCount < 3u) {
                    outGroups[outCount++] = groupAddr;
                }
                break;
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outCount = 0;
        return false;
    }
}

bool IsMixGroupPresentInTableSeh(const MixTableInfo& info, uintptr_t targetGroupAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr) || !ru::seh::IsPlausibleUserPtr(targetGroupAddr) || info.count == 0u) {
        return false;
    }
    __try {
        for (uint32_t slot = 1u; slot <= info.count; ++slot) {
            const uintptr_t entryAddr = info.tableAddr + static_cast<uintptr_t>(slot) * info.stride;
            const uintptr_t groupAddr = *reinterpret_cast<const uintptr_t*>(entryAddr + kOffMixEntryGroup);
            if (groupAddr == targetGroupAddr) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadRootPauseRefCountSeh(const MixTableInfo& info, int32_t& outRefCount) noexcept {
    outRefCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr)) {
        return false;
    }
    __try {
        outRefCount = *reinterpret_cast<const int32_t*>(info.tableAddr + kOffMixEntryPauseRef);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outRefCount = 0;
        return false;
    }
}

bool PauseWorldAudioImpl(size_t& outExcludedCount) noexcept {
    outExcludedCount = g_audioPausedExcludedCount;
    if (g_audioPausedRoot.load(std::memory_order_acquire)) {
        return true;
    }

    uintptr_t soundSysAddr = 0;
    uintptr_t mixMgrAddr   = 0;
    if (!ReadPtrSeh(kGlobalSoundSystemPtr, soundSysAddr) || !ru::seh::IsPlausibleUserPtr(soundSysAddr) ||
        !ReadPtrSeh(kGlobalMixManagerPtr, mixMgrAddr) || !ru::seh::IsPlausibleUserPtr(mixMgrAddr)) {
        return false;
    }

    SoundSystemLockGuard lock(soundSysAddr);

    MixTableInfo tableInfo{};
    if (!ReadMixTableInfoSeh(mixMgrAddr, tableInfo)) {
        return false;
    }

    uintptr_t excludedGroups[3]{};
    size_t excludedCount = 0;
    FindExcludedMixGroupsSeh(tableInfo, excludedGroups, excludedCount);

    auto mixSetPaused = reinterpret_cast<FnMixManagerSetPaused>(kAddrMixManagerSetPaused);
    auto* mixMgr = reinterpret_cast<void*>(mixMgrAddr);

    // Verified Frostbite signed-additive pause order (matches SoundPauseEntity 0x141061210):
    // 1. Pause global root (+1)
    // 2. Unpause each sibling excluded group (-1)
    mixSetPaused(mixMgr, nullptr, true);

    g_audioPausedRoot.store(true, std::memory_order_release);
    g_audioPausedMixMgr        = mixMgrAddr;
    g_audioPausedTableAddr     = tableInfo.tableAddr;
    g_audioPausedExcludedCount = 0;

    for (size_t i = 0; i < excludedCount; ++i) {
        mixSetPaused(mixMgr, reinterpret_cast<void*>(excludedGroups[i]), false);
        g_audioPausedExcluded[g_audioPausedExcludedCount++] = excludedGroups[i];
    }

    outExcludedCount = g_audioPausedExcludedCount;
    return true;
}

// ============================================================================
// 2.1 AudioCore Native Pause Bridge for Non-'Pau0' Generator Voices ('Gns0')
// ============================================================================
// GinsuPlayer engine voices ('Gns0') in PlayerCar_EnginePatch_NiD and
// Competitor_EnginePatch_NiD were cooked without a 'Pau0' control plugin
// (pausePluginIndex == 0), so SoundGraphVoiceUpdater (0x141077E71) skips them.
// Replicating 'Pau0''s exact AudioCore::Voice::setPauseState (0x140FF63B0) +
// slot-0 pre-mix callback ([audioCoreSys + 0x150], 0x140FF6840/0x140FF5FE0)
// advances 1->0 and 3->2 at 0x140FF26B4 after exactly 1 DSP block (256 samples,
// 5.33 ms) BEFORE completePause (0x140FF27EE), yielding click-free 'Sen0' fades
// with zero multi-block sawtooth buzz and zero pre-unlink full-gain pop blocks.

bool VoiceHasPau0PluginSeh(uintptr_t voiceAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(voiceAddr)) {
        return true;
    }
    __try {
        const uint8_t pluginCount = *reinterpret_cast<const uint8_t*>(voiceAddr + kOffAudioCoreVoicePluginCount);
        if (pluginCount == 0u || pluginCount > 32u) {
            return true;
        }
        for (uint8_t p = 0u; p < pluginCount; ++p) {
            const uintptr_t pluginPtr = *reinterpret_cast<const uintptr_t*>(
                voiceAddr + kOffAudioCoreVoicePlugins + static_cast<uintptr_t>(p) * sizeof(uintptr_t));
            if (ru::seh::IsPlausibleUserPtr(pluginPtr) &&
                *reinterpret_cast<const uintptr_t*>(pluginPtr) == kVtablePau0Plugin) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        return true;
    }
}

void StepNonPau0PreMixSeh(uintptr_t sysAddr, bool& outShouldDeactivate) noexcept {
    outShouldDeactivate = true;
    if (!ru::seh::IsPlausibleUserPtr(sysAddr)) {
        return;
    }
    __try {
        const uintptr_t activeVoices = *reinterpret_cast<const uintptr_t*>(sysAddr + kOffAudioCoreSysActiveVoices);
        const uint16_t  activeCount  = *reinterpret_cast<const uint16_t*>(sysAddr + kOffAudioCoreSysActiveCount);
        if (ru::seh::IsPlausibleUserPtr(activeVoices) && activeCount > 0u && activeCount <= 512u) {
            auto setPauseState = reinterpret_cast<FnAudioVoiceSetPauseState>(kAddrAudioVoiceSetPauseState);
            for (uint16_t idx = 0u; idx < activeCount; ++idx) {
                const uintptr_t voiceAddr = *reinterpret_cast<const uintptr_t*>(
                    activeVoices + static_cast<uintptr_t>(idx) * kOffAudioCoreActiveVoiceStride);
                if (!ru::seh::IsPlausibleUserPtr(voiceAddr)) {
                    continue;
                }
                const uint8_t listState  = ReadVolatileU8(voiceAddr + kOffAudioCoreVoiceListState);
                const uint8_t pauseState = ReadVolatileU8(voiceAddr + kOffAudioCoreVoicePauseState);
                if (listState != 0u || (pauseState != 1u && pauseState != 3u)) {
                    continue;
                }
                if (VoiceHasPau0PluginSeh(voiceAddr)) {
                    continue;
                }
                if (pauseState == 1u) {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 0);
                } else {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 2);
                }
            }
        }
        const uintptr_t pendResume = *reinterpret_cast<const uintptr_t*>(sysAddr + kOffAudioCoreSysPendResumeHead);
        outShouldDeactivate = (pendResume == 0ULL);
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outShouldDeactivate = true;
    }
}

void __fastcall NonPau0PreMixCallback(void* userData, float /*deltaSec*/) {
    const auto sysAddr = reinterpret_cast<uintptr_t>(userData);
    if (!ru::seh::IsPlausibleUserPtr(sysAddr)) {
        return;
    }

    auto deactivateCb = reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreDeactivateCb);
    if (!g_audioInstalled.load(std::memory_order_acquire)) {
        if (g_registeredAudioCoreSys.load(std::memory_order_acquire) == sysAddr &&
            g_nonPau0CbNode.link != nullptr &&
            g_nonPau0CbNode.slot == 0u) {
            deactivateCb(userData, &g_nonPau0CbNode);
        }
        return;
    }

    bool shouldDeactivate = true;
    StepNonPau0PreMixSeh(sysAddr, shouldDeactivate);

    if (shouldDeactivate &&
        g_registeredAudioCoreSys.load(std::memory_order_acquire) == sysAddr &&
        g_nonPau0CbNode.link != nullptr &&
        g_nonPau0CbNode.slot == 0u) {
        deactivateCb(userData, &g_nonPau0CbNode);
    }
}

// Must be called while holding [audioCoreSys + 0x118] (guaranteed inside Hooked_UpdateGraphVoices).
bool EnsureNonPau0CallbackRegistered(uintptr_t audioCoreSys) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
        return false;
    }
    if (g_registeredAudioCoreSys.load(std::memory_order_acquire) == audioCoreSys &&
        g_nonPau0CbNode.link != nullptr &&
        g_nonPau0CbNode.slot == 0u) {
        return true;
    }

    reinterpret_cast<FnCallbackNodeCtor>(kAddrCallbackNodeCtor)(&g_nonPau0CbNode);
    const bool addFailed = reinterpret_cast<FnCallbackArrayAddNode>(kAddrCallbackArrayAddNode)(
        reinterpret_cast<void*>(audioCoreSys + kOffAudioCoreSysCallbackArray),
        &g_nonPau0CbNode,
        &NonPau0PreMixCallback,
        reinterpret_cast<void*>(audioCoreSys),
        "Pause",
        0,
        1u);
    if (addFailed || g_nonPau0CbNode.link == nullptr || g_nonPau0CbNode.slot != 0u) {
        g_registeredAudioCoreSys.store(0, std::memory_order_release);
        return false;
    }

    g_registeredAudioCoreSys.store(audioCoreSys, std::memory_order_release);
    // addNode inserts onto the active list immediately; deactivate until AudioCmd activates it.
    reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreDeactivateCb)(
        reinterpret_cast<void*>(audioCoreSys),
        &g_nonPau0CbNode);
    return true;
}

bool ShouldApplyAudioVoicePauseStateSeh(void* voice, int32_t targetState, uintptr_t& outAudioCoreSys) noexcept {
    outAudioCoreSys = 0;
    const auto addr = reinterpret_cast<uintptr_t>(voice);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        const uintptr_t audioCoreSys = *reinterpret_cast<const uintptr_t*>(addr + kOffAudioCoreVoiceSystem);
        if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
            return false;
        }
        const uint8_t listState  = ReadVolatileU8(addr + kOffAudioCoreVoiceListState);
        const uint8_t pauseState = ReadVolatileU8(addr + kOffAudioCoreVoicePauseState);
        bool ok = false;
        switch (targetState) {
        case 1:  ok = (listState == 0u && (pauseState == 2u || pauseState == 3u)); break;
        case 3:  ok = (listState == 4u && pauseState == 0u); break;
        case 2:  ok = (listState == 0u && pauseState == 1u); break;
        default: ok = false; break;
        }
        if (ok) {
            outAudioCoreSys = audioCoreSys;
        }
        return ok;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outAudioCoreSys = 0;
        return false;
    }
}

uint32_t __fastcall AudioCmd_SetVoicePauseState(const PauseVoiceCmd* cmd) {
    if (!g_audioInstalled.load(std::memory_order_acquire) || cmd == nullptr) {
        return static_cast<uint32_t>(sizeof(PauseVoiceCmd));
    }

    uintptr_t audioCoreSys = 0;
    if (ShouldApplyAudioVoicePauseStateSeh(cmd->voice, cmd->targetState, audioCoreSys)) {
        reinterpret_cast<FnAudioVoiceSetPauseState>(kAddrAudioVoiceSetPauseState)(
            cmd->voice,
            cmd->targetState);
        if ((cmd->targetState == 1 || cmd->targetState == 3) &&
            g_registeredAudioCoreSys.load(std::memory_order_acquire) == audioCoreSys &&
            g_nonPau0CbNode.link != nullptr &&
            g_nonPau0CbNode.slot == 0u) {
            reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreActivateCb)(
                reinterpret_cast<void*>(audioCoreSys),
                &g_nonPau0CbNode);
        }
    }
    return static_cast<uint32_t>(sizeof(PauseVoiceCmd));
}

struct GraphRunnerVoicesInfo {
    bool      graphPaused = false;
    uintptr_t voicesAddr  = 0;
    uint16_t  voiceCount  = 0;
};

bool ReadGraphRunnerVoicesInfoSeh(void* graphRunner, GraphRunnerVoicesInfo& outInfo) noexcept {
    outInfo = {};
    const auto runnerAddr = reinterpret_cast<uintptr_t>(graphRunner);
    if (!ru::seh::IsPlausibleUserPtr(runnerAddr)) {
        return false;
    }
    __try {
        const uintptr_t soundGraph = *reinterpret_cast<const uintptr_t*>(runnerAddr + kOffGraphRunnerSoundGraph);
        if (!ru::seh::IsPlausibleUserPtr(soundGraph)) {
            return false;
        }
        const uint8_t   graphFlags = *reinterpret_cast<const uint8_t*>(soundGraph + kOffSoundGraphFlags);
        const uintptr_t voicesAddr = *reinterpret_cast<const uintptr_t*>(runnerAddr + kOffGraphRunnerVoices);
        const uint16_t  voiceCount = *reinterpret_cast<const uint16_t*>(runnerAddr + kOffGraphRunnerVoiceCount);
        if (voiceCount == 0u || voiceCount > 256u || !ru::seh::IsPlausibleUserPtr(voicesAddr)) {
            return false;
        }
        outInfo.graphPaused = (((graphFlags >> 2u) & 1u) != 0u);
        outInfo.voicesAddr  = voicesAddr;
        outInfo.voiceCount  = voiceCount;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outInfo = {};
        return false;
    }
}

bool IsNonPau0GeneratorVoiceUnchecked(uintptr_t veAddr) noexcept {
    // Skip voices that already have a native 'Pau0' plugin or zero plugins.
    if (*reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryPausePluginIdx) != 0u ||
        *reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryPluginCount) == 0u) {
        return false;
    }
    // Skip submix ('Sub0') and DAC ('Dac0') bus voices; target 'Gns0' and other non-'Pau0' generators.
    const uintptr_t descPtr = *reinterpret_cast<const uintptr_t*>(veAddr + kOffVoiceEntryDesc);
    if (!ru::seh::IsPlausibleUserPtr(descPtr)) {
        return false;
    }
    const uintptr_t firstPluginDesc = *reinterpret_cast<const uintptr_t*>(descPtr);
    if (!ru::seh::IsPlausibleUserPtr(firstPluginDesc)) {
        return false;
    }
    const uint32_t firstFourCC = *reinterpret_cast<const uint32_t*>(firstPluginDesc);
    return firstFourCC != kFourCCSub0 && firstFourCC != kFourCCDac0;
}

void SuppressPausedNonPau0SpawnsSeh(
    const GraphRunnerVoicesInfo& info,
    SavedSpawnGate (&outGates)[256],
    uint16_t& outGateCount) noexcept {
    outGateCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(info.voicesAddr) || info.voiceCount == 0u || info.voiceCount > 256u) {
        return;
    }
    __try {
        for (uint16_t i = 0u; i < info.voiceCount; ++i) {
            const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(i) * kVoiceEntryStride;
            if (*reinterpret_cast<const uintptr_t*>(veAddr + kOffVoiceEntryAudioCoreVoice) != 0ULL) {
                continue;
            }
            const uint8_t voiceFlags = *reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryFlags);
            if (!info.graphPaused && ((voiceFlags & 0x04u) == 0u)) {
                continue;
            }
            if (!IsNonPau0GeneratorVoiceUnchecked(veAddr)) {
                continue;
            }
            auto* activeInstPtr = reinterpret_cast<uint16_t*>(veAddr + kOffVoiceEntryActiveInstances);
            const uint16_t instCount = *activeInstPtr;
            if (instCount > 0u && outGateCount < 256u) {
                outGates[outGateCount].index           = i;
                outGates[outGateCount].activeInstances = instCount;
                ++outGateCount;
                *activeInstPtr = 0u;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        // Any entries already suppressed remain recorded in outGates[0..outGateCount) for restore.
    }
}

void RestorePausedNonPau0SpawnsSeh(
    const GraphRunnerVoicesInfo& info,
    const SavedSpawnGate (&gates)[256],
    uint16_t gateCount) noexcept {
    if (gateCount == 0u || !ru::seh::IsPlausibleUserPtr(info.voicesAddr)) {
        return;
    }
    __try {
        for (uint16_t k = 0u; k < gateCount && k < 256u; ++k) {
            const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(gates[k].index) * kVoiceEntryStride;
            *reinterpret_cast<uint16_t*>(veAddr + kOffVoiceEntryActiveInstances) = gates[k].activeInstances;
        }
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
    }
}

bool ComputeNonPau0VoiceCmdSeh(
    uintptr_t voiceEntryAddr,
    bool graphPaused,
    uintptr_t& outAudioCoreSys,
    uintptr_t& outVoiceAddr,
    int32_t& outTargetState) noexcept {
    outAudioCoreSys = 0;
    outVoiceAddr    = 0;
    outTargetState  = -1;

    if (!ru::seh::IsPlausibleUserPtr(voiceEntryAddr)) {
        return false;
    }

    __try {
        if (!IsNonPau0GeneratorVoiceUnchecked(voiceEntryAddr)) {
            return false;
        }
        const uintptr_t acvAddr = *reinterpret_cast<const uintptr_t*>(voiceEntryAddr + kOffVoiceEntryAudioCoreVoice);
        if (!ru::seh::IsPlausibleUserPtr(acvAddr)) {
            return false;
        }

        const uintptr_t audioCoreSys = *reinterpret_cast<const uintptr_t*>(acvAddr + kOffAudioCoreVoiceSystem);
        if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
            return false;
        }

        const uint8_t voiceFlags = *reinterpret_cast<const uint8_t*>(voiceEntryAddr + kOffVoiceEntryFlags);
        const bool    wantPaused = graphPaused || ((voiceFlags & 0x04u) != 0u);
        const uint8_t listState  = ReadVolatileU8(acvAddr + kOffAudioCoreVoiceListState);
        const uint8_t pauseState = ReadVolatileU8(acvAddr + kOffAudioCoreVoicePauseState);

        int32_t targetState = -1;
        if (wantPaused) {
            // Only queue PAUSING (1); NonPau0PreMixCallback transitions 1 -> 0 after 1 DSP block (0x140FF26B4).
            if (listState == 0u && (pauseState == 2u || pauseState == 3u)) {
                targetState = 1; // PAUSING (1-block Sen0 fade-out)
            }
        } else {
            // Queue UNPAUSING (3) for paused voices (NonPau0PreMixCallback transitions 3 -> 2 after 1 DSP block),
            // or cancel an in-flight PAUSING (1 -> 2) cleanly if unpaused mid-fade.
            if (listState == 4u && pauseState == 0u) {
                targetState = 3; // UNPAUSING (relink & 1-block Sen0 fade-in)
            } else if (listState == 0u && pauseState == 1u) {
                targetState = 2; // RUNNING
            }
        }

        if (targetState < 0) {
            return false;
        }

        outAudioCoreSys = audioCoreSys;
        outVoiceAddr    = acvAddr;
        outTargetState  = targetState;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_audioPauseFault, GetExceptionCode())) {
        outAudioCoreSys = 0;
        outVoiceAddr    = 0;
        outTargetState  = -1;
        return false;
    }
}

void __fastcall Hooked_UpdateGraphVoices(void* graphRunner) {
    ru::hooks::ScopedActiveCall<uint32_t> hookGuard(g_activeAudioHookCalls);

    if (!g_simulationPaused.load(std::memory_order_acquire) &&
        !g_audioPausedRoot.load(std::memory_order_acquire) &&
        GetTickCount64() >= g_nonPau0DrainUntilTick.load(std::memory_order_acquire)) {
        if (*g_updateGraphVoicesHook) {
            g_updateGraphVoicesHook->call<void>(graphRunner);
        }
        return;
    }

    GraphRunnerVoicesInfo preInfo{};
    SavedSpawnGate        savedGates[256];
    uint16_t              savedGateCount = 0;
    const bool            hadPreInfo     = ReadGraphRunnerVoicesInfoSeh(graphRunner, preInfo);
    if (hadPreInfo) {
        SuppressPausedNonPau0SpawnsSeh(preInfo, savedGates, savedGateCount);
    }

    if (*g_updateGraphVoicesHook) {
        g_updateGraphVoicesHook->call<void>(graphRunner);
    }

    if (hadPreInfo && savedGateCount > 0u) {
        RestorePausedNonPau0SpawnsSeh(preInfo, savedGates, savedGateCount);
    }

    if (!g_audioInstalled.load(std::memory_order_acquire)) {
        return;
    }

    GraphRunnerVoicesInfo info{};
    if (!ReadGraphRunnerVoicesInfoSeh(graphRunner, info)) {
        return;
    }

    auto allocCmd = reinterpret_cast<FnAudioCoreAllocCmd>(kAddrAudioCoreAllocCmd);
    for (uint16_t i = 0; i < info.voiceCount; ++i) {
        uintptr_t audioCoreSys = 0;
        uintptr_t voiceAddr    = 0;
        int32_t   targetState  = -1;
        const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(i) * kVoiceEntryStride;
        if (!ComputeNonPau0VoiceCmdSeh(veAddr, info.graphPaused, audioCoreSys, voiceAddr, targetState)) {
            continue;
        }

        if ((targetState == 1 || targetState == 3) && !EnsureNonPau0CallbackRegistered(audioCoreSys)) {
            continue;
        }

        auto* cmd = reinterpret_cast<PauseVoiceCmd*>(
            allocCmd(reinterpret_cast<void*>(audioCoreSys), static_cast<uint32_t>(sizeof(PauseVoiceCmd))));
        if (cmd != nullptr) {
            cmd->exec        = &AudioCmd_SetVoicePauseState;
            cmd->voice       = reinterpret_cast<void*>(voiceAddr);
            cmd->targetState = targetState;
            cmd->pad         = 0;
        }
    }
}

void RestoreWorldAudioImpl() noexcept {
    if (!g_audioPausedRoot.load(std::memory_order_acquire)) {
        return;
    }

    const uintptr_t savedMixMgr    = g_audioPausedMixMgr;
    const uintptr_t savedTableAddr = g_audioPausedTableAddr;
    const size_t    savedCount     = g_audioPausedExcludedCount;
    uintptr_t       savedGroups[3]{};
    for (size_t i = 0; i < savedCount && i < 3u; ++i) {
        savedGroups[i] = g_audioPausedExcluded[i];
        g_audioPausedExcluded[i] = 0;
    }

    // Clear tracking immediately so a bailout can never double-decrement ref-counts
    g_nonPau0DrainUntilTick.store(GetTickCount64() + 2000ULL, std::memory_order_release);
    g_audioPausedRoot.store(false, std::memory_order_release);
    g_audioPausedMixMgr        = 0;
    g_audioPausedTableAddr     = 0;
    g_audioPausedExcludedCount = 0;

    uintptr_t soundSysAddr = 0;
    uintptr_t mixMgrAddr   = 0;
    if (!ReadPtrSeh(kGlobalMixManagerPtr, mixMgrAddr) ||
        !ru::seh::IsPlausibleUserPtr(mixMgrAddr) ||
        mixMgrAddr != savedMixMgr) {
        return;
    }
    ReadPtrSeh(kGlobalSoundSystemPtr, soundSysAddr);

    SoundSystemLockGuard lock(soundSysAddr);

    MixTableInfo tableInfo{};
    if (!ReadMixTableInfoSeh(mixMgrAddr, tableInfo) || tableInfo.tableAddr != savedTableAddr) {
        return;
    }

    // Verify the global root pause ref-count is still positive BEFORE restoring any excluded
    // child group so an in-place mixer reset (rootRefCount == 0) can never leave UI/HUD,
    // UI_FullScreen, or Music incremented to +1 (permanently muted).
    int32_t rootRefCount = 0;
    if (!ReadRootPauseRefCountSeh(tableInfo, rootRefCount) || rootRefCount <= 0) {
        return;
    }

    auto mixSetPaused = reinterpret_cast<FnMixManagerSetPaused>(kAddrMixManagerSetPaused);
    auto* mixMgr = reinterpret_cast<void*>(mixMgrAddr);

    // Exact inverse order:
    // 1. Re-increment each cached excluded group (+1) if still live in MixManager's table
    // 2. Decrement global root (-1)
    for (size_t i = 0; i < savedCount && i < 3u; ++i) {
        if (IsMixGroupPresentInTableSeh(tableInfo, savedGroups[i])) {
            mixSetPaused(mixMgr, reinterpret_cast<void*>(savedGroups[i]), true);
        }
    }

    mixSetPaused(mixMgr, nullptr, false);
}


} // namespace

bool VerifyTargets() noexcept {
    struct VerifyTargetSpec {
        uintptr_t      addr;
        uintptr_t      pdataEnd;
        const uint8_t* sig;
        size_t         sigLen;
    };
    static constexpr VerifyTargetSpec kVerifyTargets[] = {
        { kAddrMixManagerSetPaused,     kAddrMixManagerSetPausedEnd,     kSigMixManagerSetPaused,     sizeof(kSigMixManagerSetPaused) },
        { kAddrMutexLock,               0,                               kSigMutexLock,               sizeof(kSigMutexLock) },
        { kAddrMutexUnlock,             0,                               kSigMutexUnlock,             sizeof(kSigMutexUnlock) },
        { kAddrUpdateGraphVoices,       kAddrUpdateGraphVoicesEnd,       kSigUpdateGraphVoices,       sizeof(kSigUpdateGraphVoices) },
        { kAddrAudioCoreAllocCmd,       kAddrAudioCoreAllocCmdEnd,       kSigAudioCoreAllocCmd,       sizeof(kSigAudioCoreAllocCmd) },
        { kAddrAudioVoiceSetPauseState, kAddrAudioVoiceSetPauseStateEnd, kSigAudioVoiceSetPauseState, sizeof(kSigAudioVoiceSetPauseState) },
        { kAddrCallbackNodeCtor,        0,                               kSigCallbackNodeCtor,        sizeof(kSigCallbackNodeCtor) },
        { kAddrCallbackArrayAddNode,    kAddrCallbackArrayAddNodeEnd,    kSigCallbackArrayAddNode,    sizeof(kSigCallbackArrayAddNode) },
        { kAddrAudioCoreActivateCb,     0,                               kSigAudioCoreActivateCb,     sizeof(kSigAudioCoreActivateCb) },
        { kAddrAudioCoreDeactivateCb,   kAddrAudioCoreDeactivateCbEnd,   kSigAudioCoreDeactivateCb,   sizeof(kSigAudioCoreDeactivateCb) },
    };

    for (const auto& t : kVerifyTargets) {
        if (t.pdataEnd != 0 && !ru::hooks::VerifyFunctionPdata(t.addr, t.pdataEnd, "SinglePlayerPauseAudio", true)) {
            log::Warn("SinglePlayerPauseAudio: .pdata RUNTIME_FUNCTION bounds mismatch; aborting install.");
            return false;
        }
    }
    for (const auto& t : kVerifyTargets) {
        if (t.sig != nullptr && !ru::mem::VerifyBytesEqual(t.addr, t.sig, t.sigLen)) {
            log::Warn("SinglePlayerPauseAudio: Function prologue byte signature mismatch; aborting install.");
            return false;
        }
    }
    return true;
}

bool AddHooks(ru::hooks::HookTransaction& tx) noexcept {
    tx.AddDrainCounter(&g_activeAudioHookCalls, 50);
    return tx.AddInline(
        g_updateGraphVoicesHook,
        kAddrUpdateGraphVoices,
        reinterpret_cast<void*>(&Hooked_UpdateGraphVoices),
        "SinglePlayerPauseFix(SoundGraphVoiceUpdater::update)");
}

void SetInstalled(bool installed) noexcept {
    g_audioInstalled.store(installed, std::memory_order_release);
}

void SetPausedByUs(bool paused) noexcept {
    g_simulationPaused.store(paused, std::memory_order_release);
}

bool PauseWorldAudio(size_t& outExcludedCount) noexcept {
    return PauseWorldAudioImpl(outExcludedCount);
}

void RestoreWorldAudio() noexcept {
    g_nonPau0DrainUntilTick.store(GetTickCount64() + 2000ULL, std::memory_order_release);
    RestoreWorldAudioImpl();
}

} // namespace ru::gameplay::pause_audio
