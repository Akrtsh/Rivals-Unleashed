// SPDX-License-Identifier: MIT
#include "gameplay/IntroSkipFix.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/MainStateObserver.h"
#include "frostbite/Types.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>

namespace ru::gameplay {
namespace {

constexpr const char* kMovieBootLogo  = "UI/Bootflow/Rivals_Logo_Boot_Flow_G4";
constexpr const char* kMovieLogoLoop  = "UI/Bootflow/Rivals_Logo_Loop_G4";
constexpr const char* kMovieGameIntro = "UI/Video/Game_Intro/Game_Intro_1088";

enum class IntroMovieKind : uint8_t { Other = 0, BootLogo, LogoLoop, GameIntro };

// Frostbite DJB2 event hashes on PlayVideoEntityData / ClientPlayVideoEntity.
constexpr uint32_t kEventPlay           = 0x7C8AA301u;
constexpr uint32_t kEventSkip           = 0x7C8A12E4u;
constexpr uint32_t kEventOnStarted      = 0xAA90C040u;
constexpr uint32_t kEventOnMovieDone    = 0x5F7A2F17u;
constexpr uint32_t kEventEnable         = 0x8BA423E4u;
constexpr uint32_t kEventSkipAttractOut = 0xBCB68BC6u;

// Verified SplashFlow & AttractScreen DataContainer vtables & offsets.
constexpr uintptr_t kVtableInterfaceDescriptorData  = 0x141419AC8ULL;
constexpr uintptr_t kVtableDelayEntityData          = 0x14141A398ULL;
constexpr uintptr_t kVtablePlayVideoEntityData      = 0x14148F510ULL;
constexpr uintptr_t kVtableUIScreenRenderEntityData = 0x1414AB838ULL;
constexpr size_t    kOffSubWorldInterface           = 0x28ULL;
constexpr size_t    kOffEntityBusEventConnections   = 0x38ULL;
constexpr size_t    kOffObjectBlueprintObject       = 0x40ULL;
constexpr size_t    kOffWidgetEntityComponents      = 0x30ULL;
constexpr size_t    kOffDelayEntityDelay            = 0x18ULL;
constexpr size_t    kOffDelayEntityAutoStart        = 0x20ULL;
constexpr float     kVanillaAttractDelaySec         = 4.0f;

struct SplashEventConnectionView {
    uintptr_t source;
    uintptr_t target;
    uint32_t  sourceEventId;
    uint32_t  targetEventId;
    uint32_t  targetType;
    uint32_t  reserved;
};
static_assert(sizeof(SplashEventConnectionView) == 0x20);

// ClientPlayVideoEntity vtables & target addresses.
constexpr uintptr_t kVtableClientPlayVideo        = 0x141454D10ULL;
constexpr uintptr_t kExpectedPlayVideoGetType     = 0x140353ED0ULL;
constexpr uintptr_t kVtableSlotPlayVideoEvent     = 0x141454D38ULL;
constexpr uintptr_t kVtableSlotPlayVideoDtor      = 0x141454D50ULL;
constexpr uintptr_t kVtableSlotPlayVideoOnDeinit  = 0x141454D90ULL;
constexpr uintptr_t kVtablePlayVideoListener      = 0x141454DC0ULL;
constexpr uintptr_t kVtableSlotPlayVideoOnMessage = 0x141454DC0ULL;
constexpr uintptr_t kVtablePlayVideoCreator       = 0x141454DD0ULL;
constexpr uintptr_t kExpectedCreatorSlot0         = 0x1403CFB90ULL;
constexpr uintptr_t kVtableSlotPlayVideoCreate    = 0x141454DD8ULL;

constexpr uintptr_t kAddrPlayVideoEvent           = 0x1403534C0ULL;
constexpr uintptr_t kAddrPlayVideoEventEnd        = 0x14035350BULL;
constexpr uintptr_t kAddrPlayVideoDtor            = 0x1409B6B00ULL;
constexpr uintptr_t kAddrPlayVideoDtorEnd         = 0x1409B6B2FULL;
constexpr uintptr_t kAddrPlayVideoOnDeinit        = 0x1403555C0ULL;
constexpr uintptr_t kAddrPlayVideoOnDeinitEnd     = 0x1403556D8ULL;
constexpr uintptr_t kAddrPlayVideoOnMessage       = 0x140355C70ULL;
constexpr uintptr_t kAddrPlayVideoOnMessageEnd    = 0x140355D2CULL;
constexpr uintptr_t kAddrPlayVideoCreate          = 0x140352470ULL;
constexpr uintptr_t kAddrPlayVideoCreateEnd       = 0x140352539ULL;
constexpr uintptr_t kAddrEntityFireEvent          = ru::frostbite::kAddrEntityFireEvent;
constexpr uintptr_t kAddrEntityFireEventEnd       = 0x140240603ULL;
constexpr uintptr_t kAddrPlayVideoPlay            = 0x140357F90ULL;
constexpr uintptr_t kAddrPlayVideoPlayEnd         = 0x14035835BULL;
constexpr uintptr_t kAddrInputCacheGetLevel       = 0x14028AB50ULL;
constexpr uintptr_t kAddrInputCacheGetLevelEnd    = 0x14028AB8AULL;
constexpr uintptr_t kAddrVideoSlotStopAndDone     = 0x1403597C0ULL;
constexpr uintptr_t kAddrVideoSlotStopAndDoneEnd  = 0x140359977ULL;
constexpr uintptr_t kGlobalBorderInputNodePtr     = 0x141D037E0ULL;

constexpr size_t   kOffEntityBus              = 0x20u;
constexpr size_t   kOffEntityData             = 0x28u;
constexpr size_t   kOffEntityMsgListener      = 0x30u;
constexpr size_t   kOffEntityIsPlaying        = 0x38u;
constexpr size_t   kOffDataMovieAsset         = 0x18u;
constexpr size_t   kOffAssetName              = 0x10u;
constexpr size_t   kOffEventId                = 0x08u;
constexpr size_t   kOffUISystemInputMgr       = 0x60u;
constexpr size_t   kOffUISystemVideoSlot0     = 0xA0u;
constexpr size_t   kOffUISystemVideoSlot1     = 0x1A0u;
constexpr size_t   kOffUIInputIgnoreTimer     = 0x08u;
constexpr size_t   kOffUIInputActionVecBegin  = 0x10u;
constexpr size_t   kOffUIInputActionVecEnd    = 0x18u;
constexpr size_t   kUIInputActionCount        = 0x4Eu;
constexpr uint32_t kInputConceptCount         = 0xD4u;
constexpr size_t   kOffSlotStopGuard          = 0x00u;
constexpr size_t   kOffSlotMoviePlayer        = 0x08u;
constexpr size_t   kOffSlotIsPlaying          = 0x10u;
constexpr size_t   kOffSlotAllowSkip          = 0x13u;
constexpr size_t   kOffSlotVideoIdCstr        = 0x20u;
constexpr size_t   kOffSlotHasStartedPlayback = 0xF0u;

constexpr uint8_t kSigPlayVideoCreate[16]      = {0x40,0x57,0x48,0x83,0xEC,0x30,0x48,0xC7,0x44,0x24,0x20,0xFE,0xFF,0xFF,0xFF,0x48};
constexpr uint8_t kSigPlayVideoEvent[16]       = {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0xDA,0x48,0x8B,0xF9};
constexpr uint8_t kSigPlayVideoOnDeinit[16]    = {0x40,0x57,0x48,0x81,0xEC,0xC0,0x00,0x00,0x00,0x48,0xC7,0x44,0x24,0x28,0xFE,0xFF};
constexpr uint8_t kSigPlayVideoOnMessage[16]   = {0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x83,0xEC,0x60,0x48,0x8B,0x05,0xFF,0x34,0x6C};
constexpr uint8_t kSigPlayVideoDtor[16]        = {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x8B,0xDA,0x48,0x8B,0xF9,0xE8};
constexpr uint8_t kSigPlayVideoPlay[16]        = {0x48,0x8B,0xC4,0x55,0x57,0x41,0x56,0x48,0x8D,0x68,0xC8,0x48,0x81,0xEC,0x20,0x01};
constexpr uint8_t kSigEntityFireEvent[16]      = {0x48,0x83,0xEC,0x48,0x48,0xC7,0x44,0x24,0x20,0xFE,0xFF,0xFF,0xFF,0x4D,0x8B,0xD8};
constexpr uint8_t kSigInputCacheGetLevel[16]   = {0x48,0x83,0xEC,0x28,0x48,0x8B,0x41,0x70,0x48,0x85,0xC0,0x74,0x25,0x81,0xFA,0xD4};
constexpr uint8_t kSigVideoSlotStopAndDone[16] = {0x48,0x8B,0xC4,0x48,0x89,0x48,0x08,0x57,0x48,0x81,0xEC,0x80,0x00,0x00,0x00,0x48};

using FnPlayVideoCreate    = void*(__fastcall*)(void* creator, void* initInfo);
using FnPlayVideoEvent     = void(__fastcall*)(void* self, void* entityEvent);
using FnPlayVideoOnDeinit  = void(__fastcall*)(void* self);
using FnPlayVideoDtor      = void*(__fastcall*)(void* self, uint32_t flags);
using FnPlayVideoOnMessage = void(__fastcall*)(void* listener, const void* message);
using FnPlayVideoPlay      = void(__fastcall*)(void* self);
using FnEntityFireEvent    = void(__fastcall*)(void* self, void* entityBus, const void* data, uint32_t eventId);
using FnVideoSlotStopDone  = void(__fastcall*)(void* videoSlot, bool clearQueued);
using FnInputCacheGetLevel = float(__fastcall*)(void* borderInputNode, uint32_t conceptId, bool checkIgnore);

std::atomic<FnPlayVideoCreate>    g_origPlayVideoCreate{nullptr};
std::atomic<FnPlayVideoEvent>     g_origPlayVideoEvent{nullptr};
std::atomic<FnPlayVideoOnDeinit>  g_origPlayVideoOnDeinit{nullptr};
std::atomic<FnPlayVideoDtor>      g_origPlayVideoDtor{nullptr};
std::atomic<FnPlayVideoOnMessage> g_origPlayVideoOnMessage{nullptr};
std::atomic<uint32_t>             g_activeIntroSkipCalls{0u};
std::atomic<bool>                 g_hooksInstalled{false};
std::atomic<bool>                 g_skipIntroEnabled{false};

SRWLOCK g_splashStateLock = SRWLOCK_INIT;
std::atomic<uintptr_t> g_bootLogoEntity{0u};
uintptr_t              g_logoLoopEntity  = 0u;
uintptr_t              g_gameIntroEntity = 0u;
std::atomic<uint32_t>  g_bootLogoDataId{0u};
std::atomic<uint32_t>  g_logoLoopDataId{0u};
std::atomic<uint32_t>  g_gameIntroDataId{0u};
bool                   g_delayedLoopPlayFired        = false;
bool                   g_suppressNextDelayedLoopPlay = false;
std::atomic<bool>      g_logoLoopStopRequested{false};
std::atomic<bool>      g_splashFlowBypassedAttract{false};
std::atomic<bool>      g_bootLogoManuallySkipped{false};
std::atomic<uintptr_t> g_cachedAttractDelayData{0u};

// XInput dynamic binding (no static import dependency).
#pragma pack(push, 1)
struct XInputGamepadState { uint16_t wButtons; uint8_t bLeftTrigger; uint8_t bRightTrigger; int16_t sThumbLX, sThumbLY, sThumbRX, sThumbRY; };
struct XInputStatePacket  { uint32_t dwPacketNumber; XInputGamepadState Gamepad; };
#pragma pack(pop)
static_assert(sizeof(XInputStatePacket) == 16);

using FnXInputGetState = DWORD(WINAPI*)(DWORD, XInputStatePacket*);
std::atomic<FnXInputGetState> g_xinputGetState{nullptr};
ULONGLONG g_nextXInputModuleProbeTick = 0ULL;

FnXInputGetState ResolveXInputGetState() noexcept {
    if (auto cached = g_xinputGetState.load(std::memory_order_acquire)) return cached;
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextXInputModuleProbeTick) return nullptr;
    g_nextXInputModuleProbeTick = now + 500ULL;
    auto fn = reinterpret_cast<FnXInputGetState>(ru::mem::FindLoadedXInputProc("XInputGetState"));
    if (fn) g_xinputGetState.store(fn, std::memory_order_release);
    return fn;
}

// Rising-edge input & post-skip bleed suppression state (UI thread only).
struct InputSnapshot {
    uint64_t vkBits[4]{};
    uint32_t xinputMask[4]{};
    uint64_t uiActionBits[2]{};
};

InputSnapshot g_prevInput{};
uintptr_t     g_trackedPlayingSlot     = 0u;
uint32_t      g_trackedPlayingDataId   = 0u;
bool          g_wasForegroundLastFrame = false;
bool          g_swallowHeldSkipInput   = false;
float         g_swallowElapsedSec      = 0.0f;
ULONGLONG     g_xinputRetryTick[4]{};
bool          g_xinputConnected[4]{true, true, true, true};

constexpr float kVanillaFrameDtSec  = 1.0f / 30.0f;
constexpr float kMaxSwallowHoldSec  = 2.5f;
constexpr float kPostSkipIgnoreSec  = 0.20f;
constexpr float kHeldSkipIgnoreSec  = 0.15f;

// ---------------------------------------------------------------------------
// SEH-Guarded Frostbite Helpers
// ---------------------------------------------------------------------------

bool EqualsAssetPathIgnoreCase(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    for (size_t i = 0u;; ++i) {
        const char ca = ru::mem::AsciiLower(a[i] == '\\' ? '/' : a[i]);
        const char cb = ru::mem::AsciiLower(b[i] == '\\' ? '/' : b[i]);
        if (ca != cb) return false;
        if (ca == '\0') return true;
    }
}

bool ReadPlayVideoEntityInfo(
    uintptr_t entityAddr,
    uintptr_t& outEntityBus,
    uintptr_t& outDataAddr,
    const char*& outMovieName,
    bool& outIsPlaying) noexcept {
    outEntityBus = 0u;
    outDataAddr  = 0u;
    outMovieName = nullptr;
    outIsPlaying = false;
    uint8_t playingByte = 0u;
    if (!ru::seh::SafeReadPtr(entityAddr + kOffEntityBus, outEntityBus) ||
        !ru::seh::SafeReadPtr(entityAddr + kOffEntityData, outDataAddr) ||
        !ru::seh::SafeReadU8(entityAddr + kOffEntityIsPlaying, playingByte) ||
        !ru::seh::IsPlausibleUserPtr(outDataAddr)) {
        return false;
    }
    outIsPlaying = (playingByte != 0u);
    uintptr_t movieAsset = 0u;
    if (ru::seh::SafeReadPtr(outDataAddr + kOffDataMovieAsset, movieAsset) &&
        ru::seh::IsPlausibleUserPtr(movieAsset)) {
        const char* namePtr = nullptr;
        if (ru::seh::SafeReadCStr(movieAsset + kOffAssetName, namePtr) && namePtr[0] != '\0') {
            outMovieName = namePtr;
        }
    }
    return true;
}

bool ParseUnsignedDecimalId(const char* str, uint32_t& outValue) noexcept {
    outValue = 0u;
    if (!str || str[0] < '0' || str[0] > '9') return false;
    uint64_t accum = 0u;
    for (size_t i = 0u; i < 16u && str[i] != '\0'; ++i) {
        if (str[i] < '0' || str[i] > '9') return false;
        accum = accum * 10u + static_cast<uint64_t>(str[i] - '0');
        if (accum > 0xFFFFFFFFULL) return false;
    }
    outValue = static_cast<uint32_t>(accum);
    return true;
}

struct VideoSlotSnapshot {
    uintptr_t slotAddr = 0u;
    uint32_t  videoDataId = 0u;
    bool hasId = false, isPlaying = false, hasStartedPlayback = false, hasMoviePlayer = false, stopGuardClear = false;
};

bool InspectVideoSlot(uintptr_t slotAddr, VideoSlotSnapshot& out) noexcept {
    out = {};
    out.slotAddr = slotAddr;
    int32_t stopGuard = 0;
    uintptr_t playerPtr = 0u;
    uint8_t isPlaying = 0u, startedPlay = 0u;
    if (!ru::seh::SafeReadI32(slotAddr + kOffSlotStopGuard, stopGuard) ||
        !ru::seh::SafeReadPtr(slotAddr + kOffSlotMoviePlayer, playerPtr) ||
        !ru::seh::SafeReadU8(slotAddr + kOffSlotIsPlaying, isPlaying) ||
        !ru::seh::SafeReadU8(slotAddr + kOffSlotHasStartedPlayback, startedPlay)) {
        out = {};
        return false;
    }
    out.stopGuardClear     = (stopGuard == 0);
    out.hasMoviePlayer     = ru::seh::IsPlausibleUserPtr(playerPtr);
    out.isPlaying          = (isPlaying != 0u);
    out.hasStartedPlayback = (startedPlay != 0u);
    const char* idCstr = nullptr;
    if (ru::seh::SafeReadCStr(slotAddr + kOffSlotVideoIdCstr, idCstr, 32u)) {
        out.hasId = ParseUnsignedDecimalId(idCstr, out.videoDataId);
    }
    return true;
}

void SetUIInputIgnoreTimerAtLeast(uintptr_t uiSystemAddr, float minSeconds) noexcept {
    uintptr_t inputMgr = 0u;
    float cur = 0.0f;
    if (ru::seh::SafeReadPtr(uiSystemAddr + kOffUISystemInputMgr, inputMgr) &&
        ru::seh::SafeReadF32(inputMgr + kOffUIInputIgnoreTimer, cur) &&
        (!std::isfinite(cur) || cur < minSeconds)) {
        (void)ru::seh::SafeWrite(inputMgr + kOffUIInputIgnoreTimer, minSeconds);
    }
}

void SampleFrostbiteUIActions(uintptr_t uiSystemAddr, uint64_t (&outActionBits)[2]) noexcept {
    outActionBits[0] = outActionBits[1] = 0ULL;
    uintptr_t borderInputNode = 0u, inputMgr = 0u, inputCache = 0u, vecBegin = 0u, vecEnd = 0u;
    if (!ru::seh::SafeReadPtr(kGlobalBorderInputNodePtr, borderInputNode) ||
        !ru::seh::SafeReadPtr(uiSystemAddr + kOffUISystemInputMgr, inputMgr) ||
        !ru::seh::IsPlausibleAlignedPtr(borderInputNode, 8u) ||
        !ru::seh::IsPlausibleAlignedPtr(inputMgr, 8u) ||
        !ru::seh::SafeReadPtr(borderInputNode + 0x70ULL, inputCache) ||
        !ru::seh::IsPlausibleAlignedPtr(inputCache, 8u) ||
        !ru::seh::SafeReadPtr(inputMgr + kOffUIInputActionVecBegin, vecBegin) ||
        !ru::seh::SafeReadPtr(inputMgr + kOffUIInputActionVecEnd, vecEnd) ||
        vecEnd <= vecBegin) {
        return;
    }
    const size_t count = (std::min)(static_cast<size_t>((vecEnd - vecBegin) / sizeof(int32_t)), kUIInputActionCount);
    int32_t concepts[kUIInputActionCount]{};
    if (count == 0u || !ru::seh::SafeReadArray(vecBegin, concepts, count)) return;

    auto getLevel = reinterpret_cast<FnInputCacheGetLevel>(kAddrInputCacheGetLevel);
    for (size_t i = 0u; i < count; ++i) {
        const uint32_t cid = static_cast<uint32_t>(concepts[i]);
        if (cid >= kInputConceptCount) continue;
        const float level = getLevel(reinterpret_cast<void*>(borderInputNode), cid, true);
        if (std::isfinite(level) && std::fabs(level) > 0.75f) {
            outActionBits[i >> 6] |= (1ULL << (i & 63u));
        }
    }
}

IntroMovieKind ClassifyIntroMovie(const char* name) noexcept {
    if (!name || name[0] == '\0') return IntroMovieKind::Other;
    if (_stricmp(name, kMovieBootLogo)  == 0) return IntroMovieKind::BootLogo;
    if (_stricmp(name, kMovieLogoLoop)  == 0) return IntroMovieKind::LogoLoop;
    if (_stricmp(name, kMovieGameIntro) == 0) return IntroMovieKind::GameIntro;
    return IntroMovieKind::Other;
}

const char* DescribeMovieKind(IntroMovieKind kind) noexcept {
    switch (kind) {
        case IntroMovieKind::BootLogo:  return kMovieBootLogo;
        case IntroMovieKind::LogoLoop:  return kMovieLogoLoop;
        case IntroMovieKind::GameIntro: return kMovieGameIntro;
        default:                        return "Unknown";
    }
}

// ---------------------------------------------------------------------------
// Any-Key / Mouse / Controller Input Polling
// ---------------------------------------------------------------------------

constexpr uint8_t kPolledVirtualKeys[] = {
    VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2,
    VK_BACK, VK_TAB, VK_CLEAR, VK_RETURN, VK_PAUSE, VK_CAPITAL, VK_ESCAPE, VK_SPACE,
    VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN,
    VK_SELECT, VK_INSERT, VK_DELETE, VK_HELP,
    '0','1','2','3','4','5','6','7','8','9',
    'A','B','C','D','E','F','G','H','I','J','K','L','M',
    'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
    VK_APPS, VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4,
    VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9,
    VK_MULTIPLY, VK_ADD, VK_SEPARATOR, VK_SUBTRACT, VK_DECIMAL, VK_DIVIDE,
    VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
    VK_NUMLOCK, VK_SCROLL, VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
    VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS, VK_OEM_PERIOD,
    VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_8, VK_OEM_102,
};

void CaptureCurrentInput(uintptr_t uiSystemAddr, InputSnapshot& out) noexcept {
    out = {};
    for (uint8_t vk : kPolledVirtualKeys) {
        if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0) {
            out.vkBits[vk >> 6] |= (1ULL << (vk & 63u));
        }
    }
    if (FnXInputGetState xinputGetState = ResolveXInputGetState()) {
        const ULONGLONG now = GetTickCount64();
        for (DWORD pad = 0u; pad < 4u; ++pad) {
            if (!g_xinputConnected[pad] && now < g_xinputRetryTick[pad]) continue;
            XInputStatePacket st{};
            if (xinputGetState(pad, &st) == ERROR_SUCCESS) {
                g_xinputConnected[pad] = true;
                out.xinputMask[pad] = (static_cast<uint32_t>(st.Gamepad.wButtons) << 2) |
                                      (st.Gamepad.bLeftTrigger  > 45u ? 1u : 0u) |
                                      (st.Gamepad.bRightTrigger > 45u ? 2u : 0u);
            } else {
                g_xinputConnected[pad] = false;
                g_xinputRetryTick[pad] = now + 250ULL;
            }
        }
    }
    SampleFrostbiteUIActions(uiSystemAddr, out.uiActionBits);
}

