// SPDX-License-Identifier: MIT
#include "input/RawInputFix.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <objbase.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ru::input {
namespace {

// Win32RawKeyboard (vtable 0x141453670, ctor 0x140340EA0, WndProc 0x14034D4F0):
// NFS14.exe reads PC keyboard input via WM_INPUT (RIM_TYPEKEYBOARD) into [self + 0x1A8],
// and vt[1] (0x14034A7B0, 51B leaf routine bounded by 0xCC at 0x14034A7AF / 0x14034A7E3)
// latches [self + 0x1A8] -> [self + 0xA8] when pollOnly (r8b) == 0 on Client::updateInput
// (30 Hz while driving; bit 0 = held, bit 1 = wentDown, bit 2 = wentUp).
constexpr uintptr_t kVtableWin32RawKeyboard   = 0x141453670ULL;
constexpr uintptr_t kAddrRawKeyboardUpdate    = 0x14034A7B0ULL;
constexpr uintptr_t kAddrRawKeyboardUpdateEnd = 0x14034A7E3ULL;

// Win32RawKeyboard::wndProc (.pdata 0x14034D4F0..0x14034D8C9):
// Key-up writes `pending[dik] = 4`, wiping bit 1 (wentDown) on taps shorter than 1 sample interval.
constexpr uintptr_t kAddrRawKbWndProcStart      = 0x14034D4F0ULL;
constexpr uintptr_t kAddrRawKbWndProcEnd        = 0x14034D8C9ULL;
constexpr uintptr_t kAddrRawKbKeyUpPauseSite    = 0x14034D74DULL; // mov byte [rbx+0x26D], 4 (7B)
constexpr uintptr_t kAddrRawKbKeyUpPauseResume  = 0x14034D754ULL; // jmp 0x14034D796
constexpr uintptr_t kAddrRawKbKeyUpSite         = 0x14034D78EULL; // mov byte [rdx+rbx+0x1A8], 4 (8B)
constexpr uintptr_t kAddrRawKbKeyUpResume       = 0x14034D796ULL; // mov r8, [rbp-0x48]

// Win32RawMouse::wndProc (.pdata 0x14034D91E..0x14034E276):
// Contiguous 5-button up/down block (0x14034DA8D..0x14034DB0A) uses the same `mov [rsi+0x10C+i], 4` bug.
constexpr uintptr_t kAddrRawMouseWndProcStart   = 0x14034D91EULL;
constexpr uintptr_t kAddrRawMouseWndProcEnd     = 0x14034E276ULL;
constexpr uintptr_t kAddrRawMouseButtonsSite    = 0x14034DA8DULL; // movzx eax, byte [rbp-0x15]
constexpr uintptr_t kAddrRawMouseButtonsResume  = 0x14034DB0AULL; // mov ecx, 0x400 (wheel test; expects ax = usButtonFlags)

// XInputPad::isConnected (.pdata 0x140347B90..0x140347BFA):
// Polls XInputGetCapabilities on every disconnected slot unconditionally and re-polls
// XInputGetCapabilities on already-connected slots on every call.
constexpr uintptr_t kAddrXInputPadIsConnected    = 0x140347B90ULL;
constexpr uintptr_t kAddrXInputPadIsConnectedEnd = 0x140347BFAULL;

// XInputPad::read (chained .pdata entry chunk 0x14034A510..0x14034A571):
// Divides 1.0f / dt without guarding dt > 0, turning dt == 0 into NaN -> sticks clamped to -32768.
// Also unconditionally polls XInputGetCapabilities when [this+0x0C] == 0.
constexpr uintptr_t kAddrXInputPadRead          = 0x14034A510ULL;
constexpr uintptr_t kAddrXInputPadReadEnd       = 0x14034A571ULL;
constexpr uint64_t  kXInputDisconnectedBackoffMs = 2000ULL;

// isXInputDeviceViaWmi (.pdata 0x140347C80..0x14034807B):
// Connects to WMI (\\.\root\cimv2) and synchronously enumerates all Win32_PNPEntity
// instances (lFlags=0) from scratch per DirectInput game controller, stalling cold boot
// for ~1.0-1.5s and leaking DeviceID BSTRs. Replace with an in-process Raw Input HID check.
constexpr uintptr_t kAddrIsXInputDeviceViaWmi    = 0x140347C80ULL;
constexpr uintptr_t kAddrIsXInputDeviceViaWmiEnd = 0x14034807BULL;

// Split-phase async XInput/DirectInput initialization:
// - Win32InputDeviceManager::Win32InputDeviceManager (.pdata 0x1403473A0..0x140347A4F)
//   - XInputGetCapabilities probe inside 4-slot loop : 0x140347426 (skip to 0x14034744F)
//   - DirectInput8Create + EnumDevices               : 0x140347530 (skip to 0x140347578)
// - Win32InputDeviceManager::enumDirectInputDevicesCallback (.pdata 0x140343DD0..0x140343EE9)
// - InputManager::createDevices (.pdata 0x14028B220..0x14028B5B3): join worker before binding pads
constexpr uintptr_t kAddrW32IdmCtorBegin          = 0x1403473A0ULL;
constexpr uintptr_t kAddrW32IdmCtorEnd            = 0x140347A4FULL;
constexpr uintptr_t kAddrW32IdmXInputProbeMid     = 0x140347426ULL;
constexpr uintptr_t kAddrW32IdmXInputProbeSkip    = 0x14034744FULL;
constexpr uintptr_t kAddrW32IdmDirectInputMid     = 0x140347530ULL;
constexpr uintptr_t kAddrW32IdmDirectInputSkip    = 0x140347578ULL;
constexpr uintptr_t kAddrW32IdmEnumDiCallback     = 0x140343DD0ULL;
constexpr uintptr_t kAddrW32IdmEnumDiCallbackEnd  = 0x140343EE9ULL;
constexpr uintptr_t kAddrInputMgrCreateDevices    = 0x14028B220ULL;
constexpr uintptr_t kAddrInputMgrCreateDevicesEnd = 0x14028B5B3ULL;
constexpr uintptr_t kIatDirectInput8Create        = 0x1413AA048ULL;
constexpr uintptr_t kIatXInputGetCapabilities     = 0x1413AB140ULL;

constexpr GUID kIidIDirectInput8A = {
    0xBF798030u, 0x483Au, 0x4DA2u, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}
};
constexpr DWORD  kDirectInputVersion       = 0x0800u;
constexpr DWORD  kDi8DevClassGameCtrl      = 4u;
constexpr DWORD  kDiEdflAttachedOnly       = 1u;
constexpr DWORD  kXInputFlagGamepad        = 1u;
constexpr size_t kDiDeviceInstanceSize     = 0x244u;
constexpr size_t kDiGuidProductData1Offset = 0x14u;
constexpr size_t kXInputCapsSize           = 20u;
constexpr size_t kOffXInputPadConnected    = 0x0Cu;
constexpr size_t kOffXInputPadCaps         = 0x20u;
constexpr size_t kOffW32IdmDirectInput8    = 0x08u;
constexpr size_t kMaxAsyncDiDevices        = 16u;

// Verified NFS14.exe v1.4.0.0 x64 .rdata IAT slots for XGamepad.dll.
// XGamepad.dll wraps legacy 2013 ControllerManager.dll (\\.\XboxGIP client).
// On Windows 10/11, CreateFileW succeeds against inbox xboxgip.sys (skipping the 666 ms
// failure sleep), DeviceIoControl(0x40001C10) fails immediately, and the thread loops with
// zero sleep (~378k syscalls/s, 1 full CPU core) while never finding a controller.
constexpr uintptr_t kIatXGamepadTerminate  = 0x1413AB118ULL;
constexpr uintptr_t kIatXGamepadGetList    = 0x1413AB120ULL;
constexpr uintptr_t kIatXGamepadRelease    = 0x1413AB128ULL;
constexpr uintptr_t kIatXGamepadInitialize = 0x1413AB130ULL;

// Verified NFS14.exe v1.4.0.0 x64 .rdata IAT slots for USER32 cursor/capture APIs.
// Every call site in NFS14.exe lives inside Win32RawMouse / Win32RawKeyboard:
//   - ClipCursor              (0x1413AAE90): Win32RawMouse::applyClipCursor, setCaptured
//   - SetCursorPos            (0x1413AAEA0): Win32RawMouse::recenterCursor, setCursorPos, setCursorLock, wndProc
//   - ShowCursor              (0x1413AAEA8): Win32RawMouse::setCaptured, fb::setCursorVisibility
//   - RegisterRawInputDevices (0x1413AAE68): Win32RawMouse/Win32RawKeyboard registration
constexpr uintptr_t kIatUser32RegisterRawInputDevices = 0x1413AAE68ULL;
constexpr uintptr_t kIatUser32ClipCursor              = 0x1413AAE90ULL;
constexpr uintptr_t kIatUser32SetCursorPos            = 0x1413AAEA0ULL;
constexpr uintptr_t kIatUser32ShowCursor              = 0x1413AAEA8ULL;

struct EmptyXGamepadVector {
    void* begin = nullptr;
    void* end   = nullptr;
    void* cap   = nullptr;
};
static_assert(sizeof(EmptyXGamepadVector) == 24u);

