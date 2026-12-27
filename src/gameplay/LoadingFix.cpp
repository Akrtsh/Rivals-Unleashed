// SPDX-License-Identifier: MIT
#include "gameplay/LoadingFix.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/EngineLoadingOpt.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::gameplay {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Bounds, Offsets & Signatures
// ============================================================================

constexpr uintptr_t kMaxValidUserAddr = 0x00007FFFFFFEFFFFULL;

// 1b. LocalSocket-only PacketSocket + TimeSync handshake fast-path (online UDP untouched)
constexpr uintptr_t kVtableLocalSocket             = 0x1413F7140ULL;
constexpr uintptr_t kVtableRoutePlannerSocket      = 0x141620AC0ULL;
constexpr uintptr_t kVtableTransportPeer           = 0x1414B6718ULL;
constexpr uintptr_t kAddrPacketSocketUpdate        = 0x1404F5110ULL;
constexpr uintptr_t kAddrPacketSocketUpdateEnd     = 0x1404F517CULL;
constexpr uintptr_t kAddrStartTimeSync             = 0x1404D2440ULL;
constexpr uintptr_t kAddrUpdateClockSkewMedian     = 0x1404D4630ULL;
constexpr uintptr_t kAddrUpdateClockSkewMedianEnd  = 0x1404D46ABULL;

constexpr size_t    kOffRoutePlannerLocalSock      = 0x10ULL;
constexpr size_t    kOffPktSockPeerTreeSentinel    = 0x20ULL;
constexpr size_t    kOffPktSockPeerTreeRoot        = 0x30ULL;
constexpr size_t    kOffPktSockTreeNodeKey         = 0x18ULL;
constexpr size_t    kOffPktSockTreeNodeVal         = 0x20ULL;
constexpr size_t    kOffPktSockPeerAddr            = 0x08ULL;
constexpr size_t    kOffPktSockPeerAddrLen         = 0x48ULL;
constexpr size_t    kOffPktSockUdpSocket           = 0x90ULL;
constexpr size_t    kOffPktSockTickInterval        = 0xA4ULL;
constexpr size_t    kOffConnStreamTransportPeer    = 0x18ULL;
constexpr size_t    kOffConnMainTransportPeer      = 0x678ULL;
constexpr size_t    kOffConnPeerRttSample          = 0xD30ULL;
constexpr size_t    kOffConnPeerId                 = 0xD74ULL;
constexpr size_t    kOffConnPeerSamplesReady       = 0xDB4ULL;
constexpr size_t    kOffConnPeerSampleBufPtr       = 0xDB8ULL;
constexpr size_t    kOffConnPeerSampleIndex        = 0xDC0ULL;
constexpr size_t    kOffConnPeerTransportPeer      = 0xDE0ULL;
constexpr size_t    kOffTransportPeerPacketSocketPtr = 0x70ULL;

// 1b2. Local handshake zero-dt packet drain on Main::waitForServerJob (remote MP untouched)
constexpr uintptr_t kAddrMainWaitForServerJob        = 0x14000CB70ULL;
constexpr uintptr_t kAddrMainWaitForServerJobEnd     = 0x14000CBD4ULL;
constexpr uintptr_t kAddrGameContextSetThread        = 0x140228320ULL; // leaf function
constexpr uintptr_t kAddrEnginePeerUpdate            = 0x1404F0A30ULL;
constexpr uintptr_t kAddrEnginePeerUpdateEnd         = 0x1404F0A5FULL;
constexpr uintptr_t kAddrEnginePeerRecv              = 0x1404F6A50ULL;
constexpr uintptr_t kAddrEnginePeerRecvEnd           = 0x1404F6A80ULL;
constexpr uintptr_t kAddrEnginePeerSendPulse         = 0x1404F87B0ULL;
constexpr uintptr_t kAddrEnginePeerSendPulseEnd      = 0x1404F87E4ULL;

constexpr size_t    kOffMainServer                   = 0x50ULL;
constexpr size_t    kOffMainClient                   = 0x58ULL;
constexpr size_t    kOffClientGameContext            = 0x28ULL;
constexpr size_t    kOffClientLevel                  = 0x78ULL;
constexpr size_t    kOffClientPendingLevelList       = 0xF8ULL;
constexpr size_t    kOffClientState                  = 0x338ULL;
constexpr size_t    kOffClientNetMgr                 = 0x448ULL;
constexpr size_t    kOffClientNetMgrPeer             = 0x38ULL;
constexpr size_t    kOffServerPeer                   = 0x90ULL;
constexpr size_t    kOffEnginePeerPacketSocket       = 0x78ULL;
constexpr size_t    kOffEnginePeerConnSentinel       = 0x3A20ULL;
constexpr size_t    kOffEnginePeerConnHead           = 0x3A28ULL;
constexpr size_t    kOffEnginePeerConnNodeVal        = 0x20ULL;
constexpr size_t    kOffEngineConnReadyToSend        = 0x1F7ULL;
constexpr uint32_t  kMaxLocalHandshakePumpRounds     = 24U;

// 1d. Pipelined Server SubLevel loading (pre-request lookahead + same-tick ready pops)
constexpr uintptr_t kAddrServerSubLevelStep        = 0x1403B4390ULL;
constexpr uintptr_t kAddrServerSubLevelStepEnd     = 0x1403B43CCULL;
constexpr uintptr_t kAddrRequestSubLevel           = 0x1403AC9F0ULL;
constexpr uintptr_t kAddrRequestSubLevelEnd        = 0x1403ACD8EULL;

constexpr size_t    kOffLoadStateSubLevelList      = 0x178ULL;
constexpr size_t    kOffLoadStateSubLevelInFlight  = 0x8F4ULL;
constexpr size_t    kOffSubLevelNodePathPtr        = 0x10ULL;
constexpr size_t    kOffSubLevelNodeExtra20        = 0x20ULL;
constexpr size_t    kOffSubLevelNodeExtra24        = 0x24ULL;
constexpr size_t    kOffSubLevelNodeExtra28        = 0x28ULL;
constexpr size_t    kOffSubLevelNodeCompParam      = 0x2CULL;
constexpr size_t    kOffSubLevelNodeEntryPtr       = 0x30ULL;
constexpr size_t    kOffSubLevelEntryState         = 0x08ULL;
constexpr size_t    kOffSubLevelEntryCompId        = 0x64ULL;
constexpr uint16_t  kInvalidSubLevelCompId         = 0x0BBDU;
constexpr uint32_t  kSubLevelLookaheadLimit        = 16U;
constexpr uint32_t  kSubLevelMaxPopPerTick         = 64U;

// 1e. Local-only ServerGameplayEntity sync countdown fast-path (remote MP untouched)
constexpr uintptr_t kAddrServerSyncEnterBegin    = 0x140AF9340ULL;
constexpr uintptr_t kAddrServerSyncEnterEnd      = 0x140AF9388ULL;
constexpr uintptr_t kAddrServerSyncAdd5          = 0x140AF936BULL;
constexpr uintptr_t kAddrServerSyncDeadlineMid   = 0x140AF9373ULL;
constexpr uintptr_t kGlobalServerGameContext     = 0x141D1B788ULL;
constexpr size_t    kOffServerCtxPeer            = 0x68ULL;
constexpr size_t    kOffServerPeerConnsBegin     = 0x3A90ULL;
constexpr size_t    kOffServerPeerConnsEnd       = 0x3A98ULL;

constexpr uint8_t kSigServerSyncAdd5[8] = {
    0xF2, 0x0F, 0x58, 0x05, 0xAD, 0xA4, 0xA1, 0x00,
};
constexpr uint8_t kSigServerSyncDeadlineMid[11] = {
    0x0F, 0x28, 0xC8, 0xF2, 0x0F, 0x11, 0x83, 0x78, 0x02, 0x00, 0x00,
};

// Verified engine loading globals & code cross-references for occluded-loading vs bundle-streaming gating:
// - 0x140353CA0: `mov rax, [0x141D09F10]; ret` -> UISystem* (+0x6A0 = UiLoadingScreen*; +0x10 = state, +0x14 = wantShown)
// - 0x14033CCF2: `cmp qword ptr [0x141D08BC8], 0` -> StreamingGateUpdater* (non-null while ClientStreamingGateEntity waits)
constexpr uintptr_t kAddrGetUiSystemRef            = 0x140353CA0ULL;
constexpr uintptr_t kAddrStreamingGateCheckRef     = 0x14033CCF2ULL;

constexpr uintptr_t kGlobalCasBundleReadMgr        = 0x141CDD360ULL;
constexpr uintptr_t kGlobalUiSystemPtr             = ru::frostbite::kGlobalUiSystemPtr;
constexpr uintptr_t kGlobalStreamingGatePtr        = ru::frostbite::kGlobalStreamingGatePtr;
constexpr size_t    kOffStreamingGateBegin         = 0x18ULL;
constexpr size_t    kOffStreamingGateEnd           = 0x20ULL;
constexpr size_t    kMaxStreamingGateEntries       = 64u;
constexpr size_t    kOffCasShard0QueueCount        = 0x1978ULL; // read @ 0x1401790CA (::isIdle)
constexpr size_t    kOffCasShard0State             = 0x1EA0ULL; // read @ 0x1401790D9 (::isIdle, 0 = idle)