bool HasAnyInputDown(const InputSnapshot& s) noexcept {
    return (s.vkBits[0] | s.vkBits[1] | s.vkBits[2] | s.vkBits[3] |
            s.xinputMask[0] | s.xinputMask[1] | s.xinputMask[2] | s.xinputMask[3] |
            s.uiActionBits[0] | s.uiActionBits[1]) != 0ULL;
}

bool HasRisingEdgeInput(const InputSnapshot& prev, const InputSnapshot& cur) noexcept {
    for (size_t i = 0u; i < 4u; ++i) {
        if (((cur.vkBits[i] & ~prev.vkBits[i]) | (cur.xinputMask[i] & ~prev.xinputMask[i])) != 0ULL) return true;
    }
    return ((cur.uiActionBits[0] & ~prev.uiActionBits[0]) | (cur.uiActionBits[1] & ~prev.uiActionBits[1])) != 0ULL;
}

// ---------------------------------------------------------------------------
// SplashFlow & AttractScreen Bypass Helpers
// ---------------------------------------------------------------------------

void StartLogoLoopEarlyIfNeeded(uintptr_t bootLogoBus) noexcept {
    uintptr_t loopEntityToPlay = 0u;
    {
        ru::SrwExclusiveLock lock(g_splashStateLock);
        if (!g_delayedLoopPlayFired && !g_logoLoopStopRequested && !g_suppressNextDelayedLoopPlay && g_logoLoopEntity != 0u) {
            uintptr_t bus = 0u, data = 0u;
            const char* name = nullptr;
            bool playing = false;
            if (ReadPlayVideoEntityInfo(g_logoLoopEntity, bus, data, name, playing) &&
                ClassifyIntroMovie(name) == IntroMovieKind::LogoLoop &&
                bus == bootLogoBus && !playing) {
                g_suppressNextDelayedLoopPlay = true;
                loopEntityToPlay = g_logoLoopEntity;
            }
        }
    }
    if (loopEntityToPlay != 0u) {
        reinterpret_cast<FnPlayVideoPlay>(kAddrPlayVideoPlay)(reinterpret_cast<void*>(loopEntityToPlay));
        log::Debug("IntroSkipFix: Started '%s' immediately behind AttractScreen (armed 9.0s delay guard).", kMovieLogoLoop);
    }
}