using FnXGamepadRelease = void(__fastcall*)(void*);

std::atomic<bool>                g_installed{false};
std::atomic<uint32_t>            g_activeInputCalls{0};
ru::NoDestruct<SafetyHookInline> g_rawKeyboardUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadIsConnectedHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadReadHook{};
ru::NoDestruct<SafetyHookInline> g_isXInputDeviceViaWmiHook{};
ru::NoDestruct<SafetyHookMid>    g_w32IdmXInputProbeMidHook{};
ru::NoDestruct<SafetyHookMid>    g_w32IdmDirectInputMidHook{};
ru::NoDestruct<SafetyHookInline> g_inputMgrCreateDevicesHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpPauseMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawMouseButtonsMidHook{};

EmptyXGamepadVector            g_emptyXGamepadVec{};
std::atomic<FnXGamepadRelease> g_origXGamepadRelease{nullptr};

uint8_t __fastcall Hooked_InitializeXGamepad() noexcept {
    return 0u;
}

void __fastcall Hooked_TerminateXGamepad() noexcept {
}

void* __fastcall Hooked_GetGamepads() noexcept {
    return &g_emptyXGamepadVec;
}

void __fastcall Hooked_ReleaseGamepads(void* vec) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (vec == nullptr || vec == &g_emptyXGamepadVec) {
        return;
    }
    if (const FnXGamepadRelease orig = g_origXGamepadRelease.load(std::memory_order_acquire)) {
        orig(vec);
    }
}

char ToLowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c;
}

size_t FindAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return std::string_view::npos;
    }
    const size_t lastStart = haystack.size() - needle.size();
    for (size_t i = 0; i <= lastStart; ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (ToLowerAscii(haystack[i + j]) != ToLowerAscii(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return i;
        }
    }
    return std::string_view::npos;
}

bool ParseHex4AfterTag(std::string_view haystack, std::string_view tag, uint32_t& outVal) noexcept {
    const size_t pos = FindAsciiCaseInsensitive(haystack, tag);
    if (pos == std::string_view::npos) {
        return false;
    }
    const size_t start = pos + tag.size();
    uint32_t value = 0u;
    size_t digits = 0u;
    while (digits < 4u && (start + digits) < haystack.size()) {
        const char ch = ToLowerAscii(haystack[start + digits]);
        uint32_t nibble = 0u;
        if (ch >= '0' && ch <= '9') {
            nibble = static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            nibble = static_cast<uint32_t>(ch - 'a' + 10);
        } else {
            break;
        }
        value = (value << 4u) | nibble;
        ++digits;
    }
    if (digits == 0u) {
        return false;
    }
    outVal = value;
    return true;
}

bool IsXInputDeviceFast(uint32_t targetVidPid, bool& outEnumOk) {
    static constexpr UINT kMaxRawInputDevices = 4096u;
    static constexpr UINT kMaxDeviceNameChars = 4096u;

    outEnumOk = false;
    std::vector<RAWINPUTDEVICELIST> devices;
    UINT deviceCount = 0u;
    for (int attempt = 0; attempt < 2; ++attempt) {
        UINT required = 0u;
        if (GetRawInputDeviceList(nullptr, &required, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
            break;
        }
        if (required == 0u) {
            outEnumOk = true;
            deviceCount = 0u;
            break;
        }
        if (required > kMaxRawInputDevices) {
            break;
        }
        devices.resize(required);
        UINT count = required;
        const UINT ret = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
        if (ret != static_cast<UINT>(-1)) {
            outEnumOk = true;
            deviceCount = (ret <= required) ? ret : required;
            break;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
    }

    if (!outEnumOk || deviceCount == 0u) {
        return false;
    }

    std::string nameBuf;
    for (UINT i = 0; i < deviceCount; ++i) {
        const RAWINPUTDEVICELIST& dev = devices[i];
        if (dev.dwType != RIM_TYPEHID) {
            continue;
        }
        UINT nameLen = 0u;
        if (GetRawInputDeviceInfoA(dev.hDevice, RIDI_DEVICENAME, nullptr, &nameLen) == static_cast<UINT>(-1) ||
            nameLen == 0u || nameLen > kMaxDeviceNameChars) {
            continue;
        }
        nameBuf.resize(nameLen);
        UINT copied = nameLen;
        if (GetRawInputDeviceInfoA(dev.hDevice, RIDI_DEVICENAME, nameBuf.data(), &copied) == static_cast<UINT>(-1) ||
            copied == 0u) {
            continue;
        }
        const size_t validLen = (copied <= nameBuf.size()) ? static_cast<size_t>(copied) : nameBuf.size();
        std::string_view view(nameBuf.data(), validLen);
        while (!view.empty() && view.back() == '\0') {
            view.remove_suffix(1u);
        }
        if (FindAsciiCaseInsensitive(view, "IG_") == std::string_view::npos) {
            continue;
        }

        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT infoLen = sizeof(info);
        if (GetRawInputDeviceInfoA(dev.hDevice, RIDI_DEVICEINFO, &info, &infoLen) != static_cast<UINT>(-1) &&
            info.dwType == RIM_TYPEHID) {
            const uint32_t devVidPid =
                ((info.hid.dwProductId & 0xFFFFu) << 16u) | (info.hid.dwVendorId & 0xFFFFu);
            if (devVidPid == targetVidPid) {
                return true;
            }
        }

        uint32_t parsedVid = 0u;
        uint32_t parsedPid = 0u;
        const bool hasVid = ParseHex4AfterTag(view, "VID_", parsedVid);
        const bool hasPid = ParseHex4AfterTag(view, "PID_", parsedPid);
        if (hasVid || hasPid) {
            const uint32_t tagVidPid = ((parsedPid & 0xFFFFu) << 16u) | (parsedVid & 0xFFFFu);
            if (tagVidPid == targetVidPid) {
                return true;
            }
        }
    }
    return false;
}

bool __fastcall Hooked_IsXInputDeviceViaWmi(const uint32_t* vidPid) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vidPid))) {
        return false;
    }
    uint32_t targetVidPid = 0u;
    if (!ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(vidPid), targetVidPid)) {
        return false;
    }
    bool enumOk = false;
    const bool isXInput = IsXInputDeviceFast(targetVidPid, enumOk);
    if (!enumOk) {
        return (*g_isXInputDeviceViaWmiHook) ? g_isXInputDeviceViaWmiHook->call<bool>(vidPid) : false;
    }
    return isXInput;
}

using FnXInputGetCapabilities = DWORD(WINAPI*)(DWORD, DWORD, void*);
using FnDirectInput8Create    = HRESULT(WINAPI*)(HINSTANCE, DWORD, const GUID&, void**, void*);
using FnDiEnumCallback        = int(__stdcall*)(const void*, void*);
using FnDiEnumDevices         = HRESULT(__stdcall*)(void*, DWORD, FnDiEnumCallback, void*, DWORD);
using FnEnumDiDeviceCallback  = int(__fastcall*)(const void*, void*);

struct AsyncInputState {
    uintptr_t                                               mgrPtr = 0u;
    uintptr_t                                               xinputPads[4]{};
    uint8_t                                                 xinputCaps[4][kXInputCapsSize]{};
    bool                                                    xinputConnected[4]{};
    void*                                                   directInput8 = nullptr;
    std::array<std::array<uint8_t, kDiDeviceInstanceSize>,
               kMaxAsyncDiDevices>                          foundDiDevices{};
    uint32_t                                                foundDiCount = 0u;
    HANDLE                                                  workerThread = nullptr;
    std::atomic<bool>                                       started{false};
    std::atomic<bool>                                       finalized{false};
};

ru::NoDestruct<AsyncInputState> g_asyncInput{};

void ProbeXInputSlotsSync() noexcept {
    uintptr_t fnAddr = 0u;
    if (!ru::seh::SafeReadPtr(kIatXInputGetCapabilities, fnAddr) || fnAddr == 0u) {
        return;
    }
    const auto fn = reinterpret_cast<FnXInputGetCapabilities>(fnAddr);
    for (DWORD i = 0u; i < 4u; ++i) {
        const DWORD rc = fn(i, kXInputFlagGamepad, g_asyncInput->xinputCaps[i]);
        g_asyncInput->xinputConnected[i] = (rc != ERROR_DEVICE_NOT_CONNECTED);
    }
}

void ApplyXInputProbeResults() noexcept {
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uintptr_t pad = g_asyncInput->xinputPads[i];
        if (!ru::seh::IsPlausibleUserPtr(pad)) {
            continue;
        }
        std::memcpy(reinterpret_cast<void*>(pad + kOffXInputPadCaps),
                    g_asyncInput->xinputCaps[i],
                    kXInputCapsSize);
        *reinterpret_cast<uint32_t*>(pad + kOffXInputPadConnected) =
            g_asyncInput->xinputConnected[i] ? (i + 1u) : 0u;
    }
}