constexpr size_t    kOffUiSysLoadingScreen        = 0x6A0ULL; // read @ 0x140927D31
constexpr size_t    kOffUiSysSubtitlesMgr         = 0x6A8ULL; // read @ 0x1407B19E0 (screen @ +0x08)
constexpr size_t    kOffUiSysCriticalMsgMgr       = 0x6B0ULL; // read @ 0x1407B19F6 (screen @ +0x78)
constexpr size_t    kOffUiSysAutosaveMgr          = 0x6B8ULL; // read @ 0x1407B1A0C (screen @ +0x08)
constexpr size_t    kOffUiSysScreensBegin         = 0x398ULL; // UIScreenRenderEntity* vector begin
constexpr size_t    kOffUiSysScreensEnd           = 0x3A0ULL; // UIScreenRenderEntity* vector end
constexpr size_t    kOffScreenRenderScreenPtr     = 0x40ULL;  // UIScreenRenderEntity::m_screen
constexpr size_t    kOffUiLoadingState            = 0x10ULL;  // read @ 0x1407B2336 (2..5 = active load/show)
constexpr size_t    kOffUiLoadingWantShown        = 0x14ULL;  // read @ 0x1407AD3B4 / 0x1407B236C
constexpr size_t    kOffUiLoadingScreenInst       = 0xB8ULL;  // read @ 0x1407B19CE (UICppScreen*)
constexpr size_t    kOffUiCppScreenDeltaTime      = 0x68ULL;  // written @ 0x14037D169, read @ 0x140929100
constexpr size_t    kMaxUiScreenRenderEntities    = 64u;

// 3. UiLoadingScreen::show (0x1407AD390) & UiLoadingScreen::hide (0x1407AE6B0)
//    - Both accept bool immediate (dl). When immediate == false, [self + 0xC8] is set to 0.3f
//      (0x3E99999A = 300 ms = 9 frames @ vanilla 30 FPS each, 600 ms / 18 frames total) at
//      0x1407AD44F and 0x1407AE76F, holding State 4 and State 6 (and deferring synchronous
//      %s_UiLoadingSp unmount 300 ms into live gameplay).
constexpr uintptr_t kAddrUiLoadingShow      = 0x1407AD390ULL;
constexpr uintptr_t kAddrUiLoadingShowEnd   = 0x1407AD47CULL;
constexpr uintptr_t kAddrUiLoadingShowTimer = 0x1407AD44FULL;

constexpr uintptr_t kAddrUiLoadingHide      = 0x1407AE6B0ULL;
constexpr uintptr_t kAddrUiLoadingHideEnd   = 0x1407AE79CULL;
constexpr uintptr_t kAddrUiLoadingHideTimer = 0x1407AE76FULL;

// 3b. UiLoadingScreen LoadingScreenHost bundle cache
constexpr uintptr_t kAddrUiLoadingUpdate            = 0x1407B2330ULL;
constexpr uintptr_t kAddrUiLoadingUpdateEnd         = 0x1407B2356ULL;
constexpr uintptr_t kAddrUiLoadingUnmountMid        = 0x1407B24BBULL;
constexpr uintptr_t kAddrUiLoadingUpdateEpilogue    = 0x1407B2509ULL;
constexpr uintptr_t kAddrUiLoadingFlushUnmount      = 0x1407AD0F0ULL;
constexpr uintptr_t kAddrUiLoadingFlushUnmountEnd   = 0x1407AD16DULL;
constexpr uintptr_t kAddrClientUnloadLevel          = 0x1402811A0ULL;
constexpr uintptr_t kAddrClientUnloadLevelEnd       = 0x140281369ULL;
constexpr uintptr_t kAddrUnmountCompartmentAsync    = 0x140178A70ULL;
constexpr uintptr_t kAddrUnmountCompartmentAsyncEnd = 0x140178A95ULL;

constexpr size_t    kOffUiLoadingBundleName         = 0x98ULL;
constexpr size_t    kOffUiLoadingFadeTimer          = 0xC8ULL;
constexpr size_t    kOffUiLoadingBackgroundReady    = 0x118ULL;
constexpr size_t    kOffUiLoadingPendingOp          = 0x1E4ULL;
constexpr size_t    kOffUiLoadingCompartmentId      = 0x1E8ULL;
constexpr uint16_t  kUiLoadingCompartmentId         = 2U;