void UntrackPlayVideoEntity(uintptr_t entityAddr) noexcept {
    ru::SrwExclusiveLock lock(g_splashStateLock);
    if (entityAddr == g_bootLogoEntity) {
        g_bootLogoEntity = 0u;
        g_bootLogoDataId = 0u;
        g_splashFlowBypassedAttract.store(false, std::memory_order_release);
    }
    if (entityAddr == g_logoLoopEntity) {
        g_logoLoopEntity              = 0u;
        g_logoLoopDataId              = 0u;
        g_delayedLoopPlayFired        = false;
        g_suppressNextDelayedLoopPlay = false;
        g_logoLoopStopRequested       = false;
    }
    if (entityAddr == g_gameIntroEntity) {
        g_gameIntroEntity = 0u;
        g_gameIntroDataId = 0u;
    }
}

bool RewireSplashFlowBypassAttractScreenSeh(uintptr_t subWorldAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(subWorldAddr)) return false;
    __try {
        const uintptr_t ifaceAddr = ru::mem::FieldConst<uintptr_t>(subWorldAddr, kOffSubWorldInterface);
        const uintptr_t connsArr  = ru::mem::FieldConst<uintptr_t>(subWorldAddr, kOffEntityBusEventConnections);
        if (!ru::seh::IsPlausibleUserPtr(ifaceAddr) ||
            ru::mem::FieldConst<uintptr_t>(ifaceAddr, 0u) != kVtableInterfaceDescriptorData ||
            !ru::seh::IsPlausibleUserPtr(connsArr)) {
            return false;
        }
        const int32_t count = *reinterpret_cast<const int32_t*>(connsArr - sizeof(int32_t));
        if (count <= 0 || count > 512) return false;
        auto* conns = reinterpret_cast<SplashEventConnectionView*>(connsArr);

        bool hasBypassPort = false;
        for (int32_t i = 0; i < count; ++i) {
            if (conns[i].target == ifaceAddr && conns[i].targetEventId == kEventSkipAttractOut) {
                hasBypassPort = true;
                break;
            }
        }
        if (!hasBypassPort) return false;

        for (int32_t i = 0; i < count; ++i) {
            SplashEventConnectionView& c = conns[i];
            if (c.sourceEventId != kEventOnMovieDone || c.targetEventId != kEventEnable ||
                !ru::seh::IsPlausibleUserPtr(c.source) || !ru::seh::IsPlausibleUserPtr(c.target) ||
                ru::mem::FieldConst<uintptr_t>(c.source, 0u) != kVtablePlayVideoEntityData ||
                ru::mem::FieldConst<uintptr_t>(c.target, 0u) != kVtableUIScreenRenderEntityData) {
                continue;
            }
            const uintptr_t movieAsset = ru::mem::FieldConst<uintptr_t>(c.source, kOffDataMovieAsset);
            if (!ru::seh::IsPlausibleUserPtr(movieAsset)) continue;
            const char* movieName = ru::mem::FieldConst<const char*>(movieAsset, kOffAssetName);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(movieName)) ||
                !EqualsAssetPathIgnoreCase(movieName, kMovieBootLogo)) {
                continue;
            }
            c.target        = ifaceAddr;
            c.targetEventId = kEventSkipAttractOut;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchAttractDelayEntityData(uintptr_t delayDataAddr, float targetDelaySec) noexcept {
    uintptr_t vft = 0u;
    uint8_t autoStart = 0u;
    float cur = 0.0f;
    if (!ru::seh::SafeReadPtr(delayDataAddr, vft) || vft != kVtableDelayEntityData ||
        !ru::seh::SafeReadU8(delayDataAddr + kOffDelayEntityAutoStart, autoStart) || autoStart == 0u ||
        !ru::seh::SafeReadF32(delayDataAddr + kOffDelayEntityDelay, cur) ||
        !std::isfinite(cur) || cur < 0.0f || cur > 5.0f) {
        return false;
    }
    return ru::seh::SafeWrite(delayDataAddr + kOffDelayEntityDelay, targetDelaySec);
}