int __stdcall AsyncDiEnumCallback(const void* lpddi, void*) {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(lpddi))) {
        return 1;
    }
    uint32_t dwSize = 0u;
    uint32_t vidPid = 0u;
    if (!ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(lpddi), dwSize) ||
        !ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(lpddi) + kDiGuidProductData1Offset, vidPid)) {
        return 1;
    }
    bool enumOk = false;
    const bool isXInput = IsXInputDeviceFast(vidPid, enumOk);
    if (enumOk && isXInput) {
        return 1;
    }
    if (g_asyncInput->foundDiCount < kMaxAsyncDiDevices) {
        auto& dst = g_asyncInput->foundDiDevices[g_asyncInput->foundDiCount];
        dst.fill(0u);
        const size_t copyLen = (dwSize != 0u && dwSize < kDiDeviceInstanceSize)
            ? static_cast<size_t>(dwSize)
            : kDiDeviceInstanceSize;
        std::memcpy(dst.data(), lpddi, copyLen);
        ++g_asyncInput->foundDiCount;
    }
    return 1;
}

DWORD WINAPI AsyncInputEnumWorkerProc(LPVOID) {
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ProbeXInputSlotsSync();

    uintptr_t createAddr = 0u;
    if (ru::seh::SafeReadPtr(kIatDirectInput8Create, createAddr) && createAddr != 0u) {
        const auto fnCreate = reinterpret_cast<FnDirectInput8Create>(createAddr);
        void* pDI8 = nullptr;
        const HRESULT hr = fnCreate(
            GetModuleHandleW(nullptr),
            kDirectInputVersion,
            kIidIDirectInput8A,
            &pDI8,
            nullptr);
        if (SUCCEEDED(hr) && pDI8 != nullptr) {
            g_asyncInput->directInput8 = pDI8;
            uintptr_t vtable = 0u;
            uintptr_t enumAddr = 0u;
            if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(pDI8), vtable) &&
                ru::seh::SafeReadPtr(vtable + 0x20ULL, enumAddr) &&
                enumAddr != 0u) {
                const auto fnEnum = reinterpret_cast<FnDiEnumDevices>(enumAddr);
                (void)fnEnum(pDI8, kDi8DevClassGameCtrl, &AsyncDiEnumCallback, nullptr, kDiEdflAttachedOnly);
            }
        }
    }

    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
    return 0u;
}

void OnW32IdmXInputProbeMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    const uint32_t slot = static_cast<uint32_t>(ctx.r13 & 0xFFFFFFFFULL);
    if (slot < 4u) {
        g_asyncInput->xinputPads[slot] = ctx.rsi;
    }
    ctx.rip = kAddrW32IdmXInputProbeSkip;
}

void OnW32IdmDirectInputMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    g_asyncInput->mgrPtr = ctx.rbp;
    if (!g_asyncInput->started.exchange(true, std::memory_order_acq_rel)) {
        HANDLE hThread = CreateThread(nullptr, 0u, &AsyncInputEnumWorkerProc, nullptr, 0u, nullptr);
        if (hThread != nullptr) {
            g_asyncInput->workerThread = hThread;
            ctx.rip = kAddrW32IdmDirectInputSkip;
            return;
        }
        // Thread creation failed; complete XInput synchronously and let vanilla DirectInput run.
        ProbeXInputSlotsSync();
        ApplyXInputProbeResults();
        g_asyncInput->finalized.store(true, std::memory_order_release);
    }
}

void __fastcall Hooked_InputManagerCreateDevices(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (g_asyncInput->started.load(std::memory_order_acquire) &&
        !g_asyncInput->finalized.exchange(true, std::memory_order_acq_rel)) {
        HANDLE hThread = g_asyncInput->workerThread;
        g_asyncInput->workerThread = nullptr;
        DWORD wr = WAIT_FAILED;
        if (hThread != nullptr) {
            // Wait for worker completion (matches vanilla blocking semantics without detaching
            // a live thread writing g_asyncInput or leaking directInput8 on slow device wake).
            wr = WaitForSingleObject(hThread, INFINITE);
            CloseHandle(hThread);
        }
        if (wr == WAIT_OBJECT_0) {
            ApplyXInputProbeResults();
            const uintptr_t mgrPtr = g_asyncInput->mgrPtr;
            if (ru::seh::IsPlausibleUserPtr(mgrPtr)) {
                *reinterpret_cast<void**>(mgrPtr + kOffW32IdmDirectInput8) = g_asyncInput->directInput8;
                if (g_asyncInput->directInput8 != nullptr && g_asyncInput->foundDiCount != 0u) {
                    const auto enumCb = reinterpret_cast<FnEnumDiDeviceCallback>(kAddrW32IdmEnumDiCallback);
                    for (uint32_t i = 0u; i < g_asyncInput->foundDiCount; ++i) {
                        (void)enumCb(g_asyncInput->foundDiDevices[i].data(), reinterpret_cast<void*>(mgrPtr));
                    }
                }
            }
        } else {
            ru::log::Warn("RawInputFix: async input enumeration worker wait failed (status=0x%08lX).",
                          static_cast<unsigned long>(wr));
        }
    }
    if (*g_inputMgrCreateDevicesHook) {
        g_inputMgrCreateDevicesHook->call<void>(self);
    }
}

struct XInputSlotPollState {
    std::atomic<uint64_t> lastProbeTickMs{0u};
    std::atomic<uint32_t> lastProbeDeviceGen{0xFFFFFFFFu};
    std::atomic<bool>     verifiedConnected{false};
};
std::array<XInputSlotPollState, 4> g_xinputSlotPollState{};
std::atomic<uint32_t>              g_inputDeviceChangeGen{1u};

SRWLOCK                             g_kbStateLock = SRWLOCK_INIT;
uint8_t                             g_rawKeyboardKeys[256]{};
uint8_t                             g_maskedRawKeys[256]{};
std::atomic<bool>                   g_maskedRawKeysDirty{false};
std::atomic<bool>                   g_hasRawKeyboardState{false};
std::atomic<KeyboardFilterCallback> g_keyboardFilterCallback{nullptr};
std::atomic<bool>                   g_suppressBufferedKeyboard{false};

// Driving Pause Menu exit key-release latch: masks held menu-exit keys (Esc, Backspace, B)
// after closing the Driving Pause Menu until released so holding them never leaks into gameplay.
constexpr uint8_t   kMenuExitKbDiks[3]  = { 0x01u, 0x0Eu, 0x30u }; // DIK_ESCAPE, DIK_BACK, DIK_B
constexpr ULONGLONG kMenuExitKbMaxMs    = 2000ULL;
std::atomic<uint64_t>  g_seenMenuCloseGenKb{0};
std::atomic<uint8_t>   g_menuExitKbMask{0};
std::atomic<ULONGLONG> g_menuExitKbUntilMs{0};
std::atomic<bool>     g_mouseInputSuppressed{false};
std::atomic<bool>     g_pendingRegisterRawMouse{false};
std::atomic<bool>     g_pendingMouseCaptureSync{false};
std::atomic<bool>     g_mouseCaptureActive{false};
std::atomic<WindowMode> g_lastObservedWindowMode{WindowMode::Borderless};
std::atomic<bool>     g_sawRawMouseInput{false};
std::atomic<bool>     g_sawRawMouseWheel{false};
std::atomic<bool>     g_sawRawMouseButtons{false};
std::atomic<int32_t>  g_mouseDeltaX{0};
std::atomic<int32_t>  g_mouseDeltaY{0};
std::atomic<int32_t>  g_mouseWheelDelta{0};
std::atomic<uint32_t> g_mouseButtons{0};
std::atomic<uint32_t> g_mouseButtonsPressed{0};

using FnClipCursor              = BOOL(WINAPI*)(const RECT* lpRect);
using FnSetCursorPos            = BOOL(WINAPI*)(int x, int y);
using FnShowCursor              = int(WINAPI*)(BOOL bShow);
using FnRegisterRawInputDevices = BOOL(WINAPI*)(PCRAWINPUTDEVICE pRawInputDevices, UINT uiNumDevices, UINT cbSize);

std::atomic<FnClipCursor>              g_origClipCursor{nullptr};
std::atomic<FnSetCursorPos>            g_origSetCursorPos{nullptr};
std::atomic<FnShowCursor>              g_origShowCursor{nullptr};
std::atomic<FnRegisterRawInputDevices> g_origRegisterRawInputDevices{nullptr};

bool IsWindowedOrBorderlessMode() noexcept {
    return ru::Config::Get().windowMode != WindowMode::Fullscreen;
}

bool ShouldKeepMouseUncaptured() noexcept {
    return IsWindowedOrBorderlessMode() &&
           !g_mouseInputSuppressed.load(std::memory_order_acquire);
}

void EnsureOsCursorCountVisible() noexcept {
    int count = ShowCursor(TRUE);
    if (count > 0) {
        ShowCursor(FALSE);
        return;
    }
    for (int i = 0; i < 32 && count < 0; ++i) {
        count = ShowCursor(TRUE);
    }
}

void StripRawMouseLegacyBlockOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT deviceCount = 0;
    if (GetRegisteredRawInputDevices(nullptr, &deviceCount, sizeof(RAWINPUTDEVICE)) != 0 ||
        deviceCount == 0 || deviceCount > 32) {
        return;
    }
    RAWINPUTDEVICE existing[32]{};
    UINT fetched = deviceCount;
    if (GetRegisteredRawInputDevices(existing, &fetched, sizeof(RAWINPUTDEVICE)) == static_cast<UINT>(-1)) {
        return;
    }
    for (UINT i = 0; i < fetched; ++i) {
        if (existing[i].usUsagePage == 0x01 && existing[i].usUsage == 0x02 &&
            (existing[i].dwFlags & (RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE)) != 0u) {
            RAWINPUTDEVICE passive{};
            passive.usUsagePage = 0x01;
            passive.usUsage     = 0x02;
            passive.dwFlags     = 0u;
            passive.hwndTarget  = hwnd;
            (void)RegisterRawInputDevices(&passive, 1u, sizeof(passive));
            break;
        }
    }
}