// Expected unpacked byte signatures
constexpr uint8_t kSigPacketSocketUpdate[16] = {
    0x40, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B,
    0xF1, 0x48, 0x8B, 0x89, 0x90, 0x00, 0x00, 0x00,
};
constexpr uint8_t kSigStartTimeSync[16] = {
    0x33, 0xC0, 0xF2, 0x0F, 0x11, 0x89, 0xA0, 0x0D,
    0x00, 0x00, 0xF2, 0x0F, 0x11, 0x91, 0x80, 0x0D,
};
constexpr uint8_t kSigUpdateClockSkewMedian[16] = {
    0x48, 0x8B, 0xC4, 0x53, 0x56, 0x48, 0x81, 0xEC,
    0x68, 0x01, 0x00, 0x00, 0x0F, 0x29, 0x78, 0xC8,
};
constexpr uint8_t kSigMainWaitForServerJob[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x81, 0xC1,
};
constexpr uint8_t kSigGameContextSetThread[12] = {
    0x8B, 0x15, 0x1E, 0x6A, 0xBA, 0x01, 0x65, 0x48,
    0x8B, 0x04, 0x25, 0x58,
};
constexpr uint8_t kSigEnginePeerUpdate[16] = {
    0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0x8B, 0x81, 0x28, 0x3A, 0x00,
};
constexpr uint8_t kSigEnginePeerRecv[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x83, 0xC1,
};
constexpr uint8_t kSigEnginePeerSendPulse[16] = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60,
    0x83, 0xB9, 0x38, 0x3A, 0x00, 0x00, 0x01, 0x48,
};
constexpr uint8_t kSigUiLoadingUpdate[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x41,
    0x10, 0x0F, 0x29, 0x74, 0x24, 0x30, 0x48, 0x8B,
};
constexpr uint8_t kSigUiLoadingUnmountMid[16] = {
    0x0F, 0xB7, 0x93, 0xE8, 0x01, 0x00, 0x00, 0x48,
    0x8D, 0x4C, 0x24, 0x60, 0x45, 0x33, 0xC0, 0xE8,
};
constexpr uint8_t kSigUiLoadingFlushUnmount[16] = {
    0x48, 0x83, 0xEC, 0x28, 0xBA, 0x02, 0x00, 0x00,
    0x00, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x44, 0x8D,
};
constexpr uint8_t kSigClientUnloadLevel[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigUnmountCompartmentAsync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x45, 0x8B,
    0xC8, 0x44, 0x0F, 0xB7, 0xC2, 0x48, 0x8B, 0x15,
};
constexpr uint8_t kSigServerSubLevelStep[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60,
};
constexpr uint8_t kSigRequestSubLevel[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55,
    0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
};
constexpr uint8_t kSigGetUiSystemRef[8] = {
    0x48, 0x8B, 0x05, 0x69, 0x62, 0x9B, 0x01, 0xC3,
};
constexpr uint8_t kSigStreamingGateCheckRef[8] = {
    0x48, 0x83, 0x3D, 0xCE, 0xBE, 0x9C, 0x01, 0x00,
};
constexpr uint8_t kSigUiLoadingPrologue[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigUiLoadingHoldTimer[10] = {
    0xC7, 0x86, 0xC8, 0x00, 0x00, 0x00, 0x9A, 0x99, 0x99, 0x3E,
};

// ============================================================================
// Hook Function Pointer Typedefs & State
// ============================================================================

using FnRequestSubLevel      = void*(__fastcall*)(void* subLevelMgr, uintptr_t* outEntry, const void* query);
using FnGameContextSetThread = void*(__fastcall*)(void* ctx);
using FnEnginePeerUpdate     = void(__fastcall*)(void* peer, float dt);
using FnEnginePeerRecv       = void(__fastcall*)(void* peer);
using FnEnginePeerSendPulse  = void(__fastcall*)(void* peer);
using FnUnmountCompAsync     = uint32_t*(__fastcall*)(uint32_t* outOp, uint16_t compId, uint32_t flags);

struct alignas(8) SubLevelRequestQuery {
    uint64_t assetPath;
    uint64_t zero08;
    uint16_t compParam;
    uint16_t invalidComp;
    uint32_t zero14;
    uint16_t flags18;
    uint8_t  zero1A;
    uint8_t  pad1B;
    uint32_t extra20;
    uint32_t extra24;
    uint32_t extra28;
    uint64_t zero28;
};
static_assert(sizeof(SubLevelRequestQuery) == 0x30);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookInline> g_packetSocketUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_startTimeSyncHook{};
ru::NoDestruct<SafetyHookInline> g_updateClockSkewHook{};
ru::NoDestruct<SafetyHookInline> g_mainWaitForServerJobHook{};
ru::NoDestruct<SafetyHookInline> g_serverSubLevelStepHook{};
ru::NoDestruct<SafetyHookMid>    g_serverSyncDeadlineHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingShowHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingHideHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_uiLoadingUnmountMidHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingFlushUnmountHook{};
ru::NoDestruct<SafetyHookInline> g_clientUnloadLevelHook{};

std::atomic<bool>      g_fastLoadingEnabled{false};
std::atomic<bool>      g_hooksInstalled{false};
std::atomic<uint32_t>  g_activeHookCalls{0};
std::atomic<bool>      g_turboGlobalsVerified{false};
std::atomic<bool>      g_requestSubLevelVerified{false};
std::atomic<bool>      g_handshakePumpHelpersVerified{false};
std::atomic<uintptr_t> g_clientPtr{0};
std::atomic<bool>      g_unmountCompAsyncVerified{false};
std::atomic<bool>      g_clientUnloadingLevel{false};
std::atomic<bool>      g_uiLoadingHostCached{false};
std::atomic<uintptr_t> g_uiLoadingHostObj{0};

struct ScopedLoadingHookCall {
    ScopedLoadingHookCall() noexcept { g_activeHookCalls.fetch_add(1U, std::memory_order_acq_rel); }
    ~ScopedLoadingHookCall() noexcept { g_activeHookCalls.fetch_sub(1U, std::memory_order_acq_rel); }
};

struct SavedRoutePlannerTickEntry {
    uintptr_t pktSock           = 0ULL;
    float     savedTickInterval = 0.0f;
    bool      overridden        = false;
};
SRWLOCK                    g_routePlannerTickLock = SRWLOCK_INIT;
SavedRoutePlannerTickEntry g_routePlannerTickEntries[8]{};
uint32_t                   g_routePlannerTickNextEvict = 0u;
std::atomic<uint32_t>      g_routePlannerOverriddenCount{0u};

// ============================================================================
// Loading-Mode Gating & UICppScreen Delta Sync Callbacks
// ============================================================================

bool ContainsAsciiIgnoreCaseBounded(const char* haystack, const char* needle, size_t maxHaystackLen = 192u) noexcept {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    const auto toLower = [](unsigned char c) noexcept -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    };
    const size_t needleLen = std::strlen(needle);
    for (size_t i = 0; i < maxHaystackLen && haystack[i] != '\0'; ++i) {
        bool match = true;
        for (size_t j = 0; j < needleLen; ++j) {
            if (i + j >= maxHaystackLen || haystack[i + j] == '\0' ||
                toLower(static_cast<unsigned char>(haystack[i + j])) !=
                    toLower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool IsClientInGameState() noexcept {
    const uintptr_t clientAddr = g_clientPtr.load(std::memory_order_acquire);
    if (!ru::seh::IsPlausibleUserPtr(clientAddr)) {
        return false;
    }
    uint32_t clientState = 0u;
    if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState)) {
        return false;
    }
    // ClientState 11 is InGame (Garage and open world).
    return clientState == 11u;
}

bool EvaluateLoadingModeSeh(
    bool* outScreenOccludedLoading,
    bool* outBundleStreamBusy,
    bool* outAllowSparePoolFill,
    bool* outOpaqueOverlay) noexcept {
    __try {
        bool uiLoadingReady  = false;
        bool uiLoadingActive = false;
        bool uiOverlayOpaque = false;
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (ru::seh::IsPlausibleUserPtr(uiSys)) {
            const uintptr_t uiLoad = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysLoadingScreen);
            if (ru::seh::IsPlausibleUserPtr(uiLoad)) {
                uiLoadingReady = true;
                const uint32_t state     = *reinterpret_cast<const uint32_t*>(uiLoad + kOffUiLoadingState);
                const uint8_t  wantShown = *reinterpret_cast<const uint8_t*>(uiLoad + kOffUiLoadingWantShown);
                const uint8_t  bgReady   = *reinterpret_cast<const uint8_t*>(uiLoad + kOffUiLoadingBackgroundReady);
                const float    fadeTimer = *reinterpret_cast<const float*>(uiLoad + kOffUiLoadingFadeTimer);
                // States 2..5 cover mounting %s_UiLoadingSp, creating Scaleform, showing, and shown;
                // excludes 1 (idle), 6 (hiding), and 7 (unmounting).
                uiLoadingActive = (wantShown != 0U) || (state >= 2U && state <= 5U);
                uiOverlayOpaque = (state == 5U) ||
                                  (state == 4U && bgReady != 0U && std::isfinite(fadeTimer) && fadeTimer <= 0.0f);
            }
        }

        bool streamingGateActive = false;
        const uintptr_t gatePtr = *reinterpret_cast<const uintptr_t*>(kGlobalStreamingGatePtr);
        if (ru::seh::IsPlausibleUserPtr(gatePtr)) {
            const uintptr_t gateBeg = *reinterpret_cast<const uintptr_t*>(gatePtr + kOffStreamingGateBegin);
            const uintptr_t gateEnd = *reinterpret_cast<const uintptr_t*>(gatePtr + kOffStreamingGateEnd);
            const uintptr_t span = (gateEnd > gateBeg) ? (gateEnd - gateBeg) : 0ULL;
            streamingGateActive = (span > 0ULL) &&
                                  ((span & 7ULL) == 0ULL) &&
                                  (span <= kMaxStreamingGateEntries * sizeof(uintptr_t));
        }
        const bool clientInGame = IsClientInGameState();
        const bool gateFadeOpaque = streamingGateActive && ru::state::IsScreenFadeActiveCached();
        const bool screenOccluded =
            (!clientInGame) ||
            uiLoadingActive ||
            gateFadeOpaque;

        bool shard0Busy = false;
        uintptr_t casMgr = ru::frostbite::GetCasBundleReadManagerPtr();
        if (!ru::seh::IsPlausibleUserPtr(casMgr)) {
            casMgr = *reinterpret_cast<const uintptr_t*>(kGlobalCasBundleReadMgr);
        }
        if (ru::seh::IsPlausibleUserPtr(casMgr)) {
            const int32_t s0Queued = *reinterpret_cast<const int32_t*>(casMgr + kOffCasShard0QueueCount);
            const int32_t s0State  = *reinterpret_cast<const int32_t*>(casMgr + kOffCasShard0State);
            shard0Busy = (s0Queued > 0 || s0State != 0);
        }

        *outScreenOccludedLoading = screenOccluded;
        *outBundleStreamBusy      = screenOccluded || shard0Busy || streamingGateActive;
        *outAllowSparePoolFill    = (uiLoadingReady && !screenOccluded);
        *outOpaqueOverlay         = uiOverlayOpaque || gateFadeOpaque;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outScreenOccludedLoading = false;
        *outBundleStreamBusy      = false;
        *outAllowSparePoolFill    = false;
        *outOpaqueOverlay         = false;
        return false;
    }
}

ru::frostbite::LoadingModeState RefreshTurboSliceDecisionCallback() noexcept {
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_turboGlobalsVerified.load(std::memory_order_acquire)) {
        ru::state::SetLoadingBurstWindowActive(false);
        ru::state::SetOpaqueLoadingOverlayActive(false);
        return {};
    }
    bool screenOccluded = false;
    bool bundleBusy = false;
    bool allowSparePoolFill = false;
    bool opaqueOverlay = false;
    EvaluateLoadingModeSeh(&screenOccluded, &bundleBusy, &allowSparePoolFill, &opaqueOverlay);
    ru::state::SetLoadingBurstWindowActive(screenOccluded);
    ru::state::SetOpaqueLoadingOverlayActive(opaqueOverlay);
    return {screenOccluded, bundleBusy, allowSparePoolFill};
}

void SyncUiCppScreensDeltaTimeSeh(float dtSeconds) noexcept {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0f) {
        return;
    }
    __try {
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (!ru::seh::IsPlausibleUserPtr(uiSys)) {
            return;
        }
        const auto writeScreenDt = [dtSeconds](uintptr_t screenAddr) noexcept {
            if (ru::seh::IsPlausibleUserPtr(screenAddr)) {
                *reinterpret_cast<float*>(screenAddr + kOffUiCppScreenDeltaTime) = dtSeconds;
            }
        };

        const uintptr_t uiLoad = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysLoadingScreen);
        if (ru::seh::IsPlausibleUserPtr(uiLoad)) {
            writeScreenDt(*reinterpret_cast<const uintptr_t*>(uiLoad + kOffUiLoadingScreenInst));
        }

        const uintptr_t subMgr = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysSubtitlesMgr);
        if (ru::seh::IsPlausibleUserPtr(subMgr)) {
            writeScreenDt(*reinterpret_cast<const uintptr_t*>(subMgr + 0x08ULL));
        }

        const uintptr_t critMgr = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysCriticalMsgMgr);
        if (ru::seh::IsPlausibleUserPtr(critMgr)) {
            writeScreenDt(*reinterpret_cast<const uintptr_t*>(critMgr + 0x78ULL));
        }

        const uintptr_t autoMgr = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysAutosaveMgr);
        if (ru::seh::IsPlausibleUserPtr(autoMgr)) {
            writeScreenDt(*reinterpret_cast<const uintptr_t*>(autoMgr + 0x08ULL));
        }

        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensEnd);
        if (ru::seh::IsPlausibleUserPtr(beg) && end > beg && ((end - beg) & 7ULL) == 0ULL) {
            const size_t count = (end - beg) / sizeof(uintptr_t);
            if (count <= kMaxUiScreenRenderEntities) {
                const auto* entries = reinterpret_cast<const uintptr_t*>(beg);
                for (size_t i = 0; i < count; ++i) {
                    const uintptr_t sre = entries[i];
                    if (ru::seh::IsPlausibleUserPtr(sre)) {
                        writeScreenDt(*reinterpret_cast<const uintptr_t*>(sre + kOffScreenRenderScreenPtr));
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void OnClientUpdateClearMode0Loading(void* client) noexcept {
    uintptr_t clientLevel = 0;
    if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(client) + kOffClientLevel, clientLevel) &&
        clientLevel != 0) {
        ru::state::SetMode0LoadingActive(false);
    }
}

// ============================================================================
// Local-only ServerGameplayEntity sync countdown fast-path
// ============================================================================

void OnServerSyncDeadlineMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }
    uintptr_t serverCtx = 0ULL;
    uintptr_t serverPeer = 0ULL;
    uintptr_t connsBegin = 0ULL;
    uintptr_t connsEnd = 0ULL;
    if (!ru::seh::SafeReadPtr(kGlobalServerGameContext, serverCtx) || !ru::seh::IsPlausibleUserPtr(serverCtx) ||
        !ru::seh::SafeReadPtr(serverCtx + kOffServerCtxPeer, serverPeer) || !ru::seh::IsPlausibleUserPtr(serverPeer) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsBegin, connsBegin) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsEnd, connsEnd) ||
        connsEnd < connsBegin || ((connsEnd - connsBegin) & 7ULL) != 0ULL) {
        return;
    }
    const uint64_t connCount = (connsEnd - connsBegin) >> 3ULL;
    // Preserve the stock 5.0 s sync countdown whenever remote multiplayer peers are connected.
    if (connCount > 1ULL) {
        return;
    }
    const double origDeadline = ctx.xmm0.f64[0];
    if (!std::isfinite(origDeadline)) {
        return;
    }
    ctx.xmm0.f64[0] = origDeadline - 4.95;
}