bool FindAndPatchAttractDelay(uintptr_t widgetBpAddr, float targetDelaySec, uintptr_t& outDelayAddr) noexcept {
    outDelayAddr = 0u;
    uintptr_t widgetData = 0u, compArr = 0u;
    int32_t count = 0;
    if (!ru::seh::SafeReadPtr(widgetBpAddr + kOffObjectBlueprintObject, widgetData) ||
        !ru::seh::SafeReadPtr(widgetData + kOffWidgetEntityComponents, compArr) ||
        !ru::seh::IsPlausibleUserPtr(compArr) ||
        !ru::seh::SafeReadI32(compArr - sizeof(int32_t), count) ||
        count <= 0 || count > 256) {
        return false;
    }
    for (int32_t i = 0; i < count; ++i) {
        uintptr_t elem = 0u;
        if (ru::seh::SafeReadPtr(compArr + static_cast<size_t>(i) * sizeof(uintptr_t), elem) &&
            PatchAttractDelayEntityData(elem, targetDelaySec)) {
            outDelayAddr = elem;
            return true;
        }
    }
    return false;
}

void OnPreInstantiateBootflowBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (!dataBusPtr || !rawAssetName || rawAssetName[0] == '\0') return;
    if (EqualsAssetPathIgnoreCase(rawAssetName, "Levels/FrontEnd/HighQualitySplashFlow") ||
        EqualsAssetPathIgnoreCase(rawAssetName, "Levels/FrontEnd/SplashFlow")) {
        g_bootLogoManuallySkipped.store(false, std::memory_order_release);
        g_cachedAttractDelayData.store(0u, std::memory_order_release);
        const bool bypassed = g_skipIntroEnabled.load(std::memory_order_acquire) &&
                              RewireSplashFlowBypassAttractScreenSeh(reinterpret_cast<uintptr_t>(dataBusPtr));
        if (bypassed) {
            log::Debug("IntroSkipFix: Rewired '%s' BootLogo.OnMovieDone -> native AttractScreen bypass (0xBCB68BC6).", rawAssetName);
        }
        g_splashFlowBypassedAttract.store(bypassed, std::memory_order_release);
        return;
    }
    if (EqualsAssetPathIgnoreCase(rawAssetName, "UI/Bootflow/AttractScreen")) {
        const bool skipWait = g_bootLogoManuallySkipped.load(std::memory_order_acquire);
        const float targetDelay = skipWait ? 0.0f : kVanillaAttractDelaySec;
        uintptr_t delayAddr = 0u;
        if (FindAndPatchAttractDelay(reinterpret_cast<uintptr_t>(dataBusPtr), targetDelay, delayAddr)) {
            g_cachedAttractDelayData.store(delayAddr, std::memory_order_release);
            log::Debug("IntroSkipFix: Set UI/Bootflow/AttractScreen initial delay to %.1fs (manualIntroSkip=%d).",
                       targetDelay, skipWait ? 1 : 0);
        }
    }
}