void ClipCursorToClientRect(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }
    RECT rc{};
    if (!GetClientRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return;
    }
    POINT tl{rc.left, rc.top};
    POINT br{rc.right, rc.bottom};
    if (ClientToScreen(hwnd, &tl) && ClientToScreen(hwnd, &br)) {
        RECT screenRc{tl.x, tl.y, br.x, br.y};
        (void)ClipCursor(&screenRc);
    }
}

void RecenterCursorInClient(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }
    RECT rc{};
    if (!GetClientRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return;
    }
    POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    if (ClientToScreen(hwnd, &center)) {
        (void)SetCursorPos(center.x, center.y);
    }
}

void ReleaseMouseCaptureOnOwnerThread(HWND hwnd, bool restoreArrowCursor) noexcept {
    g_mouseCaptureActive.store(false, std::memory_order_release);
    (void)ClipCursor(nullptr);
    EnsureOsCursorCountVisible();
    if (hwnd) {
        StripRawMouseLegacyBlockOnOwnerThread(hwnd);
    }
    if (restoreArrowCursor) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
}

BOOL WINAPI Hooked_IatClipCursor(const RECT* lpRect) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    FnClipCursor orig = g_origClipCursor.load(std::memory_order_acquire);
    if (!orig) {
        orig = &ClipCursor;
    }
    if (lpRect != nullptr && ShouldKeepMouseUncaptured()) {
        return orig(nullptr);
    }
    return orig(lpRect);
}

BOOL WINAPI Hooked_IatSetCursorPos(int x, int y) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (ShouldKeepMouseUncaptured()) {
        return TRUE;
    }
    FnSetCursorPos orig = g_origSetCursorPos.load(std::memory_order_acquire);
    return orig ? orig(x, y) : SetCursorPos(x, y);
}

int WINAPI Hooked_IatShowCursor(BOOL bShow) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (bShow == FALSE && ShouldKeepMouseUncaptured()) {
        // Satisfy Frostbite's fb::setCursorVisibility hide loop without driving the OS cursor
        // display counter negative (keeps title bar, resize edges, and other monitors visible).
        return -2;
    }
    FnShowCursor orig = g_origShowCursor.load(std::memory_order_acquire);
    return orig ? orig(bShow) : ShowCursor(bShow);
}

BOOL WINAPI Hooked_IatRegisterRawInputDevices(
    PCRAWINPUTDEVICE pRawInputDevices,
    UINT uiNumDevices,
    UINT cbSize) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    FnRegisterRawInputDevices orig = g_origRegisterRawInputDevices.load(std::memory_order_acquire);
    if (!orig) {
        orig = &RegisterRawInputDevices;
    }
    if (pRawInputDevices == nullptr || uiNumDevices == 0u || uiNumDevices > 16u ||
        cbSize != sizeof(RAWINPUTDEVICE) || !IsWindowedOrBorderlessMode()) {
        return orig(pRawInputDevices, uiNumDevices, cbSize);
    }

    RAWINPUTDEVICE patched[16]{};
    bool modified = false;
    for (UINT i = 0u; i < uiNumDevices; ++i) {
        patched[i] = pRawInputDevices[i];
        if (patched[i].usUsagePage == 0x01u && patched[i].usUsage == 0x02u &&
            (patched[i].dwFlags & RIDEV_REMOVE) == 0u &&
            (patched[i].dwFlags & (RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE)) != 0u) {
            patched[i].dwFlags &= ~static_cast<DWORD>(RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE);
            modified = true;
        }
    }
    return orig(modified ? patched : pRawInputDevices, uiNumDevices, cbSize);
}

void OnInputConfigChanged(const ru::Config& cfg) noexcept {
    const WindowMode prev = g_lastObservedWindowMode.exchange(cfg.windowMode, std::memory_order_acq_rel);
    if (prev != cfg.windowMode) {
        g_pendingMouseCaptureSync.store(true, std::memory_order_release);
        if (const auto hwnd = static_cast<HWND>(ru::state::GetGameWindowHwnd())) {
            PostMessageW(hwnd, WM_NULL, 0, 0);
        }
    }
}

void OnInputCleanExit() noexcept {
    g_mouseCaptureActive.store(false, std::memory_order_release);
    (void)ClipCursor(nullptr);
}

void ClearCachedInputOnFocusLoss() noexcept {
    {
        ru::SrwExclusiveLock lock(g_kbStateLock);
        std::memset(g_rawKeyboardKeys, 0, sizeof(g_rawKeyboardKeys));
        std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
        g_maskedRawKeysDirty.store(false, std::memory_order_release);
    }
    g_hasRawKeyboardState.store(false, std::memory_order_release);
    g_mouseButtons.store(0u, std::memory_order_release);
    g_mouseButtonsPressed.store(0u, std::memory_order_release);
    g_mouseDeltaX.store(0, std::memory_order_relaxed);
    g_mouseDeltaY.store(0, std::memory_order_relaxed);
    g_mouseWheelDelta.store(0, std::memory_order_relaxed);
}