// ============================================================================
// LocalSocket-only PacketSocket + TimeSync fast-path
// ============================================================================

enum class LocalPacketSocketKind : uint8_t {
    None = 0,
    PureLocal = 1,
    RoutePlannerLocal = 2,
};

LocalPacketSocketKind ClassifyLocalPacketSocket(uintptr_t pktSock) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(pktSock)) {
        return LocalPacketSocketKind::None;
    }
    uintptr_t sock = 0ULL;
    uintptr_t vft  = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockUdpSocket, sock) ||
        !ru::seh::IsPlausibleUserPtr(sock) ||
        !ru::seh::SafeReadPtr(sock, vft)) {
        return LocalPacketSocketKind::None;
    }
    if (vft == kVtableLocalSocket) {
        return LocalPacketSocketKind::PureLocal;
    }
    if (vft == kVtableRoutePlannerSocket) {
        uintptr_t innerSock = 0ULL;
        uintptr_t innerVft  = 0ULL;
        if (ru::seh::SafeReadPtr(sock + kOffRoutePlannerLocalSock, innerSock) &&
            ru::seh::IsPlausibleUserPtr(innerSock) &&
            ru::seh::SafeReadPtr(innerSock, innerVft) &&
            innerVft == kVtableLocalSocket) {
            return LocalPacketSocketKind::RoutePlannerLocal;
        }
    }
    return LocalPacketSocketKind::None;
}

bool IsLocalSocketPacketSocket(uintptr_t pktSock) noexcept {
    return ClassifyLocalPacketSocket(pktSock) != LocalPacketSocketKind::None;
}

bool IsRoutePlannerPeerLocal(uintptr_t pktSock, uint16_t peerId) noexcept {
    const uintptr_t sentinel = pktSock + kOffPktSockPeerTreeSentinel;
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockPeerTreeRoot, node)) {
        return false;
    }
    node &= ~1ULL;
    uintptr_t candidate = sentinel;
    for (uint32_t depth = 0u; depth < 32u && node != 0ULL && ru::seh::IsPlausibleUserPtr(node); ++depth) {
        uint16_t nodeKey = 0u;
        if (!ru::seh::SafeReadU16(node + kOffPktSockTreeNodeKey, nodeKey)) {
            return false;
        }
        uintptr_t nextNode = 0ULL;
        if (nodeKey < peerId) {
            if (!ru::seh::SafeReadPtr(node, nextNode)) {
                return false;
            }
        } else {
            candidate = node;
            if (!ru::seh::SafeReadPtr(node + 0x08ULL, nextNode)) {
                return false;
            }
        }
        node = nextNode;
    }
    if (candidate == sentinel) {
        return false;
    }
    uint16_t candKey = 0u;
    uintptr_t peerSlot = 0ULL;
    uint8_t addrLen = 0u;
    uint32_t routeHeader = 0u;
    if (!ru::seh::SafeReadU16(candidate + kOffPktSockTreeNodeKey, candKey) ||
        candKey != peerId ||
        !ru::seh::SafeReadPtr(candidate + kOffPktSockTreeNodeVal, peerSlot) ||
        !ru::seh::IsPlausibleUserPtr(peerSlot) ||
        !ru::seh::SafeReadU8(peerSlot + kOffPktSockPeerAddrLen, addrLen) ||
        !ru::seh::SafeReadU32(peerSlot + kOffPktSockPeerAddr, routeHeader)) {
        return false;
    }
    return addrLen >= 4u && (routeHeader & 3u) == 0u;
}

bool HasOnlyLocalRoutePlannerPeers(uintptr_t pktSock) noexcept {
    uintptr_t root = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockPeerTreeRoot, root)) {
        return false;
    }
    root &= ~1ULL;
    if (root == 0ULL) {
        return true;
    }
    if (!ru::seh::IsPlausibleUserPtr(root)) {
        return false;
    }

    uintptr_t stack[8]{};
    uint32_t sp = 0u;
    stack[sp++] = root;
    uint32_t visited = 0u;
    while (sp > 0u) {
        if (visited >= 1u) {
            return false;
        }
        const uintptr_t node = stack[--sp];
        ++visited;
        uintptr_t peerSlot = 0ULL;
        uint8_t addrLen = 0u;
        uint32_t routeHeader = 0u;
        if (!ru::seh::SafeReadPtr(node + kOffPktSockTreeNodeVal, peerSlot) ||
            !ru::seh::IsPlausibleUserPtr(peerSlot) ||
            !ru::seh::SafeReadU8(peerSlot + kOffPktSockPeerAddrLen, addrLen) ||
            !ru::seh::SafeReadU32(peerSlot + kOffPktSockPeerAddr, routeHeader)) {
            return false;
        }
        if (addrLen >= 4u && (routeHeader & 3u) != 0u) {
            return false;
        }
        uintptr_t left = 0ULL;
        uintptr_t right = 0ULL;
        if (!ru::seh::SafeReadPtr(node, left) || !ru::seh::SafeReadPtr(node + 0x08ULL, right)) {
            return false;
        }
        if (left != 0ULL) {
            if (!ru::seh::IsPlausibleUserPtr(left) || sp >= 8u) {
                return false;
            }
            stack[sp++] = left;
        }
        if (right != 0ULL) {
            if (!ru::seh::IsPlausibleUserPtr(right) || sp >= 8u) {
                return false;
            }
            stack[sp++] = right;
        }
    }
    return true;
}

bool IsLocalSocketConnectionPeer(uintptr_t connPeer) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(connPeer)) {
        return false;
    }
    uintptr_t tp      = 0ULL;
    uintptr_t tpVft   = 0ULL;
    uintptr_t pktSock = 0ULL;
    if (!ru::seh::SafeReadPtr(connPeer + kOffConnPeerTransportPeer, tp) ||
        !ru::seh::IsPlausibleUserPtr(tp) ||
        !ru::seh::SafeReadPtr(tp, tpVft) ||
        tpVft != kVtableTransportPeer ||
        !ru::seh::SafeReadPtr(tp + kOffTransportPeerPacketSocketPtr, pktSock)) {
        return false;
    }
    const LocalPacketSocketKind kind = ClassifyLocalPacketSocket(pktSock);
    if (kind == LocalPacketSocketKind::PureLocal) {
        return true;
    }
    if (kind == LocalPacketSocketKind::RoutePlannerLocal) {
        uint16_t peerId = 0u;
        return ru::seh::SafeReadU16(connPeer + kOffConnPeerId, peerId) &&
               IsRoutePlannerPeerLocal(pktSock, peerId);
    }
    return false;
}

bool IsLocalSocketEngineConnPeer(uintptr_t engineConnAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(engineConnAddr)) {
        return false;
    }
    uintptr_t tc = 0ULL;
    if (ru::seh::SafeReadPtr(engineConnAddr + kOffConnStreamTransportPeer, tc) &&
        IsLocalSocketConnectionPeer(tc)) {
        return true;
    }
    if (ru::seh::SafeReadPtr(engineConnAddr + kOffConnMainTransportPeer, tc) &&
        IsLocalSocketConnectionPeer(tc)) {
        return true;
    }
    return false;
}

// ============================================================================
// Pipelined Server SubLevel loading
// ============================================================================

void PreRequestSubLevelNodes(uintptr_t listHead, void* subLevelMgr, uint32_t maxAhead) noexcept {
    if (!g_requestSubLevelVerified.load(std::memory_order_acquire) || !ru::seh::IsPlausibleUserPtr(listHead) || !subLevelMgr) {
        return;
    }
    uintptr_t headNode = 0ULL;
    if (!ru::seh::SafeReadPtr(listHead, headNode) || headNode == listHead || !ru::seh::IsPlausibleUserPtr(headNode)) {
        return;
    }
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(headNode, node)) {
        return;
    }
    const auto requestSubLevel = reinterpret_cast<FnRequestSubLevel>(kAddrRequestSubLevel);
    for (uint32_t i = 0u; i < maxAhead && node != listHead && ru::seh::IsPlausibleUserPtr(node); ++i) {
        uintptr_t entryPtr = 0ULL;
        if (!ru::seh::SafeReadPtr(node + kOffSubLevelNodeEntryPtr, entryPtr)) {
            break;
        }
        if (entryPtr == 0ULL) {
            uint64_t assetPath = 0ULL;
            uint16_t compParam = 0u;
            uint32_t extra20   = 0u;
            uint32_t extra24   = 0u;
            uint32_t extra28   = 0u;
            if (!ru::seh::SafeReadPtr(node + kOffSubLevelNodePathPtr, assetPath) ||
                !ru::seh::SafeReadU16(node + kOffSubLevelNodeCompParam, compParam) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra20, extra20) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra24, extra24) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra28, extra28)) {
                break;
            }
            SubLevelRequestQuery query{};
            query.assetPath   = assetPath;
            query.invalidComp = 0xFFFFu;
            query.compParam   = compParam;
            query.flags18     = 0x0100u;
            query.extra20     = extra20;
            query.extra24     = extra24;
            query.extra28     = extra28;

            uintptr_t outEntry = 0ULL;
            (void)requestSubLevel(subLevelMgr, &outEntry, &query);
            if (ru::seh::IsPlausibleUserPtr(outEntry)) {
                (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(node + kOffSubLevelNodeEntryPtr, outEntry);
            }
        }
        uintptr_t nextNode = 0ULL;
        if (!ru::seh::SafeReadPtr(node, nextNode)) {
            break;
        }
        node = nextNode;
    }
}