// ---------------------------------------------------------------------------
// Hook Detours
// ---------------------------------------------------------------------------

void* __fastcall Hooked_PlayVideoCreate(void* creator, void* initInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    const FnPlayVideoCreate orig = g_origPlayVideoCreate.load(std::memory_order_acquire);
    void* created = orig ? orig(creator, initInfo) : nullptr;
    const auto entityAddr = reinterpret_cast<uintptr_t>(created);
    if (!entityAddr) return created;

    uintptr_t bus = 0u, dataAddr = 0u;
    const char* movieName = nullptr;
    bool isPlaying = false;
    if (!ReadPlayVideoEntityInfo(entityAddr, bus, dataAddr, movieName, isPlaying)) return created;

    const IntroMovieKind kind = ClassifyIntroMovie(movieName);
    if (kind == IntroMovieKind::Other) return created;

    const uint32_t dataId = static_cast<uint32_t>(dataAddr);
    {
        ru::SrwExclusiveLock lock(g_splashStateLock);
        if (kind == IntroMovieKind::BootLogo) {
            g_bootLogoEntity = entityAddr;
            g_bootLogoDataId = dataId;
        } else if (kind == IntroMovieKind::LogoLoop) {
            g_logoLoopEntity              = entityAddr;
            g_logoLoopDataId              = dataId;
            g_delayedLoopPlayFired        = false;
            g_suppressNextDelayedLoopPlay = false;
            g_logoLoopStopRequested       = false;
        } else if (kind == IntroMovieKind::GameIntro) {
            g_gameIntroEntity = entityAddr;
            g_gameIntroDataId = dataId;
        }
    }
    log::Debug("IntroSkipFix: Tracked FrontEnd ClientPlayVideoEntity 0x%llX ('%s', videoId=%u).",
               static_cast<unsigned long long>(entityAddr), movieName, dataId);
    return created;
}