bool ReadRawKeyboardFrameSeh(const void* rawKb, uint8_t outFrame[256]) noexcept {
    if (!rawKb || !outFrame) {
        return false;
    }
    __try {
        const auto* src = static_cast<const uint8_t*>(rawKb) + 0xA8;
        std::memcpy(outFrame, src, 256u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteRawKeyboardFrameSeh(void* rawKb, const uint8_t inFrame[256]) noexcept {
    if (!rawKb || !inFrame) {
        return;
    }
    __try {
        auto* dst = static_cast<uint8_t*>(rawKb) + 0xA8;
        std::memcpy(dst, inFrame, 256u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_RawKeyboardUpdate(void* self, float dt, uint8_t skipFlag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (*g_rawKeyboardUpdateHook) {
        g_rawKeyboardUpdateHook->call<void>(self, dt, skipFlag);
    }
    if (!self || skipFlag != 0u) {
        return;
    }

    uint8_t frameKeys[256]{};
    if (!ReadRawKeyboardFrameSeh(self, frameKeys)) {
        return;
    }

    bool promotedFastTap = false;
    for (size_t i = 0; i < 256u; ++i) {
        // Key pressed and released inside one sample interval (wentDown | wentUp, held == 0).
        // Promote bit 0 (isDown) on this single latched snapshot so gameplay concepts (which poll
        // isDown via InputConcept::getLevel) observe sub-33 ms taps; pending[i] is already 0.
        if ((frameKeys[i] & 0x07u) == 0x06u) {
            frameKeys[i] |= 0x01u;
            promotedFastTap = true;
        }
    }

    bool maskedMenuExitKey = false;
    const uint64_t menuCloseGen = ru::state::GetDrivingMenuCloseGeneration();
    if (menuCloseGen != g_seenMenuCloseGenKb.load(std::memory_order_acquire)) {
        g_seenMenuCloseGenKb.store(menuCloseGen, std::memory_order_release);
        uint8_t heldMask = 0u;
        for (size_t i = 0; i < std::size(kMenuExitKbDiks); ++i) {
            if ((frameKeys[kMenuExitKbDiks[i]] & 0x03u) != 0u) {
                heldMask |= static_cast<uint8_t>(1u << i);
            }
        }
        g_menuExitKbMask.store(heldMask, std::memory_order_release);
        if (heldMask != 0u) {
            g_menuExitKbUntilMs.store(GetTickCount64() + kMenuExitKbMaxMs, std::memory_order_release);
        }
    }
    const uint8_t exitKbMask = g_menuExitKbMask.load(std::memory_order_acquire);
    if (exitKbMask != 0u) {
        const bool expired = (GetTickCount64() >= g_menuExitKbUntilMs.load(std::memory_order_acquire));
        uint8_t remaining = 0u;
        for (size_t i = 0; i < std::size(kMenuExitKbDiks); ++i) {
            const uint8_t bit = static_cast<uint8_t>(1u << i);
            if ((exitKbMask & bit) == 0u) {
                continue;
            }
            const uint8_t dik = kMenuExitKbDiks[i];
            if (!expired && (frameKeys[dik] & 0x03u) != 0u) {
                remaining |= bit;
                frameKeys[dik] = 0u;
                maskedMenuExitKey = true;
            } else if (frameKeys[dik] != 0u) {
                // Suppress the release edge (bit 2) of a key whose press was masked.
                frameKeys[dik] = 0u;
                maskedMenuExitKey = true;
            }
        }
        g_menuExitKbMask.store(remaining, std::memory_order_release);
    }

    uint8_t rawSnapshot[256]{};
    uint8_t mutableGameKeys[256]{};
    bool anyKeyActivity = false;
    for (size_t i = 0; i < 256u; ++i) {
        if ((frameKeys[i] & 0x03u) != 0u) {
            rawSnapshot[i]     = 0x80u;
            mutableGameKeys[i] = 0x80u;
            if (i != 0u) {
                anyKeyActivity = true;
            }
        }
    }

    if (anyKeyActivity) {
                ru::state::NotifyKeyboardActivity();
    }

    {
        ru::SrwExclusiveLock lock(g_kbStateLock);
        std::memcpy(g_rawKeyboardKeys, rawSnapshot, 256u);
    }
    g_hasRawKeyboardState.store(true, std::memory_order_release);

    if (const KeyboardFilterCallback cb = g_keyboardFilterCallback.load(std::memory_order_acquire)) {
        const bool suppressAll = cb(rawSnapshot, mutableGameKeys);
        g_suppressBufferedKeyboard.store(suppressAll, std::memory_order_release);
        if (suppressAll) {
            std::memset(frameKeys, 0, 256u);
            if (g_maskedRawKeysDirty.load(std::memory_order_acquire)) {
                ru::SrwExclusiveLock lock(g_kbStateLock);
                std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
                g_maskedRawKeysDirty.store(false, std::memory_order_release);
            }
            WriteRawKeyboardFrameSeh(self, frameKeys);
        } else {
            bool modified = false;
            bool anyMasked = false;
            {
                ru::SrwExclusiveLock lock(g_kbStateLock);
                for (size_t i = 0; i < 256u; ++i) {
                    if (rawSnapshot[i] != 0u && mutableGameKeys[i] == 0u) {
                        frameKeys[i]       = 0u;
                        g_maskedRawKeys[i] = 1u;
                        modified           = true;
                        anyMasked          = true;
                    } else if (rawSnapshot[i] == 0u && g_maskedRawKeys[i] != 0u) {
                        g_maskedRawKeys[i] = 0u;
                        if (frameKeys[i] != 0u) {
                            frameKeys[i] = 0u;
                            modified     = true;
                        }
                    } else if (g_maskedRawKeys[i] != 0u) {
                        anyMasked = true;
                    }
                }
                g_maskedRawKeysDirty.store(anyMasked, std::memory_order_release);
            }
            if (modified || promotedFastTap || maskedMenuExitKey) {
                WriteRawKeyboardFrameSeh(self, frameKeys);
            }
        }
    } else {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
        if (g_maskedRawKeysDirty.load(std::memory_order_acquire)) {
            ru::SrwExclusiveLock lock(g_kbStateLock);
            std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
            g_maskedRawKeysDirty.store(false, std::memory_order_release);
        }
        if (promotedFastTap || maskedMenuExitKey) {
            WriteRawKeyboardFrameSeh(self, frameKeys);
        }
    }
}

void PreserveWentDownOnRelease(uintptr_t byteAddr) noexcept {
    uint8_t cur = 0u;
    if (ru::seh::SafeReadU8(byteAddr, cur)) {
        (void)ru::seh::SafeWriteU8(byteAddr, static_cast<uint8_t>((cur & 0x02u) | 0x04u));
    }
}

void OnRawKbKeyUpPauseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    PreserveWentDownOnRelease(ctx.rbx + 0x26DULL);
    ctx.rip = kAddrRawKbKeyUpPauseResume;
}

void OnRawKbKeyUpMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (ctx.rdx < 256ULL) {
        PreserveWentDownOnRelease(ctx.rbx + ctx.rdx + 0x1A8ULL);
    }
    ctx.rip = kAddrRawKbKeyUpResume;
}

void OnRawMouseButtonsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    uint8_t lo = 0u;
    uint8_t hi = 0u;
    if (!ru::seh::SafeReadU8(ctx.rbp - 0x15ULL, lo) ||
        !ru::seh::SafeReadU8(ctx.rbp - 0x14ULL, hi)) {
        return;
    }
    const uint16_t flags = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8u));
    for (uint32_t i = 0u; i < 5u; ++i) {
        const uint16_t downMask = static_cast<uint16_t>(1u << (i * 2u));
        const uint16_t upMask   = static_cast<uint16_t>(1u << (i * 2u + 1u));
        if ((flags & (downMask | upMask)) == 0u) {
            continue;
        }
        const uintptr_t btnAddr = ctx.rsi + 0x10CULL + i;
        uint8_t cur = 0u;
        if (ru::seh::SafeReadU8(btnAddr, cur)) {
            if ((flags & downMask) != 0u) {
                cur = static_cast<uint8_t>(cur | 0x03u);
            }
            if ((flags & upMask) != 0u) {
                cur = static_cast<uint8_t>((cur & 0x02u) | 0x04u);
            }
            (void)ru::seh::SafeWriteU8(btnAddr, cur);
        }
    }
    ctx.rax = flags;
    ctx.rip = kAddrRawMouseButtonsResume;
}

bool ShouldProbeDisconnectedXInputSlot(uint32_t slot, uint64_t nowMs, uint32_t devGen) noexcept {
    if (slot >= g_xinputSlotPollState.size()) {
        return true;
    }
    auto& state = g_xinputSlotPollState[slot];
    const uint32_t lastGen = state.lastProbeDeviceGen.load(std::memory_order_acquire);
    const uint64_t lastMs  = state.lastProbeTickMs.load(std::memory_order_acquire);
    if (lastGen == devGen && nowMs >= lastMs && (nowMs - lastMs) < kXInputDisconnectedBackoffMs) {
        return false;
    }
    state.lastProbeTickMs.store(nowMs, std::memory_order_release);
    state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
    return true;
}

uint8_t __fastcall Hooked_XInputPadIsConnected(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (!*g_xinputPadIsConnectedHook) {
        return 0u;
    }
    if (!self) {
        return g_xinputPadIsConnectedHook->call<uint8_t>(self);
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(self);
    uint32_t slot = 0u;
    uint32_t handle = 0u;
    if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
        ru::seh::SafeReadU32(base + 0x0CULL, handle) &&
        slot < g_xinputSlotPollState.size()) {
        auto& state = g_xinputSlotPollState[slot];
        const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);

        if (handle != 0u) {
            if (state.verifiedConnected.load(std::memory_order_acquire) &&
                state.lastProbeDeviceGen.load(std::memory_order_acquire) == devGen) {
                return 1u;
            }
            const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
            state.verifiedConnected.store(ok != 0u, std::memory_order_release);
            state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
            state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
            return ok;
        }

        state.verifiedConnected.store(false, std::memory_order_release);
        if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
            return 0u;
        }
        const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
        state.verifiedConnected.store(ok != 0u, std::memory_order_release);
        return ok;
    }

    return g_xinputPadIsConnectedHook->call<uint8_t>(self);
}

void __fastcall Hooked_XInputPadRead(void* self, float dt, uint8_t pollOnly) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (!std::isfinite(dt) || dt < 1e-4f) {
        dt = 1.0f / 30.0f;
    }
    if (!*g_xinputPadReadHook) {
        return;
    }

    uint32_t slot = 0xFFFFFFFFu;
    uint32_t oldHandle = 0u;
    bool hasSlotInfo = false;
    if (self) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(self);
        if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
            ru::seh::SafeReadU32(base + 0x0CULL, oldHandle) &&
            slot < g_xinputSlotPollState.size()) {
            hasSlotInfo = true;
            if (oldHandle == 0u) {
                g_xinputSlotPollState[slot].verifiedConnected.store(false, std::memory_order_release);
                const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);
                if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
                    return;
                }
            }
        }
    }

    g_xinputPadReadHook->call<void>(self, dt, pollOnly);

    if (hasSlotInfo) {
        uint32_t newHandle = 0u;
        if (ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(self) + 0x0CULL, newHandle)) {
            auto& state = g_xinputSlotPollState[slot];
            state.verifiedConnected.store(newHandle != 0u, std::memory_order_release);
            if (oldHandle != 0u && newHandle == 0u) {
                state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
                state.lastProbeDeviceGen.store(
                    g_inputDeviceChangeGen.load(std::memory_order_acquire),
                    std::memory_order_release);
            }
        }
    }
}

void EnsureRawMouseRegisteredOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT deviceCount = 0;
    if (GetRegisteredRawInputDevices(nullptr, &deviceCount, sizeof(RAWINPUTDEVICE)) == 0 && deviceCount > 0 && deviceCount <= 32) {
        RAWINPUTDEVICE existing[32]{};
        UINT fetched = deviceCount;
        if (GetRegisteredRawInputDevices(existing, &fetched, sizeof(RAWINPUTDEVICE)) != static_cast<UINT>(-1)) {
            for (UINT i = 0; i < fetched; ++i) {
                if (existing[i].usUsagePage == 0x01 && existing[i].usUsage == 0x02 &&
                    (existing[i].hwndTarget == hwnd || existing[i].hwndTarget == nullptr) &&
                    (existing[i].dwFlags & (RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE)) == 0u) {
                    return; // Passive mouse raw input already registered for this window
                }
            }
        }
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage     = 0x02; // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags     = 0;
    rid.hwndTarget  = hwnd;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        ru::log::Debug("RawInputFix: Registered mouse Raw Input on game HWND 0x%p for Photo Mode.", static_cast<void*>(hwnd));
    }
}