uint64_t __fastcall Hooked_ServerSubLevelStep(
    void* loaderCtx,
    void* loadState,
    void* worldCtx,
    void* subLevelMgr) {
    ScopedLoadingHookCall activeGuard;
    uint64_t ret = (*g_serverSubLevelStepHook)
        ? g_serverSubLevelStepHook->call<uint64_t>(loaderCtx, loadState, worldCtx, subLevelMgr)
        : 0ULL;
    const uintptr_t loadStateAddr = reinterpret_cast<uintptr_t>(loadState);
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !ru::seh::IsPlausibleUserPtr(loadStateAddr) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(subLevelMgr)) ||
        (ret & 0xFFULL) != 0ULL) {
        return ret;
    }

    const uintptr_t listHead = loadStateAddr + kOffLoadStateSubLevelList;
    PreRequestSubLevelNodes(listHead, subLevelMgr, kSubLevelLookaheadLimit);

    for (uint32_t iter = 0u; iter < kSubLevelMaxPopPerTick && (ret & 0xFFULL) == 0ULL; ++iter) {
        uintptr_t headNode = 0ULL;
        if (!ru::seh::SafeReadPtr(listHead, headNode) || headNode == listHead || !ru::seh::IsPlausibleUserPtr(headNode)) {
            break;
        }
        uint8_t inFlight = 0u;
        uintptr_t entry = 0ULL;
        if (!ru::seh::SafeReadU8(loadStateAddr + kOffLoadStateSubLevelInFlight, inFlight) ||
            inFlight == 0u ||
            !ru::seh::SafeReadPtr(headNode + kOffSubLevelNodeEntryPtr, entry) ||
            !ru::seh::IsPlausibleUserPtr(entry)) {
            break;
        }
        int32_t state = 0;
        uint16_t compId = 0u;
        if (!ru::seh::SafeReadI32(entry + kOffSubLevelEntryState, state) ||
            !ru::seh::SafeReadU16(entry + kOffSubLevelEntryCompId, compId)) {
            break;
        }
        if (static_cast<uint32_t>(state - 2) <= 1u && compId != kInvalidSubLevelCompId) {
            ret = g_serverSubLevelStepHook->call<uint64_t>(loaderCtx, loadState, worldCtx, subLevelMgr);
            if ((ret & 0xFFULL) == 0ULL) {
                PreRequestSubLevelNodes(listHead, subLevelMgr, kSubLevelLookaheadLimit);
            }
            continue;
        }
        break;
    }
    return ret;
}

void OverrideRoutePlannerTickInterval(uintptr_t pktAddr) noexcept {
    uint32_t rawBits = 0u;
    if (!ru::seh::SafeReadU32(pktAddr + kOffPktSockTickInterval, rawBits)) {
        return;
    }
    float curTick = 0.0f;
    std::memcpy(&curTick, &rawBits, sizeof(curTick));

    AcquireSRWLockExclusive(&g_routePlannerTickLock);
    SavedRoutePlannerTickEntry* target = nullptr;
    for (auto& entry : g_routePlannerTickEntries) {
        if (entry.pktSock == pktAddr) {
            target = &entry;
            break;
        }
    }
    if (!target) {
        for (auto& entry : g_routePlannerTickEntries) {
            if (entry.pktSock == 0ULL) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) {
        for (auto& entry : g_routePlannerTickEntries) {
            if (!entry.overridden) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) {
        target = &g_routePlannerTickEntries[g_routePlannerTickNextEvict++ % 8u];
        if (target->overridden) {
            target->overridden = false;
            g_routePlannerOverriddenCount.fetch_sub(1u, std::memory_order_release);
        }
        target->pktSock           = 0ULL;
        target->savedTickInterval = 0.0f;
    } else if (target->pktSock != pktAddr) {
        target->savedTickInterval = 0.0f;
    }
    if (curTick > 0.0f && curTick <= 10.0f) {
        target->savedTickInterval = curTick;
    }
    if (!target->overridden) {
        g_routePlannerOverriddenCount.fetch_add(1u, std::memory_order_release);
    }
    target->pktSock    = pktAddr;
    target->overridden = true;
    ReleaseSRWLockExclusive(&g_routePlannerTickLock);

    (void)ru::seh::WriteFieldSafeNoProtect<float>(pktAddr + kOffPktSockTickInterval, 0.0f);
}

void RestoreRoutePlannerTickInterval(uintptr_t pktAddr) noexcept {
    if (g_routePlannerOverriddenCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    float saved = 0.0f;
    bool found  = false;
    AcquireSRWLockExclusive(&g_routePlannerTickLock);
    for (auto& entry : g_routePlannerTickEntries) {
        if (entry.pktSock == pktAddr && entry.overridden) {
            saved            = entry.savedTickInterval;
            entry.overridden = false;
            g_routePlannerOverriddenCount.fetch_sub(1u, std::memory_order_release);
            found            = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_routePlannerTickLock);
    if (!found || saved <= 0.0f) {
        return;
    }

    uint32_t rawBits = 0u;
    if (!ru::seh::SafeReadU32(pktAddr + kOffPktSockTickInterval, rawBits)) {
        return;
    }
    float curTick = 0.0f;
    std::memcpy(&curTick, &rawBits, sizeof(curTick));
    if (curTick == 0.0f) {
        (void)ru::seh::WriteFieldSafeNoProtect<float>(pktAddr + kOffPktSockTickInterval, saved);
    }
}

void __fastcall Hooked_PacketSocketUpdate(void* self, float seconds) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t pktAddr = reinterpret_cast<uintptr_t>(self);
    const LocalPacketSocketKind kind = ClassifyLocalPacketSocket(pktAddr);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        if (kind == LocalPacketSocketKind::PureLocal) {
            if (!IsClientInGameState()) {
                OverrideRoutePlannerTickInterval(pktAddr);
            } else {
                RestoreRoutePlannerTickInterval(pktAddr);
            }
        } else if (kind == LocalPacketSocketKind::RoutePlannerLocal) {
            if (!IsClientInGameState() && HasOnlyLocalRoutePlannerPeers(pktAddr)) {
                OverrideRoutePlannerTickInterval(pktAddr);
            } else {
                RestoreRoutePlannerTickInterval(pktAddr);
            }
        }
    } else if (kind == LocalPacketSocketKind::PureLocal ||
               kind == LocalPacketSocketKind::RoutePlannerLocal) {
        RestoreRoutePlannerTickInterval(pktAddr);
    }
    if (*g_packetSocketUpdateHook) {
        g_packetSocketUpdateHook->call<void>(self, seconds);
    }
}

void __fastcall Hooked_StartTimeSync(void* self, double param1, double pingInterval) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        IsLocalSocketConnectionPeer(reinterpret_cast<uintptr_t>(self))) {
        pingInterval = 0.0001;
    }
    if (*g_startTimeSyncHook) {
        g_startTimeSyncHook->call<void>(self, param1, pingInterval);
    }
}

void MarkLocalPeerConnectionsReadyToSend(uintptr_t peerAddr) noexcept {
    const uintptr_t sentinel = peerAddr + kOffEnginePeerConnSentinel;
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(peerAddr + kOffEnginePeerConnHead, node)) {
        return;
    }
    for (uint32_t i = 0u; i < 2u && node != sentinel && ru::seh::IsPlausibleUserPtr(node); ++i) {
        uintptr_t conn = 0ULL;
        if (ru::seh::SafeReadPtr(node + kOffEnginePeerConnNodeVal, conn) &&
            ru::seh::IsPlausibleUserPtr(conn) &&
            IsLocalSocketEngineConnPeer(conn)) {
            (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(conn + kOffEngineConnReadyToSend, 1U);
        }
        uintptr_t nextNode = 0ULL;
        if (!ru::seh::SafeReadPtr(node, nextNode)) {
            break;
        }
        node = nextNode;
    }
}