void __fastcall Hooked_PlayVideoOnDeinit(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    UntrackPlayVideoEntity(reinterpret_cast<uintptr_t>(self));
    if (const auto orig = g_origPlayVideoOnDeinit.load(std::memory_order_acquire)) orig(self);
}

void* __fastcall Hooked_PlayVideoDtor(void* self, uint32_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    UntrackPlayVideoEntity(reinterpret_cast<uintptr_t>(self));
    const auto orig = g_origPlayVideoDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall Hooked_PlayVideoEvent(void* self, void* entityEvent) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    auto callOrig = [&]() {
        if (const auto orig = g_origPlayVideoEvent.load(std::memory_order_acquire)) orig(self, entityEvent);
    };

    uint32_t eventId = 0u;
    if (!ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(entityEvent) + kOffEventId, eventId) ||
        (eventId != kEventPlay && eventId != kEventSkip)) {
        callOrig();
        return;
    }

    const auto entityAddr = reinterpret_cast<uintptr_t>(self);
    uintptr_t entityBus = 0u, dataAddr = 0u;
    const char* movieName = nullptr;
    bool isPlaying = false;
    if (!ReadPlayVideoEntityInfo(entityAddr, entityBus, dataAddr, movieName, isPlaying)) { callOrig(); return; }

    const IntroMovieKind kind = ClassifyIntroMovie(movieName);
    if (kind == IntroMovieKind::Other) { callOrig(); return; }
    const uint32_t dataId = static_cast<uint32_t>(dataAddr);

    if (kind == IntroMovieKind::LogoLoop) {
        if (eventId == kEventPlay) {
            bool suppress = false;
            {
                ru::SrwExclusiveLock lock(g_splashStateLock);
                g_logoLoopEntity = entityAddr;
                g_logoLoopDataId = dataId;
                g_delayedLoopPlayFired = true;
                if (g_suppressNextDelayedLoopPlay) {
                    g_suppressNextDelayedLoopPlay = false;
                    suppress = true;
                } else {
                    g_logoLoopStopRequested = false;
                }
            }
            if (suppress) {
                log::Debug("IntroSkipFix: Suppressed redundant 9.0s delayed Play on '%s'.", kMovieLogoLoop);
                return;
            }
        } else {
            ru::SrwExclusiveLock lock(g_splashStateLock);
            g_logoLoopEntity        = entityAddr;
            g_logoLoopDataId        = dataId;
            g_logoLoopStopRequested = true;
        }
        callOrig();
        return;
    }

    if (eventId == kEventPlay) {
        {
            ru::SrwExclusiveLock lock(g_splashStateLock);
            if (kind == IntroMovieKind::BootLogo) {
                g_bootLogoEntity              = entityAddr;
                g_bootLogoDataId              = dataId;
                g_delayedLoopPlayFired        = false;
                g_suppressNextDelayedLoopPlay = false;
                g_logoLoopStopRequested       = false;
                g_bootLogoManuallySkipped.store(false, std::memory_order_release);
                if (const uintptr_t cachedDelay = g_cachedAttractDelayData.load(std::memory_order_acquire)) {
                    (void)PatchAttractDelayEntityData(cachedDelay, kVanillaAttractDelaySec);
                }
            } else {
                g_gameIntroEntity = entityAddr;
                g_gameIntroDataId = dataId;
            }
        }

        if (g_skipIntroEnabled.load(std::memory_order_relaxed)) {
            log::Debug("IntroSkipFix: Auto-skipping startup movie '%s' (firing OnStarted + OnMovieDone).", DescribeMovieKind(kind));
            auto fireEvent = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);
            fireEvent(self, reinterpret_cast<void*>(entityBus), reinterpret_cast<const void*>(dataAddr), kEventOnStarted);
            fireEvent(self, reinterpret_cast<void*>(entityBus), reinterpret_cast<const void*>(dataAddr), kEventOnMovieDone);

            if (kind == IntroMovieKind::BootLogo) {
                if (g_splashFlowBypassedAttract.load(std::memory_order_acquire)) {
                    ru::SrwExclusiveLock lock(g_splashStateLock);
                    g_suppressNextDelayedLoopPlay = true;
                } else {
                    StartLogoLoopEarlyIfNeeded(entityBus);
                }
            }
            return;
        }
    }
    callOrig();
}

void __fastcall Hooked_PlayVideoOnMessage(void* listener, const void* message) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    const auto listenerAddr = reinterpret_cast<uintptr_t>(listener);
    const uintptr_t entityAddr = (listenerAddr > kOffEntityMsgListener) ? (listenerAddr - kOffEntityMsgListener) : 0u;

    bool wasBootLogoPlaying = false;
    uintptr_t bootLogoBus = 0u, dataAddr = 0u;
    const char* movieName = nullptr;
    if (entityAddr != 0u && entityAddr == g_bootLogoEntity.load(std::memory_order_acquire)) {
        (void)ReadPlayVideoEntityInfo(entityAddr, bootLogoBus, dataAddr, movieName, wasBootLogoPlaying);
    }

    if (const auto orig = g_origPlayVideoOnMessage.load(std::memory_order_acquire)) orig(listener, message);

    if (wasBootLogoPlaying) {
        uintptr_t postBus = 0u, postData = 0u;
        const char* postName = nullptr;
        bool stillPlaying = true;
        if (ReadPlayVideoEntityInfo(entityAddr, postBus, postData, postName, stillPlaying) && !stillPlaying) {
            StartLogoLoopEarlyIfNeeded(bootLogoBus);
        }
    }
}

void StopRequestedLogoLoopIfPlaying(uintptr_t uiSystemAddr) {
    const uint32_t loopDataId = g_logoLoopDataId.load(std::memory_order_acquire);
    if (!g_logoLoopStopRequested.load(std::memory_order_acquire) || loopDataId == 0u) return;

    for (size_t off : {kOffUISystemVideoSlot0, kOffUISystemVideoSlot1}) {
        VideoSlotSnapshot snap{};
        if (InspectVideoSlot(uiSystemAddr + off, snap) &&
            snap.hasId && snap.videoDataId == loopDataId &&
            snap.isPlaying && snap.hasMoviePlayer && snap.stopGuardClear) {
            reinterpret_cast<FnVideoSlotStopDone>(kAddrVideoSlotStopAndDone)(reinterpret_cast<void*>(snap.slotAddr), true);
        }
    }
}