void SyncMouseCaptureOnOwnerThread(HWND hwnd, bool isForeground) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const bool suppressed = g_mouseInputSuppressed.load(std::memory_order_acquire);
    if (suppressed && isForeground && !IsIconic(hwnd)) {
        EnsureRawMouseRegisteredOnOwnerThread(hwnd);
        ClipCursorToClientRect(hwnd);
        RecenterCursorInClient(hwnd);
        SetCursor(nullptr);
        g_mouseCaptureActive.store(true, std::memory_order_release);
    } else if (ShouldKeepMouseUncaptured()) {
        ReleaseMouseCaptureOnOwnerThread(hwnd, !isForeground);
    } else if (!isForeground || IsIconic(hwnd)) {
        ReleaseMouseCaptureOnOwnerThread(hwnd, true);
    } else if (g_mouseCaptureActive.exchange(false, std::memory_order_acq_rel)) {
        // Exited Photo Mode while in Exclusive Fullscreen: keep cursor clipped to client rect.
        ClipCursorToClientRect(hwnd);
    }
}

ru::events::WndProcResult RawInputWndProcObserver(void* rawHwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) {
    ru::events::WndProcResult res{};
    const auto hwnd = static_cast<HWND>(rawHwnd);
    if (!hwnd) {
        return res;
    }

    if (g_pendingRegisterRawMouse.exchange(false, std::memory_order_acq_rel)) {
        EnsureRawMouseRegisteredOnOwnerThread(hwnd);
    }
    if (g_pendingMouseCaptureSync.exchange(false, std::memory_order_acq_rel)) {
        const bool fg = (GetForegroundWindow() == hwnd) && !IsIconic(hwnd);
        SyncMouseCaptureOnOwnerThread(hwnd, fg);
    }

    const bool suppressed = g_mouseInputSuppressed.load(std::memory_order_acquire);

    switch (msg) {
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT && (IsWindowedOrBorderlessMode() || suppressed)) {
                const bool fg = (GetForegroundWindow() == hwnd) && !IsIconic(hwnd);
                SetCursor(fg ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
                res.handled = true;
                res.lresult = TRUE;
                return res;
            }
            break;
        }
        case WM_INPUT: {
            if (!suppressed) {
                break;
            }
            UINT size = 0;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) == 0 &&
                size > 0 && size <= 128) {
                alignas(8) uint8_t buf[128]{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
                    const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
                    if (raw->header.dwType == RIM_TYPEMOUSE) {
                        const RAWMOUSE& m = raw->data.mouse;
                        if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                            if (m.lLastX != 0) {
                                g_mouseDeltaX.fetch_add(static_cast<int32_t>(m.lLastX), std::memory_order_relaxed);
                            }
                            if (m.lLastY != 0) {
                                g_mouseDeltaY.fetch_add(static_cast<int32_t>(m.lLastY), std::memory_order_relaxed);
                            }
                            g_sawRawMouseInput.store(true, std::memory_order_release);
                        }
                        if (m.usButtonFlags != 0) {
                            constexpr uint32_t kRawBtnMask =
                                RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP |
                                RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP |
                                RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP;
                            if ((m.usButtonFlags & kRawBtnMask) != 0) {
                                g_sawRawMouseButtons.store(true, std::memory_order_release);
                                uint32_t btns    = g_mouseButtons.load(std::memory_order_relaxed);
                                uint32_t pressed = 0u;
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)   { btns |= 0x1u; pressed |= 0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP)     { btns &= ~0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)  { btns |= 0x2u; pressed |= 0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)    { btns &= ~0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN) { btns |= 0x4u; pressed |= 0x4u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)   { btns &= ~0x4u; }
                                g_mouseButtons.store(btns, std::memory_order_release);
                                if (pressed != 0u) {
                                    g_mouseButtonsPressed.fetch_or(pressed, std::memory_order_release);
                                }
                            }
                            if (m.usButtonFlags & RI_MOUSE_WHEEL) {
                                const int16_t wheel = static_cast<int16_t>(m.usButtonData);
                                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
                                g_sawRawMouseWheel.store(true, std::memory_order_release);
                            }
                        }
                        if (ru::state::IsGameWindowForeground()) {
                            RecenterCursorInClient(hwnd);
                        }
                        res.handled = true;
                        res.lresult = (IsWindowUnicode(hwnd) != FALSE)
                                          ? DefWindowProcW(hwnd, msg, wParam, lParam)
                                          : DefWindowProcA(hwnd, msg, wParam, lParam);
                        return res;
                    }
                }
            }
            break;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP: {
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                const uint32_t bit =
                    (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 0x1u :
                    (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 0x2u : 0x4u;
                const bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN);
                if (down) {
                    g_mouseButtons.fetch_or(bit, std::memory_order_release);
                    g_mouseButtonsPressed.fetch_or(bit, std::memory_order_release);
                } else {
                    g_mouseButtons.fetch_and(~bit, std::memory_order_release);
                }
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        }
        case WM_MOUSEWHEEL: {
            if (!g_sawRawMouseWheel.load(std::memory_order_acquire)) {
                const int16_t wheel = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire)) {
                res.handled = true;
                res.lresult = 0;
                return res;
            }
            break;
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire) && wParam != VK_F4) {
                res.handled = true;
                res.lresult = 0;
                return res;
            }
            break;
        case WM_DEVICECHANGE:
            g_inputDeviceChangeGen.fetch_add(1u, std::memory_order_acq_rel);
            break;
        case WM_KILLFOCUS:
            ClearCachedInputOnFocusLoss();
            ReleaseMouseCaptureOnOwnerThread(hwnd, true);
            break;
        case WM_ACTIVATE: {
            const bool active = (LOWORD(wParam) != WA_INACTIVE) && (HIWORD(wParam) == 0u);
            if (!active) {
                ReleaseMouseCaptureOnOwnerThread(hwnd, true);
            } else if (suppressed) {
                SyncMouseCaptureOnOwnerThread(hwnd, true);
            } else if (IsWindowedOrBorderlessMode()) {
                ReleaseMouseCaptureOnOwnerThread(hwnd, false);
            }
            break;
        }
        case WM_ACTIVATEAPP:
            if (wParam == FALSE) {
                ClearCachedInputOnFocusLoss();
                ReleaseMouseCaptureOnOwnerThread(hwnd, true);
            } else if (suppressed) {
                SyncMouseCaptureOnOwnerThread(hwnd, !IsIconic(hwnd));
            } else if (IsWindowedOrBorderlessMode()) {
                ReleaseMouseCaptureOnOwnerThread(hwnd, false);
            }
            break;
        default:
            break;
    }
    return res;
}

} // namespace

void InstallRawInputFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_lastObservedWindowMode.store(ru::Config::Get().windowMode, std::memory_order_release);
    ru::events::RegisterOnConfigChanged(&OnInputConfigChanged);
    ru::events::RegisterOnCleanExit(&OnInputCleanExit);
    ru::events::RegisterWndProcObserver(&RawInputWndProcObserver);
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Prevent stock Win32RawMouse from clipping, recentering, globally hiding via ShowCursor,
    // or blocking legacy mouse messages (RIDEV_NOLEGACY) in Windowed/Borderless mode unless
    // Photo Mode is actively capturing relative mouse look.
    {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        HMODULE hWin32u = GetModuleHandleW(L"win32u.dll");
        auto isUser32Target = [hUser32, hWin32u](uintptr_t p, const char* exportName) noexcept -> bool {
            if (!ru::seh::IsPlausibleUserPtr(p)) {
                return false;
            }
            if ((hUser32 != nullptr && ru::mem::IsPointerInsideModule(hUser32, p)) ||
                (hWin32u != nullptr && ru::mem::IsPointerInsideModule(hWin32u, p))) {
                return true;
            }
            return hUser32 != nullptr &&
                   p == reinterpret_cast<uintptr_t>(GetProcAddress(hUser32, exportName));
        };

        uintptr_t pClip = 0, pSetPos = 0, pShow = 0, pRegRaw = 0;
        if (ru::seh::SafeReadPtr(kIatUser32ClipCursor, pClip) && isUser32Target(pClip, "ClipCursor") &&
            ru::seh::SafeReadPtr(kIatUser32SetCursorPos, pSetPos) && isUser32Target(pSetPos, "SetCursorPos") &&
            ru::seh::SafeReadPtr(kIatUser32ShowCursor, pShow) && isUser32Target(pShow, "ShowCursor") &&
            ru::seh::SafeReadPtr(kIatUser32RegisterRawInputDevices, pRegRaw) && isUser32Target(pRegRaw, "RegisterRawInputDevices")) {
            g_origClipCursor.store(reinterpret_cast<FnClipCursor>(pClip), std::memory_order_release);
            g_origSetCursorPos.store(reinterpret_cast<FnSetCursorPos>(pSetPos), std::memory_order_release);
            g_origShowCursor.store(reinterpret_cast<FnShowCursor>(pShow), std::memory_order_release);
            g_origRegisterRawInputDevices.store(reinterpret_cast<FnRegisterRawInputDevices>(pRegRaw), std::memory_order_release);

            void* origClip = nullptr;
            void* origSetPos = nullptr;
            void* origShow = nullptr;
            void* origRegRaw = nullptr;
            const ru::hooks::VtablePatchSpec kMouseIatPatches[] = {
                {kIatUser32ClipCursor,              0u, reinterpret_cast<void*>(&Hooked_IatClipCursor),              &origClip,   "User32::ClipCursor"},
                {kIatUser32SetCursorPos,            0u, reinterpret_cast<void*>(&Hooked_IatSetCursorPos),            &origSetPos, "User32::SetCursorPos"},
                {kIatUser32ShowCursor,              0u, reinterpret_cast<void*>(&Hooked_IatShowCursor),              &origShow,   "User32::ShowCursor"},
                {kIatUser32RegisterRawInputDevices, 0u, reinterpret_cast<void*>(&Hooked_IatRegisterRawInputDevices), &origRegRaw, "User32::RegisterRawInputDevices"},
            };
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            if (tx.AddVtablePatchTable(kMouseIatPatches, std::size(kMouseIatPatches))) {
                tx.Commit();
                if (origClip)   g_origClipCursor.store(reinterpret_cast<FnClipCursor>(origClip), std::memory_order_release);
                if (origSetPos) g_origSetCursorPos.store(reinterpret_cast<FnSetCursorPos>(origSetPos), std::memory_order_release);
                if (origShow)   g_origShowCursor.store(reinterpret_cast<FnShowCursor>(origShow), std::memory_order_release);
                if (origRegRaw) g_origRegisterRawInputDevices.store(reinterpret_cast<FnRegisterRawInputDevices>(origRegRaw), std::memory_order_release);
                ru::log::Debug("RawInputFix: Armed uncaptured Windowed/Borderless mouse policy (4/4 User32 IAT hooks).");
            } else {
                tx.Rollback();
                g_origClipCursor.store(nullptr, std::memory_order_release);
                g_origSetCursorPos.store(nullptr, std::memory_order_release);
                g_origShowCursor.store(nullptr, std::memory_order_release);
                g_origRegisterRawInputDevices.store(nullptr, std::memory_order_release);
                ru::log::Warn("RawInputFix: Failed to patch User32 mouse IAT slots; rolled back.");
            }
        } else {
            ru::log::Warn("RawInputFix: Unexpected User32 IAT targets for mouse capture guard; skipping.");
        }
    }

    // Hook Win32RawKeyboard::update (0x14034A7B0, vtable 0x141453670 slot 1) so Photo Mode
    // receives live Raw Input keyboard state, masks its toggle key, and suppresses gameplay keys
    // cleanly while active (NFS14.exe uses WM_INPUT RIM_TYPEKEYBOARD rather than DirectInput8
    // GetDeviceState for PC keyboard polling).
    {
        static constexpr uint8_t kSigRawKeyboardUpdate[16] = {
            0x45, 0x84, 0xC0, 0x75, 0x2C, 0x48, 0x8D, 0x81,
            0xA8, 0x01, 0x00, 0x00, 0xBA, 0x00, 0x01, 0x00,
        };
        const bool vtableOk =
            ru::mem::IsMemoryReadable(kVtableWin32RawKeyboard + 0x08ULL, sizeof(uintptr_t)) &&
            (*reinterpret_cast<const uintptr_t*>(kVtableWin32RawKeyboard + 0x08ULL) == kAddrRawKeyboardUpdate);
        const bool leafBoundsOk =
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdate - 1ULL, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdate - 1ULL) == 0xCCu) &&
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdateEnd, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdateEnd) == 0xCCu);
        const bool prologOk = ru::mem::VerifyBytesEqual(
            kAddrRawKeyboardUpdate, kSigRawKeyboardUpdate, sizeof(kSigRawKeyboardUpdate));
        if (vtableOk && leafBoundsOk && prologOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            if (tx.AddInline(g_rawKeyboardUpdateHook, kAddrRawKeyboardUpdate, reinterpret_cast<void*>(&Hooked_RawKeyboardUpdate), "Win32RawKeyboard::update")) {
                tx.Commit();
                ru::log::Debug("RawInputFix: Hooked Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            } else {
                ru::log::Warn("RawInputFix: Failed to hook Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            }
        } else {
            ru::log::Warn("RawInputFix: Signature/vtable mismatch at Win32RawKeyboard::update (0x%llX); skipping hook.",
                          static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
        }
    }

    // Preserve bit 1 (wentDown) on key-up and mouse button-up inside Win32RawKeyboard::wndProc
    // (0x14034D74D, 0x14034D78E) and Win32RawMouse::wndProc (0x14034DA8D..0x14034DB0A) so fast
    // taps shorter than one 33.3 ms sample window are not dropped.
    {
        static constexpr uint8_t kSigRawKbKeyUpPause[9] = { 0xC6, 0x83, 0x6D, 0x02, 0x00, 0x00, 0x04, 0xEB, 0x40 };
        static constexpr uint8_t kSigRawKbKeyUp[8]      = { 0xC6, 0x84, 0x1A, 0xA8, 0x01, 0x00, 0x00, 0x04 };
        static constexpr uint8_t kSigRawMouseButtons[10] = { 0x0F, 0xB6, 0x45, 0xEB, 0xA8, 0x01, 0x74, 0x07, 0x80, 0x8E };
        static constexpr uint8_t kSigRawMouseResume[5]   = { 0xB9, 0x00, 0x04, 0x00, 0x00 };

        const ru::hooks::VerifyTargetSpec kTapVerify[] = {
            {kAddrRawKbWndProcStart,     0u, kAddrRawKbWndProcEnd,    nullptr,            0u,                        "Win32RawKeyboard::wndProc"},
            {kAddrRawMouseWndProcStart,  0u, kAddrRawMouseWndProcEnd, nullptr,            0u,                        "Win32RawMouse::wndProc"},
            {kAddrRawMouseButtonsResume, 0u, 0u,                      kSigRawMouseResume, sizeof(kSigRawMouseResume), "Win32RawMouse::wndProc resume"},
        };
        if (ru::hooks::VerifyTargetTable(kTapVerify, std::size(kTapVerify))) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            const ru::hooks::MidHookSpec kTapHooks[] = {
                {&g_rawKbKeyUpPauseMidHook, kAddrRawKbKeyUpPauseSite, 0u, 0u, kSigRawKbKeyUpPause, sizeof(kSigRawKbKeyUpPause), &OnRawKbKeyUpPauseMid, "Win32RawKeyboard::wndProc Pause key-up"},
                {&g_rawKbKeyUpMidHook,      kAddrRawKbKeyUpSite,      0u, 0u, kSigRawKbKeyUp,      sizeof(kSigRawKbKeyUp),      &OnRawKbKeyUpMid,      "Win32RawKeyboard::wndProc DIK key-up"},
                {&g_rawMouseButtonsMidHook, kAddrRawMouseButtonsSite, 0u, 0u, kSigRawMouseButtons, sizeof(kSigRawMouseButtons), &OnRawMouseButtonsMid, "Win32RawMouse::wndProc button-up"},
            };
            if (tx.AddMidTable(kTapHooks, std::size(kTapHooks))) {
                tx.Commit();
                ru::log::Debug("RawInputFix: Installed raw keyboard/mouse fast-tap preservation hooks.");
            } else {
                ru::log::Warn("RawInputFix: Failed to install raw keyboard/mouse fast-tap preservation hooks.");
            }
        } else {
            ru::log::Warn("RawInputFix: .pdata or signature mismatch for raw keyboard/mouse tap hooks; skipping.");
        }
    }

    // Independent single-site inline hooks: XInputPad::isConnected, XInputPad::read, isXInputDeviceViaWmi.
    {
        static constexpr uint8_t kSigXInputPadIsConnected[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x20, 0x33, 0xFF, 0x48, 0x8B, 0xD9, 0x39,
        };
        static constexpr uint8_t kSigXInputPadRead[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
            0xEC, 0x60, 0x0F, 0x29, 0x7C, 0x24, 0x40, 0x48,
        };
        static constexpr uint8_t kSigIsXInputDeviceViaWmi[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57,
            0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        };
        const ru::hooks::InlineHookSpec kSingleHooks[] = {
            {&g_xinputPadIsConnectedHook, kAddrXInputPadIsConnected, kAddrXInputPadIsConnectedEnd, kSigXInputPadIsConnected, sizeof(kSigXInputPadIsConnected), reinterpret_cast<void*>(&Hooked_XInputPadIsConnected), "XInputPad::isConnected"},
            {&g_xinputPadReadHook,        kAddrXInputPadRead,        kAddrXInputPadReadEnd,        kSigXInputPadRead,        sizeof(kSigXInputPadRead),        reinterpret_cast<void*>(&Hooked_XInputPadRead),        "XInputPad::read"},
            {&g_isXInputDeviceViaWmiHook, kAddrIsXInputDeviceViaWmi, kAddrIsXInputDeviceViaWmiEnd, kSigIsXInputDeviceViaWmi, sizeof(kSigIsXInputDeviceViaWmi), reinterpret_cast<void*>(&Hooked_IsXInputDeviceViaWmi), "isXInputDeviceViaWmi"},
        };
        for (const auto& s : kSingleHooks) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            if (tx.AddInlineVerified(*s.slot, s.target, s.expectedEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)) {
                tx.Commit();
                ru::log::Debug("RawInputFix: Hooked %s at 0x%llX.", s.label, static_cast<unsigned long long>(s.target));
            } else {
                ru::log::Warn("RawInputFix: Failed to hook %s at 0x%llX.", s.label, static_cast<unsigned long long>(s.target));
            }
        }
    }

    // Bypass legacy XGamepad.dll / ControllerManager.dll XboxGIP backend via IAT slots.
    {
        HMODULE hXGamepad = GetModuleHandleW(L"XGamepad.dll");
        uintptr_t pInit = 0, pTerm = 0, pGet = 0, pRel = 0;
        if (hXGamepad != nullptr &&
            ru::seh::SafeReadPtr(kIatXGamepadInitialize, pInit) && ru::mem::IsPointerInsideModule(hXGamepad, pInit) &&
            ru::seh::SafeReadPtr(kIatXGamepadTerminate, pTerm) && ru::mem::IsPointerInsideModule(hXGamepad, pTerm) &&
            ru::seh::SafeReadPtr(kIatXGamepadGetList, pGet) && ru::mem::IsPointerInsideModule(hXGamepad, pGet) &&
            ru::seh::SafeReadPtr(kIatXGamepadRelease, pRel) && ru::mem::IsPointerInsideModule(hXGamepad, pRel)) {
            g_origXGamepadRelease.store(reinterpret_cast<FnXGamepadRelease>(pRel), std::memory_order_release);
            void* origRel = nullptr;
            const ru::hooks::VtablePatchSpec kIatPatches[] = {
                {kIatXGamepadInitialize, 0u, reinterpret_cast<void*>(&Hooked_InitializeXGamepad), nullptr,  "XGamepad::InitializeXGamepad"},
                {kIatXGamepadTerminate,  0u, reinterpret_cast<void*>(&Hooked_TerminateXGamepad),  nullptr,  "XGamepad::TerminateXGamepad"},
                {kIatXGamepadGetList,    0u, reinterpret_cast<void*>(&Hooked_GetGamepads),        nullptr,  "XGamepad::GetGamepads"},
                {kIatXGamepadRelease,    0u, reinterpret_cast<void*>(&Hooked_ReleaseGamepads),    &origRel, "XGamepad::ReleaseGamepads"},
            };
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            if (tx.AddVtablePatchTable(kIatPatches, std::size(kIatPatches))) {
                tx.Commit();
                if (origRel != nullptr) {
                    g_origXGamepadRelease.store(reinterpret_cast<FnXGamepadRelease>(origRel), std::memory_order_release);
                }
                ru::log::Debug("RawInputFix: Bypassed legacy XGamepad/ControllerManager XboxGIP backend (4/4 IAT hooks armed).");
            } else {
                tx.Rollback();
                g_origXGamepadRelease.store(nullptr, std::memory_order_release);
                ru::log::Warn("RawInputFix: Failed to bypass XGamepad.dll IAT slots; rolled back.");
            }
        }
    }

    // Overlap XInputGetCapabilities + DirectInput8Create/EnumDevices with GameRenderer::init
    // while keeping Win32RawKeyboard/Win32RawMouse WndProc subclassing synchronous on Thread 1.
    // Results are joined and committed at the top of InputManager::createDevices (0x14028B220).
    {
        static constexpr uint8_t kSigW32IdmXInputProbe[10]    = { 0x4C, 0x8D, 0x46, 0x20, 0x41, 0x8B, 0xD4, 0x41, 0x8B, 0xCD };
        static constexpr uint8_t kSigW32IdmXInputSkip[8]      = { 0x48, 0x8B, 0x4D, 0x18, 0x48, 0x3B, 0x4D, 0x20 };
        static constexpr uint8_t kSigW32IdmDirectInput[9]     = { 0x4C, 0x89, 0x74, 0x24, 0x20, 0x4C, 0x8D, 0x4D, 0x08 };
        static constexpr uint8_t kSigW32IdmDirectInputSkip[12] = { 0x48, 0x8B, 0x05, 0x51, 0x33, 0x70, 0x01, 0x48, 0x85, 0xC0, 0x75, 0x1A };
        static constexpr uint8_t kSigInputMgrCreateDevices[18] = {
            0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30,
            0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
        };
        const ru::hooks::VerifyTargetSpec kAsyncVerify[] = {
            {kAddrW32IdmCtorBegin,        0u, kAddrW32IdmCtorEnd,           nullptr,                  0u,                               "Win32InputDeviceManager::ctor"},
            {kAddrW32IdmEnumDiCallback,   0u, kAddrW32IdmEnumDiCallbackEnd, nullptr,                  0u,                               "Win32InputDeviceManager::enumDirectInputDevicesCallback"},
            {kAddrW32IdmXInputProbeSkip,  0u, 0u,                           kSigW32IdmXInputSkip,     sizeof(kSigW32IdmXInputSkip),     "W32Idm::xinputSkip"},
            {kAddrW32IdmDirectInputSkip,  0u, 0u,                           kSigW32IdmDirectInputSkip, sizeof(kSigW32IdmDirectInputSkip), "W32Idm::diSkip"},
        };
        if (ru::hooks::VerifyTargetTable(kAsyncVerify, std::size(kAsyncVerify))) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            const ru::hooks::MidHookSpec kAsyncMidHooks[] = {
                {&g_w32IdmXInputProbeMidHook, kAddrW32IdmXInputProbeMid, 0u, 0u, kSigW32IdmXInputProbe, sizeof(kSigW32IdmXInputProbe), &OnW32IdmXInputProbeMid, "W32Idm::xinputProbeAsync"},
                {&g_w32IdmDirectInputMidHook, kAddrW32IdmDirectInputMid, 0u, 0u, kSigW32IdmDirectInput, sizeof(kSigW32IdmDirectInput), &OnW32IdmDirectInputMid, "W32Idm::directInputAsync"},
            };
            const bool ok =
                tx.AddMidTable(kAsyncMidHooks, std::size(kAsyncMidHooks)) &&
                tx.AddInlineVerified(
                    g_inputMgrCreateDevicesHook, kAddrInputMgrCreateDevices, kAddrInputMgrCreateDevicesEnd,
                    kSigInputMgrCreateDevices, sizeof(kSigInputMgrCreateDevices),
                    reinterpret_cast<void*>(&Hooked_InputManagerCreateDevices), "InputManager::createDevices", true);
            if (ok) {
                tx.Commit();
                ru::log::Debug("RawInputFix: Armed split-phase async XInput/DirectInput enumeration (join at InputManager::createDevices).");
            } else {
                ru::log::Warn("RawInputFix: Failed to arm split-phase async input enumeration; rolled back.");
            }
        } else {
            ru::log::Warn("RawInputFix: .pdata or skip-target mismatch for async input enumeration; skipping.");
        }
    }
}