void __fastcall Hooked_MainWaitForServerJob(void* self) {
    ScopedLoadingHookCall activeGuard;
    if (*g_mainWaitForServerJobHook) {
        g_mainWaitForServerJobHook->call<void>(self);
    }
    const uintptr_t mainAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(mainAddr)) {
        return;
    }

    uintptr_t clientAddr = 0ULL;
    const bool hasClient = ru::seh::SafeReadPtr(mainAddr + kOffMainClient, clientAddr) && ru::seh::IsPlausibleUserPtr(clientAddr);
    g_clientPtr.store(hasClient ? clientAddr : 0ULL, std::memory_order_release);

    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_handshakePumpHelpersVerified.load(std::memory_order_acquire) ||
        !hasClient) {
        return;
    }

    uintptr_t serverAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(mainAddr + kOffMainServer, serverAddr) || !ru::seh::IsPlausibleUserPtr(serverAddr)) {
        return;
    }

    uint32_t clientState = 0u;
    if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState) || clientState != 6u) {
        return;
    }

    const uintptr_t pendingListAddr = clientAddr + kOffClientPendingLevelList;
    uintptr_t pendingHead = 0ULL;
    if (!ru::seh::SafeReadPtr(pendingListAddr, pendingHead) || pendingHead != pendingListAddr) {
        return;
    }

    uintptr_t serverPeer = 0ULL;
    uintptr_t clientNetMgr = 0ULL;
    uintptr_t clientPeer = 0ULL;
    uintptr_t connsBegin = 0ULL;
    uintptr_t connsEnd = 0ULL;
    uintptr_t serverPktSock = 0ULL;
    uintptr_t clientPktSock = 0ULL;
    if (!ru::seh::SafeReadPtr(serverAddr + kOffServerPeer, serverPeer) || !ru::seh::IsPlausibleUserPtr(serverPeer) ||
        !ru::seh::SafeReadPtr(clientAddr + kOffClientNetMgr, clientNetMgr) || !ru::seh::IsPlausibleUserPtr(clientNetMgr) ||
        !ru::seh::SafeReadPtr(clientNetMgr + kOffClientNetMgrPeer, clientPeer) || !ru::seh::IsPlausibleUserPtr(clientPeer) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsBegin, connsBegin) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsEnd, connsEnd) ||
        connsEnd < connsBegin || ((connsEnd - connsBegin) & 7ULL) != 0ULL) {
        return;
    }

    // Preserve stock network pacing whenever remote peers are connected.
    if (((connsEnd - connsBegin) >> 3ULL) > 1ULL) {
        return;
    }

    if (!ru::seh::SafeReadPtr(serverPeer + kOffEnginePeerPacketSocket, serverPktSock) ||
        !ru::seh::SafeReadPtr(clientPeer + kOffEnginePeerPacketSocket, clientPktSock) ||
        !IsLocalSocketPacketSocket(serverPktSock) ||
        !IsLocalSocketPacketSocket(clientPktSock)) {
        return;
    }

    uintptr_t clientCtx = 0ULL;
    uintptr_t serverCtx = 0ULL;
    if (!ru::seh::SafeReadPtr(clientAddr + kOffClientGameContext, clientCtx) || !ru::seh::IsPlausibleUserPtr(clientCtx) ||
        !ru::seh::SafeReadPtr(kGlobalServerGameContext, serverCtx) || !ru::seh::IsPlausibleUserPtr(serverCtx)) {
        return;
    }

    const auto setThreadCtx = reinterpret_cast<FnGameContextSetThread>(kAddrGameContextSetThread);
    const auto peerUpdate   = reinterpret_cast<FnEnginePeerUpdate>(kAddrEnginePeerUpdate);
    const auto peerRecv     = reinterpret_cast<FnEnginePeerRecv>(kAddrEnginePeerRecv);
    const auto peerPulse    = reinterpret_cast<FnEnginePeerSendPulse>(kAddrEnginePeerSendPulse);

    for (uint32_t round = 0u; round < kMaxLocalHandshakePumpRounds; ++round) {
        (void)setThreadCtx(reinterpret_cast<void*>(serverCtx));
        peerUpdate(reinterpret_cast<void*>(serverPeer), 0.0f);
        peerRecv(reinterpret_cast<void*>(serverPeer));
        MarkLocalPeerConnectionsReadyToSend(serverPeer);
        peerPulse(reinterpret_cast<void*>(serverPeer));

        (void)setThreadCtx(reinterpret_cast<void*>(clientCtx));
        peerUpdate(reinterpret_cast<void*>(clientPeer), 0.0f);
        peerRecv(reinterpret_cast<void*>(clientPeer));
        MarkLocalPeerConnectionsReadyToSend(clientPeer);
        peerPulse(reinterpret_cast<void*>(clientPeer));

        if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState) || clientState != 6u) {
            break;
        }
        if (!ru::seh::SafeReadPtr(pendingListAddr, pendingHead) || pendingHead != pendingListAddr) {
            break;
        }
    }
    (void)setThreadCtx(reinterpret_cast<void*>(clientCtx));
}

bool SafeReadF64Local(uintptr_t addr, double& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || addr > (kMaxValidUserAddr - sizeof(double))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const double*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall Hooked_UpdateClockSkewMedian(void* self, double param2, double param3) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t peerAddr = reinterpret_cast<uintptr_t>(self);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        IsLocalSocketConnectionPeer(peerAddr)) {
        uint8_t ready = 1u;
        if (ru::seh::SafeReadU8(peerAddr + kOffConnPeerSamplesReady, ready) && ready == 0u) {
            uintptr_t bufAddr = 0ULL;
            double sample = 0.0;
            if (ru::seh::SafeReadPtr(peerAddr + kOffConnPeerSampleBufPtr, bufAddr) &&
                ru::seh::IsPlausibleUserPtr(bufAddr) &&
                SafeReadF64Local(peerAddr + kOffConnPeerRttSample, sample) &&
                std::isfinite(sample)) {
                bool allWritten = true;
                for (size_t i = 0; i < 16u; ++i) {
                    if (!ru::seh::WriteFieldSafeNoProtect<double>(bufAddr + i * sizeof(double), sample)) {
                        allWritten = false;
                        break;
                    }
                }
                if (allWritten) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(
                        peerAddr + kOffConnPeerSampleIndex, 15u);
                }
            }
        }
    }
    if (*g_updateClockSkewHook) {
        g_updateClockSkewHook->call<void>(self, param2, param3);
    }
}

// ============================================================================
// UiLoadingScreen Hold Removal & LoadingScreenHost Bundle Cache
// ============================================================================

bool CopySafeCstrBounded(uintptr_t addr, char* outBuf, size_t cap) noexcept {
    if (!outBuf || cap == 0u) {
        return false;
    }
    outBuf[0] = '\0';
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        const char* s = reinterpret_cast<const char*>(addr);
        size_t i = 0u;
        for (; i + 1u < cap; ++i) {
            const char c = s[i];
            if (c == '\0') {
                break;
            }
            outBuf[i] = c;
        }
        outBuf[i] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
        return false;
    }
}

bool IsLoadingScreenHostBundle(uintptr_t uiLoadAddr) noexcept {
    uintptr_t namePtr = 0ULL;
    if (!ru::seh::SafeReadPtr(uiLoadAddr + kOffUiLoadingBundleName, namePtr) || !ru::seh::IsPlausibleUserPtr(namePtr)) {
        return false;
    }
    char nameBuf[96]{};
    if (!CopySafeCstrBounded(namePtr, nameBuf, sizeof(nameBuf))) {
        return false;
    }
    return ContainsAsciiIgnoreCaseBounded(nameBuf, "LoadingScreenHost", sizeof(nameBuf));
}

void ClearUiLoadingHostCache() noexcept {
    g_uiLoadingHostCached.store(false, std::memory_order_release);
    g_uiLoadingHostObj.store(0ULL, std::memory_order_release);
}

void OnUiLoadingUnmountMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        g_clientUnloadingLevel.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t uiLoadAddr = ctx.rbx;
    if (!ru::seh::IsPlausibleUserPtr(uiLoadAddr) || !IsLoadingScreenHostBundle(uiLoadAddr)) {
        return;
    }
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingPendingOp, 0U);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingState, 1U);
    g_uiLoadingHostObj.store(uiLoadAddr, std::memory_order_release);
    g_uiLoadingHostCached.store(true, std::memory_order_release);
    ctx.rip = kAddrUiLoadingUpdateEpilogue;
}

void __fastcall Hooked_UiLoadingUpdate(void* self, float dt) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t sAddr = reinterpret_cast<uintptr_t>(self);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        g_uiLoadingHostCached.load(std::memory_order_acquire) &&
        sAddr == g_uiLoadingHostObj.load(std::memory_order_acquire)) {
        uint32_t state = 0u;
        uint8_t wantShown = 0u;
        uint32_t pendingOp = 0u;
        if (ru::seh::SafeReadU32(sAddr + kOffUiLoadingState, state) &&
            ru::seh::SafeReadU8(sAddr + kOffUiLoadingWantShown, wantShown) &&
            ru::seh::SafeReadU32(sAddr + kOffUiLoadingPendingOp, pendingOp) &&
            state == 1u && wantShown != 0u && pendingOp == 0u) {
            if (IsLoadingScreenHostBundle(sAddr)) {
                (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(sAddr + kOffUiLoadingBackgroundReady, 0u);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingState, 3U);
            } else {
                ClearUiLoadingHostCache();
                uint16_t compId = 0u;
                if (g_unmountCompAsyncVerified.load(std::memory_order_acquire) &&
                    ru::seh::SafeReadU16(sAddr + kOffUiLoadingCompartmentId, compId) &&
                    compId == kUiLoadingCompartmentId) {
                    uint32_t outOp = 0u;
                    (void)reinterpret_cast<FnUnmountCompAsync>(kAddrUnmountCompartmentAsync)(
                        &outOp, kUiLoadingCompartmentId, 0U);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingPendingOp, outOp);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingState, 7U);
                }
            }
        }
    }
    if (*g_uiLoadingUpdateHook) {
        g_uiLoadingUpdateHook->call<void>(self, dt);
    }
    (void)ru::frostbite::RefreshLoadingMode();
}