void PreUpdateUISystemVideoSkip(void* uiSystem, float deltaTime) {
    const auto uiSystemAddr = reinterpret_cast<uintptr_t>(uiSystem);
    const float safeDt         = (std::isfinite(deltaTime) && deltaTime > 0.0f && deltaTime < 0.5f) ? deltaTime : kVanillaFrameDtSec;
    const float frameConsumeDt = (std::isfinite(deltaTime) && deltaTime > 0.0f) ? fb::min(deltaTime, 1.0f) : kVanillaFrameDtSec;

    StopRequestedLogoLoopIfPlaying(uiSystemAddr);

    const uint32_t bootDataId  = g_bootLogoDataId.load(std::memory_order_acquire);
    const uint32_t introDataId = g_gameIntroDataId.load(std::memory_order_acquire);
    if (bootDataId == 0u && introDataId == 0u && !g_swallowHeldSkipInput) {
        g_trackedPlayingSlot = 0u;
        g_trackedPlayingDataId = 0u;
        return;
    }

    uintptr_t activeIntroSlot = 0u;
    uint32_t activeIntroId    = 0u;
    IntroMovieKind activeKind = IntroMovieKind::Other;
    for (size_t off : {kOffUISystemVideoSlot0, kOffUISystemVideoSlot1}) {
        VideoSlotSnapshot snap{};
        if (!InspectVideoSlot(uiSystemAddr + off, snap) || !snap.hasId ||
            !snap.isPlaying || !snap.hasStartedPlayback || !snap.hasMoviePlayer || !snap.stopGuardClear) {
            continue;
        }
        if (bootDataId != 0u && snap.videoDataId == bootDataId) {
            activeIntroSlot = snap.slotAddr; activeIntroId = bootDataId; activeKind = IntroMovieKind::BootLogo; break;
        }
        if (introDataId != 0u && snap.videoDataId == introDataId) {
            activeIntroSlot = snap.slotAddr; activeIntroId = introDataId; activeKind = IntroMovieKind::GameIntro; break;
        }
    }

    if (activeIntroSlot == 0u && !g_swallowHeldSkipInput) {
        g_trackedPlayingSlot = 0u;
        g_trackedPlayingDataId = 0u;
        return;
    }

    const bool isForeground = ru::state::IsGameWindowForeground();
    if (activeIntroSlot != 0u) {
        (void)ru::seh::SafeWriteU8(activeIntroSlot + kOffSlotAllowSkip, 1u);
        InputSnapshot curInput{};
        if (isForeground) CaptureCurrentInput(uiSystemAddr, curInput);

        if (activeIntroSlot != g_trackedPlayingSlot || activeIntroId != g_trackedPlayingDataId || !g_wasForegroundLastFrame) {
            g_trackedPlayingSlot   = activeIntroSlot;
            g_trackedPlayingDataId = activeIntroId;
            g_prevInput            = curInput;
        } else if (isForeground && HasRisingEdgeInput(g_prevInput, curInput)) {
            log::Debug("IntroSkipFix: Skipping startup movie '%s' on user input.", DescribeMovieKind(activeKind));
            if (activeKind == IntroMovieKind::BootLogo) {
                g_bootLogoManuallySkipped.store(true, std::memory_order_release);
                if (const uintptr_t cachedDelay = g_cachedAttractDelayData.load(std::memory_order_acquire)) {
                    (void)PatchAttractDelayEntityData(cachedDelay, 0.0f);
                }
            }
            reinterpret_cast<FnVideoSlotStopDone>(kAddrVideoSlotStopAndDone)(reinterpret_cast<void*>(activeIntroSlot), false);
            g_trackedPlayingSlot   = 0u;
            g_trackedPlayingDataId = 0u;
            g_prevInput            = curInput;
            g_swallowHeldSkipInput = true;
            g_swallowElapsedSec    = 0.0f;
            SetUIInputIgnoreTimerAtLeast(uiSystemAddr, frameConsumeDt + kPostSkipIgnoreSec);
        } else {
            g_prevInput = curInput;
        }
    } else {
        g_trackedPlayingSlot   = 0u;
        g_trackedPlayingDataId = 0u;
    }

    if (g_swallowHeldSkipInput) {
        g_swallowElapsedSec += safeDt;
        InputSnapshot heldCheck{};
        if (isForeground) CaptureCurrentInput(uiSystemAddr, heldCheck);
        if (isForeground && HasAnyInputDown(heldCheck) && g_swallowElapsedSec < kMaxSwallowHoldSec) {
            SetUIInputIgnoreTimerAtLeast(uiSystemAddr, frameConsumeDt + kHeldSkipIgnoreSec);
            g_prevInput = heldCheck;
        } else {
            g_swallowHeldSkipInput = false;
            g_swallowElapsedSec    = 0.0f;
        }
    }
    g_wasForegroundLastFrame = isForeground;
}

void OnPreUpdateUISystemVideoSkip(void* uiSystem, float deltaTime) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    PreUpdateUISystemVideoSkip(uiSystem, deltaTime);
}