void SetKeyboardFilterCallback(KeyboardFilterCallback callback) noexcept {
    g_keyboardFilterCallback.store(callback, std::memory_order_release);
    if (callback == nullptr) {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
    }
}

bool GetRawKeyboardState(uint8_t outKeys[256]) noexcept {
    if (!outKeys) {
        return false;
    }
    if (!g_hasRawKeyboardState.load(std::memory_order_acquire)) {
        std::memset(outKeys, 0, 256u);
        return false;
    }
    ru::SrwSharedLock lock(g_kbStateLock);
    std::memcpy(outKeys, g_rawKeyboardKeys, 256u);
    return true;
}

RawMouseState ConsumeRawMouseState() noexcept {
    RawMouseState state{};
    state.deltaX         = g_mouseDeltaX.exchange(0, std::memory_order_acq_rel);
    state.deltaY         = g_mouseDeltaY.exchange(0, std::memory_order_acq_rel);
    state.wheelDelta     = g_mouseWheelDelta.exchange(0, std::memory_order_acq_rel);
    state.buttons        = g_mouseButtons.load(std::memory_order_acquire);
    state.buttonsPressed = g_mouseButtonsPressed.exchange(0u, std::memory_order_acq_rel);
    state.hasRawInput    = g_sawRawMouseInput.load(std::memory_order_acquire);
    return state;
}

void SetMouseInputSuppressed(bool suppressed) noexcept {
    const bool prev = g_mouseInputSuppressed.exchange(suppressed, std::memory_order_acq_rel);
    // Reset accumulated deltas on mode edge so no stale movement leaps on entry or exit.
    if (prev != suppressed) {
        g_mouseDeltaX.store(0, std::memory_order_relaxed);
        g_mouseDeltaY.store(0, std::memory_order_relaxed);
        g_mouseWheelDelta.store(0, std::memory_order_relaxed);
        g_mouseButtonsPressed.store(0u, std::memory_order_release);
        if (suppressed) {
            g_mouseButtons.store(0u, std::memory_order_release);
        }
        g_pendingMouseCaptureSync.store(true, std::memory_order_release);
    }
    if (const auto hwnd = static_cast<HWND>(ru::state::GetGameWindowHwnd())) {
        if (suppressed && !g_sawRawMouseInput.load(std::memory_order_acquire)) {
            g_pendingRegisterRawMouse.store(true, std::memory_order_release);
        }
        if (prev != suppressed || (suppressed && !g_sawRawMouseInput.load(std::memory_order_acquire))) {
            PostMessageW(hwnd, WM_NULL, 0, 0);
        }
    }
}

} // namespace ru::input