void __fastcall Hooked_UiLoadingFlushUnmount(void* self) {
    ScopedLoadingHookCall activeGuard;
    ClearUiLoadingHostCache();
    if (*g_uiLoadingFlushUnmountHook) {
        g_uiLoadingFlushUnmountHook->call<void>(self);
    }
}

void __fastcall Hooked_ClientUnloadLevel(void* self, void* a2, void* a3, void* a4) {
    ScopedLoadingHookCall activeGuard;
    struct UnloadGuard {
        UnloadGuard() noexcept { g_clientUnloadingLevel.store(true, std::memory_order_release); }
        ~UnloadGuard() noexcept { g_clientUnloadingLevel.store(false, std::memory_order_release); }
    } unloadGuard;

    if (g_uiLoadingHostCached.exchange(false, std::memory_order_acq_rel)) {
        const uintptr_t uiLoadAddr = g_uiLoadingHostObj.exchange(0ULL, std::memory_order_acq_rel);
        if (g_unmountCompAsyncVerified.load(std::memory_order_acquire) && ru::seh::IsPlausibleUserPtr(uiLoadAddr)) {
            uint32_t state = 0u;
            uint32_t pendingOp = 0u;
            uint16_t compId = 0u;
            if (ru::seh::SafeReadU32(uiLoadAddr + kOffUiLoadingState, state) &&
                ru::seh::SafeReadU32(uiLoadAddr + kOffUiLoadingPendingOp, pendingOp) &&
                ru::seh::SafeReadU16(uiLoadAddr + kOffUiLoadingCompartmentId, compId) &&
                state == 1u && pendingOp == 0u && compId == kUiLoadingCompartmentId) {
                uint32_t outOp = 0u;
                (void)reinterpret_cast<FnUnmountCompAsync>(kAddrUnmountCompartmentAsync)(
                    &outOp, kUiLoadingCompartmentId, 0U);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingPendingOp, outOp);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingState, 7U);
            }
        }
    }

    if (*g_clientUnloadLevelHook) {
        g_clientUnloadLevelHook->call<void>(self, a2, a3, a4);
    }
}

bool __fastcall Hooked_UiLoadingShow(void* self, bool immediate) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        // Force ShowImmediate ([self + 0xC8] = 0.0f): getOverlayAlpha (0x1407AE010) renders 100%
        // opaque on frame 1 and OnShown (0x1407B2E71) still waits for Scaleform visual readiness
        // ([self + 0x118] == 1), removing the extra 300 ms State 4 timer wait.
        immediate = true;
    }
    return (*g_uiLoadingShowHook) ? g_uiLoadingShowHook->call<bool>(self, immediate) : false;
}

bool __fastcall Hooked_UiLoadingHide(void* self, bool immediate) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        ru::state::SetOpaqueLoadingOverlayActive(false);
        // Force HideImmediate ([self + 0xC8] = 0.0f): removes the 300 ms post-load State 6 hold
        // after StreamingGateMgr has already finished and prevents %s_UiLoadingSp from unmounting
        // synchronously 300 ms into live gameplay.
        immediate = true;
    }
    return (*g_uiLoadingHideHook) ? g_uiLoadingHideHook->call<bool>(self, immediate) : false;
}

} // namespace