void OnPostUpdateUISystemVideoSkip(void* uiSystem, float /*deltaTime*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    StopRequestedLogoLoopIfPlaying(reinterpret_cast<uintptr_t>(uiSystem));
}

void SetSkipIntroEnabled(bool enabled) {
    const bool prev = g_skipIntroEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (enabled && !g_hooksInstalled.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        InstallIntroSkipFix(enabled, true);
    }
    if (prev != enabled) {
        log::Info("IntroSkipFix: SkipIntro set to %d at runtime.", enabled ? 1 : 0);
    }
}

} // namespace

void InstallIntroSkipFix(bool skipIntro, bool /*skippableWithAnyKey*/) {
    static std::atomic<bool> s_configObserverRegistered{false};
    g_skipIntroEnabled.store(skipIntro, std::memory_order_release);
    if (!s_configObserverRegistered.exchange(true, std::memory_order_acq_rel)) {
        ru::events::RegisterOnConfigChanged([](const Config& cfg) {
            if (cfg.skipIntro != g_skipIntroEnabled.load(std::memory_order_acquire)) {
                SetSkipIntroEnabled(cfg.skipIntro);
            }
        });
    }

    if (!mem::IsMainExecutableRivalsX64() || g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) return;
    if (!ru::frostbite::AreUiSystemUpdateHooksInstalled()) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: MainStateObserver UISystem update hooks not active; aborting hooks.");
        return;
    }

    if (!mem::IsMemoryReadable(kVtableClientPlayVideo, 0x98u) ||
        !mem::IsMemoryReadable(kVtablePlayVideoListener, 0x20u) ||
        !mem::IsMemoryReadable(kVtablePlayVideoCreator, 0x20u) ||
        ru::mem::FieldConst<uintptr_t>(kVtableClientPlayVideo, 0u)        != kExpectedPlayVideoGetType ||
        ru::mem::FieldConst<uintptr_t>(kVtableSlotPlayVideoDtor, 0u)      != kAddrPlayVideoDtor ||
        ru::mem::FieldConst<uintptr_t>(kVtableSlotPlayVideoEvent, 0u)     != kAddrPlayVideoEvent ||
        ru::mem::FieldConst<uintptr_t>(kVtableSlotPlayVideoOnDeinit, 0u)  != kAddrPlayVideoOnDeinit ||
        ru::mem::FieldConst<uintptr_t>(kVtableSlotPlayVideoOnMessage, 0u) != kAddrPlayVideoOnMessage ||
        ru::mem::FieldConst<uintptr_t>(kVtablePlayVideoCreator, 0u)       != kExpectedCreatorSlot0 ||
        ru::mem::FieldConst<uintptr_t>(kVtableSlotPlayVideoCreate, 0u)    != kAddrPlayVideoCreate) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: Vtable readability or signature mismatch; aborting hooks.");
        return;
    }

    const ru::hooks::VerifyTargetSpec kVerifyTargets[] = {
        {kAddrPlayVideoCreate,      0u, kAddrPlayVideoCreateEnd,      kSigPlayVideoCreate,      sizeof(kSigPlayVideoCreate),      "ClientPlayVideoEntity::create"},
        {kAddrPlayVideoEvent,       0u, kAddrPlayVideoEventEnd,       kSigPlayVideoEvent,       sizeof(kSigPlayVideoEvent),       "ClientPlayVideoEntity::event"},
        {kAddrPlayVideoOnDeinit,    0u, kAddrPlayVideoOnDeinitEnd,    kSigPlayVideoOnDeinit,    sizeof(kSigPlayVideoOnDeinit),    "ClientPlayVideoEntity::onDeinit"},
        {kAddrPlayVideoOnMessage,   0u, kAddrPlayVideoOnMessageEnd,   kSigPlayVideoOnMessage,   sizeof(kSigPlayVideoOnMessage),   "ClientPlayVideoEntity::onMessage"},
        {kAddrPlayVideoDtor,        0u, kAddrPlayVideoDtorEnd,        kSigPlayVideoDtor,        sizeof(kSigPlayVideoDtor),        "ClientPlayVideoEntity::dtor"},
        {kAddrPlayVideoPlay,        0u, kAddrPlayVideoPlayEnd,        kSigPlayVideoPlay,        sizeof(kSigPlayVideoPlay),        "ClientPlayVideo::play"},
        {kAddrVideoSlotStopAndDone, 0u, kAddrVideoSlotStopAndDoneEnd, kSigVideoSlotStopAndDone, sizeof(kSigVideoSlotStopAndDone), "VideoSlot::stopAndFireDone", true, true},
        {kAddrEntityFireEvent,      0u, kAddrEntityFireEventEnd,      kSigEntityFireEvent,      sizeof(kSigEntityFireEvent),      "Entity::fireEvent"},
        {kAddrInputCacheGetLevel,   0u, kAddrInputCacheGetLevelEnd,   kSigInputCacheGetLevel,   sizeof(kSigInputCacheGetLevel),   "InputCache::getLevel", true, true},
    };
    if (!ru::hooks::VerifyTargetTable(kVerifyTargets, std::size(kVerifyTargets))) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: .pdata or prologue byte signature mismatch; aborting hooks.");
        return;
    }

    void *origCreate = nullptr, *origEvent = nullptr, *origOnDeinit = nullptr, *origDtor = nullptr, *origOnMsg = nullptr;
    const ru::hooks::VtablePatchSpec specs[5] = {
        {kVtableSlotPlayVideoCreate,    kAddrPlayVideoCreate,    reinterpret_cast<void*>(&Hooked_PlayVideoCreate),    &origCreate,   "ClientPlayVideoEntity::create"},
        {kVtableSlotPlayVideoEvent,     kAddrPlayVideoEvent,     reinterpret_cast<void*>(&Hooked_PlayVideoEvent),     &origEvent,    "ClientPlayVideoEntity::event"},
        {kVtableSlotPlayVideoOnDeinit,  kAddrPlayVideoOnDeinit,  reinterpret_cast<void*>(&Hooked_PlayVideoOnDeinit),  &origOnDeinit, "ClientPlayVideoEntity::onDeinit"},
        {kVtableSlotPlayVideoDtor,      kAddrPlayVideoDtor,      reinterpret_cast<void*>(&Hooked_PlayVideoDtor),      &origDtor,     "ClientPlayVideoEntity::dtor"},
        {kVtableSlotPlayVideoOnMessage, kAddrPlayVideoOnMessage, reinterpret_cast<void*>(&Hooked_PlayVideoOnMessage), &origOnMsg,    "ClientPlayVideoEntity::onMessage"},
    };

    g_origPlayVideoCreate.store(reinterpret_cast<FnPlayVideoCreate>(kAddrPlayVideoCreate), std::memory_order_release);
    g_origPlayVideoEvent.store(reinterpret_cast<FnPlayVideoEvent>(kAddrPlayVideoEvent), std::memory_order_release);
    g_origPlayVideoOnDeinit.store(reinterpret_cast<FnPlayVideoOnDeinit>(kAddrPlayVideoOnDeinit), std::memory_order_release);
    g_origPlayVideoDtor.store(reinterpret_cast<FnPlayVideoDtor>(kAddrPlayVideoDtor), std::memory_order_release);
    g_origPlayVideoOnMessage.store(reinterpret_cast<FnPlayVideoOnMessage>(kAddrPlayVideoOnMessage), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeIntroSkipCalls, 200u);
    if (!tx.AddVtablePatchTable(specs, std::size(specs))) {
        log::Error("IntroSkipFix: Failed to patch vtable slots; rolled back.");
        tx.Rollback();
        g_origPlayVideoCreate.store(nullptr, std::memory_order_release);
        g_origPlayVideoEvent.store(nullptr, std::memory_order_release);
        g_origPlayVideoOnDeinit.store(nullptr, std::memory_order_release);
        g_origPlayVideoDtor.store(nullptr, std::memory_order_release);
        g_origPlayVideoOnMessage.store(nullptr, std::memory_order_release);
        g_hooksInstalled.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    if (origCreate)   g_origPlayVideoCreate.store(reinterpret_cast<FnPlayVideoCreate>(origCreate), std::memory_order_release);
    if (origEvent)    g_origPlayVideoEvent.store(reinterpret_cast<FnPlayVideoEvent>(origEvent), std::memory_order_release);
    if (origOnDeinit) g_origPlayVideoOnDeinit.store(reinterpret_cast<FnPlayVideoOnDeinit>(origOnDeinit), std::memory_order_release);
    if (origDtor)     g_origPlayVideoDtor.store(reinterpret_cast<FnPlayVideoDtor>(origDtor), std::memory_order_release);
    if (origOnMsg)    g_origPlayVideoOnMessage.store(reinterpret_cast<FnPlayVideoOnMessage>(origOnMsg), std::memory_order_release);

    ru::frostbite::RegisterUiSystemPreUpdateCallback(&OnPreUpdateUISystemVideoSkip);
    ru::frostbite::RegisterUiSystemPostUpdateCallback(&OnPostUpdateUISystemVideoSkip);
    frostbite::RegisterPreInstantiateCallback(&OnPreInstantiateBootflowBlueprint);
    frostbite::InstallBlueprintPatcher();

    log::Debug("IntroSkipFix: Installed startup intro hooks (SkipIntro=%d).", skipIntro ? 1 : 0);
}

} // namespace ru::gameplay