void InstallLoadingFix(bool fastLoading) {
    g_fastLoadingEnabled.store(fastLoading, std::memory_order_release);

    if (!fastLoading) {
        ru::frostbite::SetEngineLoadingOptEnabled(false);
        ru::state::SetLoadingBurstWindowActive(false);
        ru::state::SetOpaqueLoadingOverlayActive(false);
        ru::state::SetMode0LoadingActive(false);
        log::Debug("LoadingFix: FastLoading is disabled; skipping loading speedups.");
        return;
    }

    if (!mem::IsMainExecutableRivalsX64()) {
        ru::frostbite::SetEngineLoadingOptEnabled(false);
        ru::state::SetLoadingBurstWindowActive(false);
        ru::state::SetOpaqueLoadingOverlayActive(false);
        ru::state::SetMode0LoadingActive(false);
        return;
    }

    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const bool turboGlobalsOk =
        mem::IsMemoryReadable(kAddrGetUiSystemRef, sizeof(kSigGetUiSystemRef)) &&
        mem::IsMemoryReadable(kAddrStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrGetUiSystemRef), kSigGetUiSystemRef, sizeof(kSigGetUiSystemRef)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrStreamingGateCheckRef), kSigStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) == 0;
    g_turboGlobalsVerified.store(turboGlobalsOk, std::memory_order_release);

    ru::frostbite::SetLoadingModeCallbacks(
        &RefreshTurboSliceDecisionCallback,
        &SyncUiCppScreensDeltaTimeSeh);
    const ru::frostbite::LoadingModeState initialMode = ru::frostbite::RefreshLoadingMode();
    ru::frostbite::SyncLoadingStreamingSettings(
        initialMode.screenOccludedLoading,
        initialMode.allowSparePoolFill);

    if (ru::frostbite::IsDecoupledLoadingInstalled()) {
        ru::events::RegisterOnClientUpdate(&OnClientUpdateClearMode0Loading);
    }

    int installedGroupCount = 0;

    // ------------------------------------------------------------------------
    // Group A2: LocalSocket-only PacketSocket + TimeSync fast-path
    // ------------------------------------------------------------------------
    bool localSyncInstalled = false;
    {
        ru::hooks::HookTransaction txNet;
        txNet.SetDrainCounter(&g_activeHookCalls, 200);
        if (txNet.AddInlineVerified(
                g_packetSocketUpdateHook,
                kAddrPacketSocketUpdate,
                kAddrPacketSocketUpdateEnd,
                kSigPacketSocketUpdate,
                sizeof(kSigPacketSocketUpdate),
                reinterpret_cast<void*>(&Hooked_PacketSocketUpdate),
                "LoadingFix(PacketSocket::update)",
                true) &&
            ru::hooks::VerifyPrologueBytes(
                kAddrStartTimeSync,
                kSigStartTimeSync,
                sizeof(kSigStartTimeSync),
                "LoadingFix(TransportConnectionPeer::startTimeSync)") &&
            txNet.AddInline(
                g_startTimeSyncHook,
                kAddrStartTimeSync,
                reinterpret_cast<void*>(&Hooked_StartTimeSync),
                "LoadingFix(TransportConnectionPeer::startTimeSync)") &&
            txNet.AddInlineVerified(
                g_updateClockSkewHook,
                kAddrUpdateClockSkewMedian,
                kAddrUpdateClockSkewMedianEnd,
                kSigUpdateClockSkewMedian,
                sizeof(kSigUpdateClockSkewMedian),
                reinterpret_cast<void*>(&Hooked_UpdateClockSkewMedian),
                "LoadingFix(TransportConnectionPeer::updateClockSkewMedian)",
                true)) {
            txNet.Commit();
            localSyncInstalled = true;
            ++installedGroupCount;
            log::Debug("LoadingFix: LocalSocket-only PacketSocket + TimeSync fast-path armed (AllDrive UDP untouched).");
        } else {
            txNet.Rollback();
            log::Warn("LoadingFix: LocalSocket handshake fast-path verification failed; rolled back.");
        }
    }

    // ------------------------------------------------------------------------
    // Group A4: Pipelined Server SubLevel loading (lookahead + same-tick pops)
    // ------------------------------------------------------------------------
    bool subLevelPipelineInstalled = false;
    const bool reqSubLevelOk =
        ru::hooks::VerifyFunctionPdata(kAddrRequestSubLevel, kAddrRequestSubLevelEnd, "LoadingFix(ServerSubLevel::request)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrRequestSubLevel, kSigRequestSubLevel, sizeof(kSigRequestSubLevel), "LoadingFix(ServerSubLevel::request)");
    g_requestSubLevelVerified.store(reqSubLevelOk, std::memory_order_release);
    if (reqSubLevelOk &&
        ru::hooks::VerifyFunctionPdata(kAddrServerSubLevelStep, kAddrServerSubLevelStepEnd, "LoadingFix(ServerSubLevel::step)", true)) {
        ru::hooks::HookTransaction txSl;
        txSl.SetDrainCounter(&g_activeHookCalls, 200);
        if (txSl.AddInlineVerified(
                g_serverSubLevelStepHook,
                kAddrServerSubLevelStep,
                kAddrServerSubLevelStepEnd,
                kSigServerSubLevelStep,
                sizeof(kSigServerSubLevelStep),
                reinterpret_cast<void*>(&Hooked_ServerSubLevelStep),
                "LoadingFix(ServerSubLevel::step)",
                true)) {
            txSl.Commit();
            subLevelPipelineInstalled = true;
            ++installedGroupCount;
            log::Debug("LoadingFix: Pipelined Server SubLevel loading armed (lookahead=%u, maxPop=%u).",
                       kSubLevelLookaheadLimit, kSubLevelMaxPopPerTick);
        } else {
            txSl.Rollback();
            log::Warn("LoadingFix: Server SubLevel step hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: Server SubLevel .pdata or signature mismatch; skipping SubLevel pipelining.");
    }

    // ------------------------------------------------------------------------
    // Group A5: Local-only ServerGameplayEntity sync countdown fast-path
    // ------------------------------------------------------------------------
    bool serverSyncFastInstalled = false;
    if (ru::hooks::VerifyFunctionPdata(
            kAddrServerSyncEnterBegin,
            kAddrServerSyncEnterEnd,
            "LoadingFix(ServerGameplayEntity::onEnterSyncState)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrServerSyncAdd5,
            kSigServerSyncAdd5,
            sizeof(kSigServerSyncAdd5),
            "LoadingFix(ServerGameplayEntity::syncAdd5)")) {
        ru::hooks::HookTransaction txSync;
        txSync.SetDrainCounter(&g_activeHookCalls, 200);
        if (txSync.AddMidVerified(
                g_serverSyncDeadlineHook,
                kAddrServerSyncDeadlineMid,
                kSigServerSyncDeadlineMid,
                sizeof(kSigServerSyncDeadlineMid),
                &OnServerSyncDeadlineMid,
                "LoadingFix(ServerGameplayEntity::syncDeadline)")) {
            txSync.Commit();
            serverSyncFastInstalled = true;
            ++installedGroupCount;
            log::Debug("LoadingFix: Local-only ServerGameplayEntity sync countdown fast-path armed (5.0s -> 0.05s; remote MP untouched).");
        } else {
            txSync.Rollback();
            log::Warn("LoadingFix: ServerGameplayEntity sync countdown hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: ServerGameplayEntity::onEnterSyncState .pdata or signature mismatch; skipping sync fast-path.");
    }

    // ------------------------------------------------------------------------
    // Group A6: Local-only handshake pump on Main::waitForServerJob
    // ------------------------------------------------------------------------
    bool handshakePumpInstalled = false;
    const bool handshakePumpHelpersOk =
        ru::hooks::VerifyPrologueBytes(
            kAddrGameContextSetThread,
            kSigGameContextSetThread,
            sizeof(kSigGameContextSetThread),
            "LoadingFix(GameContext::setCurrentThreadContext)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerUpdate,
            kAddrEnginePeerUpdateEnd,
            "LoadingFix(EnginePeer::update)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerUpdate,
            kSigEnginePeerUpdate,
            sizeof(kSigEnginePeerUpdate),
            "LoadingFix(EnginePeer::update)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerRecv,
            kAddrEnginePeerRecvEnd,
            "LoadingFix(EnginePeer::receivePackets)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerRecv,
            kSigEnginePeerRecv,
            sizeof(kSigEnginePeerRecv),
            "LoadingFix(EnginePeer::receivePackets)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerSendPulse,
            kAddrEnginePeerSendPulseEnd,
            "LoadingFix(EnginePeer::sendPulse)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerSendPulse,
            kSigEnginePeerSendPulse,
            sizeof(kSigEnginePeerSendPulse),
            "LoadingFix(EnginePeer::sendPulse)");
    g_handshakePumpHelpersVerified.store(handshakePumpHelpersOk, std::memory_order_release);
    if (handshakePumpHelpersOk) {
        ru::hooks::HookTransaction txPump;
        txPump.SetDrainCounter(&g_activeHookCalls, 200);
        if (txPump.AddInlineVerified(
                g_mainWaitForServerJobHook,
                kAddrMainWaitForServerJob,
                kAddrMainWaitForServerJobEnd,
                kSigMainWaitForServerJob,
                sizeof(kSigMainWaitForServerJob),
                reinterpret_cast<void*>(&Hooked_MainWaitForServerJob),
                "LoadingFix(Main::waitForServerJob)",
                true)) {
            txPump.Commit();
            handshakePumpInstalled = true;
            ++installedGroupCount;
            log::Debug("LoadingFix: Local-only handshake pump armed on Main::waitForServerJob (maxRounds=%u).",
                       kMaxLocalHandshakePumpRounds);
        } else {
            txPump.Rollback();
            log::Warn("LoadingFix: Main::waitForServerJob hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: Handshake pump helper verification failed; skipping local handshake pump.");
    }

    // ------------------------------------------------------------------------
    // Group C: UiLoadingScreen::show / ::hide 300 ms artificial hold removal
    // ------------------------------------------------------------------------
    if (ru::hooks::VerifyFunctionPdata(kAddrUiLoadingShow, kAddrUiLoadingShowEnd, "LoadingFix(UiLoadingScreen::show)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrUiLoadingHide, kAddrUiLoadingHideEnd, "LoadingFix(UiLoadingScreen::hide)", true) &&
        mem::IsMemoryReadable(kAddrUiLoadingShow, kAddrUiLoadingShowEnd - kAddrUiLoadingShow) &&
        mem::IsMemoryReadable(kAddrUiLoadingHide, kAddrUiLoadingHideEnd - kAddrUiLoadingHide) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingShow), kSigUiLoadingPrologue, sizeof(kSigUiLoadingPrologue)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingHide), kSigUiLoadingPrologue, sizeof(kSigUiLoadingPrologue)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingShowTimer), kSigUiLoadingHoldTimer, sizeof(kSigUiLoadingHoldTimer)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingHideTimer), kSigUiLoadingHoldTimer, sizeof(kSigUiLoadingHoldTimer)) == 0) {
        ru::hooks::HookTransaction txC;
        txC.SetDrainCounter(&g_activeHookCalls, 200);
        if (txC.AddInline(
                g_uiLoadingShowHook,
                kAddrUiLoadingShow,
                reinterpret_cast<void*>(&Hooked_UiLoadingShow),
                "LoadingFix(UiLoadingScreen::show)") &&
            txC.AddInline(
                g_uiLoadingHideHook,
                kAddrUiLoadingHide,
                reinterpret_cast<void*>(&Hooked_UiLoadingHide),
                "LoadingFix(UiLoadingScreen::hide)")) {
            txC.Commit();
            ++installedGroupCount;
        } else {
            log::Warn("LoadingFix: Failed to hook UiLoadingScreen show/hide; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: UiLoadingScreen .pdata or hold-timer signature mismatch; skipping hold removal.");
    }

    // ------------------------------------------------------------------------
    // Group C2: UiLoadingScreen LoadingScreenHost bundle cache
    // ------------------------------------------------------------------------
    bool hostCacheInstalled = false;
    const bool unmountCompAsyncOk =
        ru::hooks::VerifyFunctionPdata(
            kAddrUnmountCompartmentAsync,
            kAddrUnmountCompartmentAsyncEnd,
            "LoadingFix(ResourceManager::unmountCompartmentAsync)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrUnmountCompartmentAsync,
            kSigUnmountCompartmentAsync,
            sizeof(kSigUnmountCompartmentAsync),
            "LoadingFix(ResourceManager::unmountCompartmentAsync)");
    g_unmountCompAsyncVerified.store(unmountCompAsyncOk, std::memory_order_release);
    if (unmountCompAsyncOk) {
        ru::hooks::HookTransaction txC2;
        txC2.SetDrainCounter(&g_activeHookCalls, 200);
        if (txC2.AddInlineVerified(
                g_uiLoadingUpdateHook,
                kAddrUiLoadingUpdate,
                kAddrUiLoadingUpdateEnd,
                kSigUiLoadingUpdate,
                sizeof(kSigUiLoadingUpdate),
                reinterpret_cast<void*>(&Hooked_UiLoadingUpdate),
                "LoadingFix(UiLoadingScreen::update)",
                true) &&
            txC2.AddMidVerified(
                g_uiLoadingUnmountMidHook,
                kAddrUiLoadingUnmountMid,
                kSigUiLoadingUnmountMid,
                sizeof(kSigUiLoadingUnmountMid),
                &OnUiLoadingUnmountMid,
                "LoadingFix(UiLoadingScreen::unmountSkip)") &&
            txC2.AddInlineVerified(
                g_uiLoadingFlushUnmountHook,
                kAddrUiLoadingFlushUnmount,
                kAddrUiLoadingFlushUnmountEnd,
                kSigUiLoadingFlushUnmount,
                sizeof(kSigUiLoadingFlushUnmount),
                reinterpret_cast<void*>(&Hooked_UiLoadingFlushUnmount),
                "LoadingFix(UiLoadingScreen::flushAndUnmount)",
                true) &&
            txC2.AddInlineVerified(
                g_clientUnloadLevelHook,
                kAddrClientUnloadLevel,
                kAddrClientUnloadLevelEnd,
                kSigClientUnloadLevel,
                sizeof(kSigClientUnloadLevel),
                reinterpret_cast<void*>(&Hooked_ClientUnloadLevel),
                "LoadingFix(Client::unloadLevel)",
                true)) {
            txC2.Commit();
            hostCacheInstalled = true;
            ++installedGroupCount;
            log::Debug("LoadingFix: UiLoadingScreen LoadingScreenHost bundle cache armed.");
        } else {
            txC2.Rollback();
            log::Warn("LoadingFix: UiLoadingScreen host cache hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: unmountCompartmentAsync verification failed; skipping LoadingScreenHost cache.");
    }

    if (installedGroupCount == 0) {
        g_hooksInstalled.store(false, std::memory_order_release);
    }

    log::Debug(
        "LoadingFix: Installed %d/6 fast-loading hook groups (LocalSync=%d, HandshakePump=%d, SubLevelPipe=%d, ServerSync=%d, UiHold=0x%llX/0x%llX, HostCache=%d).",
        installedGroupCount,
        localSyncInstalled ? 1 : 0,
        handshakePumpInstalled ? 1 : 0,
        subLevelPipelineInstalled ? 1 : 0,
        serverSyncFastInstalled ? 1 : 0,
        static_cast<unsigned long long>(kAddrUiLoadingShow),
        static_cast<unsigned long long>(kAddrUiLoadingHide),
        hostCacheInstalled ? 1 : 0);
}

} // namespace ru::gameplay
