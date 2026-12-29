// SPDX-License-Identifier: MIT
#include "gameplay/TimeOfDayRandomizer.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/Time.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/Singletons.h"

#include <windows.h>
#include <intrin.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ru::gameplay {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses, bounds, vtables, and prologues.
constexpr uintptr_t kAddrServerToDCtor             = 0x140AD1170ULL;
constexpr uintptr_t kAddrServerToDCtorEnd          = 0x140AD12B2ULL;
constexpr uintptr_t kAddrServerToDPostQueryUpdate    = 0x140AD9840ULL;
constexpr uintptr_t kAddrServerToDPostQueryEnd     = 0x140AD9911ULL;
constexpr uintptr_t kAddrClientToDCtor             = 0x140773000ULL;
constexpr uintptr_t kAddrClientToDCtorEnd          = 0x140773137ULL;
constexpr uintptr_t kAddrSimpleUpdaterFlushEnd     = 0x14024B4F4ULL;
constexpr uintptr_t kVtableServerToD               = 0x141610580ULL;
constexpr uintptr_t kVtableClientToD               = 0x1415232B0ULL;

constexpr uint8_t kSigServerToDCtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x57,
    0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kSigClientToDCtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x57,
    0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kSigServerToDPostQueryUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigSimpleUpdaterFlush[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};

// fb::ServerTimeOfDayGlobalTimeEntity field offsets.
constexpr size_t kOffToDTimeRangeMax    = 0x5CULL; // float (24.0f)
constexpr size_t kOffToDTime            = 0x64ULL; // float
constexpr size_t kOffToDIsOverriding    = 0x68ULL; // bool/uint8
constexpr size_t kOffToDDefaultTime     = 0x70ULL; // float

// fb::ClientTimeOfDayGlobalTimeEntity field offsets.
constexpr size_t kOffClientToDTime         = 0x58ULL; // float
constexpr size_t kOffClientToDIsOverriding = 0x5CULL; // bool/uint8
constexpr size_t kOffClientToDDefaultTime  = 0x64ULL; // float

// fb::EntityUpdaterBase / SimpleUpdaterBase instance vector offsets.
constexpr size_t kOffUpdaterEntityBegin = 0x18ULL;
constexpr size_t kOffUpdaterEntityEnd   = 0x20ULL;

// Session safety chain offsets (matches SinglePlayerPauseFix).
constexpr uintptr_t kGlobalMainPtr          = ru::frostbite::kGlobalMainPtr;
constexpr size_t    kOffMainServer          = 0x50ULL;
constexpr size_t    kOffServerPeer          = 0x90ULL;
constexpr size_t    kOffServerPeerConnBegin = 0x3A90ULL;
constexpr size_t    kOffServerPeerConnEnd   = 0x3A98ULL;
constexpr size_t    kOffServerPeerConnLock  = 0x3BA8ULL;

constexpr float  kMaxRandomHour      = 23.9999f;
constexpr size_t kMaxUpdaterEntities = 64u;
constexpr size_t kMaxConnSlots       = 64u;

enum class SessionVerdict : uint8_t {
    SinglePlayer = 0,
    Multiplayer  = 1,
    Undecided    = 2,
};

std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_updaterFlushVerified{false};
std::atomic<uint32_t>            g_activeHookCalls{0u};
std::atomic<uintptr_t>           g_pendingEntity{0u};
float                            g_bootRandomHour = 0.0f;

ru::NoDestruct<SafetyHookInline> g_serverToDCtorHook{};
ru::NoDestruct<SafetyHookInline> g_clientToDCtorHook{};
ru::NoDestruct<SafetyHookInline> g_serverToDPostQueryUpdateHook{};

uint64_t SplitMix64(uint64_t& state) noexcept {
    uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

float RollBootRandomHour() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ftBits =
        (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
    const uint64_t qpcBits  = static_cast<uint64_t>(ru::time::NowQpc());
    const uint64_t pidBits  = static_cast<uint64_t>(GetCurrentProcessId());
    const uint64_t tickBits = static_cast<uint64_t>(GetTickCount64());
    const uint64_t tscBits  = static_cast<uint64_t>(__rdtsc());

    uint64_t state = ftBits ^ qpcBits;
    state ^= reinterpret_cast<uintptr_t>(&state);
    state = SplitMix64(state) ^ pidBits ^ tickBits;
    state = SplitMix64(state) ^ tscBits;
    const uint64_t mixed = SplitMix64(state);

    const float hour = static_cast<float>(mixed >> 40) * (24.0f / 16777216.0f);
    return std::clamp(hour, 0.0f, kMaxRandomHour);
}

void FormatHourAsHm(float hour, int& outH, int& outM) noexcept {
    const float clamped = std::clamp(hour, 0.0f, kMaxRandomHour);
    const int totalMinutes = std::clamp(static_cast<int>(clamped * 60.0f), 0, (24 * 60) - 1);
    outH = totalMinutes / 60;
    outM = totalMinutes % 60;
}

bool CountServerPeerConnectionsLockedSeh(
    uintptr_t serverPeerAddr,
    int32_t& outActiveConns,
    bool& outNoRemoteClients) noexcept {
    outActiveConns     = -1;
    outNoRemoteClients = false;
    if (!ru::seh::IsPlausibleUserPtr(serverPeerAddr)) {
        return false;
    }
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(serverPeerAddr + kOffServerPeerConnLock);
    bool locked = false;
    __try {
        EnterCriticalSection(cs);
        locked = true;
        __try {
            const uintptr_t connBegin = *reinterpret_cast<const uintptr_t*>(serverPeerAddr + kOffServerPeerConnBegin);
            const uintptr_t connEnd   = *reinterpret_cast<const uintptr_t*>(serverPeerAddr + kOffServerPeerConnEnd);
            if (connEnd >= connBegin && ((connEnd - connBegin) & 7ULL) == 0ULL) {
                const size_t connSlots = (connEnd - connBegin) / sizeof(uintptr_t);
                if (connSlots == 0u) {
                    outActiveConns     = 0;
                    outNoRemoteClients = true;
                } else if (connSlots <= kMaxConnSlots && ru::seh::IsPlausibleUserPtr(connBegin)) {
                    const auto* conns = reinterpret_cast<const uintptr_t*>(connBegin);
                    int32_t activeConnections = 0;
                    for (size_t i = 0u; i < connSlots; ++i) {
                        if (conns[i] != 0ULL) {
                            ++activeConnections;
                        }
                    }
                    outActiveConns     = activeConnections;
                    outNoRemoteClients = (activeConnections <= 1);
                }
            }
        } __finally {
            if (locked) {
                LeaveCriticalSection(cs);
            }
        }
        return outActiveConns >= 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outActiveConns     = -1;
        outNoRemoteClients = false;
        return false;
    }
}

SessionVerdict EvaluateSessionForToDSeh(int32_t& outAuthState, int32_t& outActiveConns) noexcept {
    outAuthState   = -1;
    outActiveConns = 0;

    uintptr_t serverPeerAddr = 0ULL;
    __try {
        const uintptr_t mainAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMainPtr);
        if (ru::seh::IsPlausibleUserPtr(mainAddr)) {
            const uintptr_t serverAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainServer);
            if (ru::seh::IsPlausibleUserPtr(serverAddr)) {
                serverPeerAddr = *reinterpret_cast<const uintptr_t*>(serverAddr + kOffServerPeer);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SessionVerdict::Multiplayer;
    }

    // During early boot before ServerPeer is created, there are no remote peers.
    if (serverPeerAddr != 0ULL) {
        int32_t activeConns = -1;
        bool noRemoteClients = false;
        if (!CountServerPeerConnectionsLockedSeh(serverPeerAddr, activeConns, noRemoteClients)) {
            return SessionVerdict::Multiplayer;
        }
        outActiveConns = activeConns;
        if (!noRemoteClients) {
            return SessionVerdict::Multiplayer;
        }
    }

    ru::frostbite::AllDriveSessionInfo sessionInfo{};
    __try {
        ru::frostbite::ReadAllDriveSessionInfoUnchecked(
            ru::frostbite::kGlobalOnlineInitFlag,
            ru::frostbite::kGlobalOnlineMgrPtr,
            sessionInfo);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SessionVerdict::Multiplayer;
    }

    if (!sessionInfo.onlineReady) {
        return SessionVerdict::Undecided;
    }
    outAuthState = sessionInfo.authState;
    if (!sessionInfo.smLayoutValid) {
        return SessionVerdict::Multiplayer;
    }

    switch (sessionInfo.authState) {
    case 0:
    case 1:
        if (sessionInfo.allDriveSM == 0ULL || sessionInfo.isSpState || sessionInfo.isIdleState) {
            return SessionVerdict::SinglePlayer;
        }
        return SessionVerdict::Multiplayer;
    case 2:
    case 3:
    case 4:
        return SessionVerdict::Undecided;
    case 5:
        if (sessionInfo.allDriveSM != 0ULL && sessionInfo.isSpState) {
            return SessionVerdict::SinglePlayer;
        }
        if (sessionInfo.allDriveSM == 0ULL || sessionInfo.isIdleState) {
            return SessionVerdict::Undecided;
        }
        return SessionVerdict::Multiplayer;
    default:
        return SessionVerdict::Multiplayer;
    }
}

bool ApplyRandomTimeToEntitySeh(uintptr_t entityAddr, float hour) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(entityAddr) != kVtableServerToD) {
            return false;
        }
        const float timeRangeMax = *reinterpret_cast<const float*>(entityAddr + kOffToDTimeRangeMax);
        if (!std::isfinite(timeRangeMax) || timeRangeMax < 23.9f || timeRangeMax > 24.1f) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(entityAddr + kOffToDIsOverriding) != 0u) {
            return false;
        }
        *reinterpret_cast<float*>(entityAddr + kOffToDTime) = hour;
        *reinterpret_cast<float*>(entityAddr + kOffToDDefaultTime) = hour;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ApplyRandomTimeToClientEntitySeh(uintptr_t entityAddr, float hour) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(entityAddr) != kVtableClientToD) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(entityAddr + kOffClientToDIsOverriding) != 0u) {
            return false;
        }
        const float currentTime = *reinterpret_cast<const float*>(entityAddr + kOffClientToDTime);
        if (!std::isfinite(currentTime)) {
            return false;
        }
        *reinterpret_cast<float*>(entityAddr + kOffClientToDTime) = hour;
        *reinterpret_cast<float*>(entityAddr + kOffClientToDDefaultTime) = hour;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool UpdaterContainsEntitySeh(uintptr_t updaterAddr, uintptr_t entityAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr) || entityAddr == 0ULL) {
        return false;
    }
    __try {
        const uintptr_t beginAddr = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterEntityBegin);
        const uintptr_t endAddr   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterEntityEnd);
        if (endAddr < beginAddr || ((endAddr - beginAddr) & 7ULL) != 0ULL) {
            return false;
        }
        const size_t count = (endAddr - beginAddr) / sizeof(uintptr_t);
        if (count == 0u || count > kMaxUpdaterEntities || !ru::seh::IsPlausibleUserPtr(beginAddr)) {
            return false;
        }
        const auto* items = reinterpret_cast<const uintptr_t*>(beginAddr);
        for (size_t i = 0u; i < count; ++i) {
            if (items[i] == entityAddr) {
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* __fastcall Hooked_ServerToDCtor(void* self, void* creationInfo, void* entityData) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    void* result = self;
    if (*g_serverToDCtorHook) {
        result = g_serverToDCtorHook->call<void*>(self, creationInfo, entityData);
    }

    const auto entityAddr = reinterpret_cast<uintptr_t>(result);
    if (entityAddr == 0ULL) {
        return result;
    }

    int32_t authState = -1;
    int32_t activeConns = 0;
    const SessionVerdict verdict = EvaluateSessionForToDSeh(authState, activeConns);
    if (verdict == SessionVerdict::SinglePlayer) {
        g_pendingEntity.store(0ULL, std::memory_order_release);
        if (ApplyRandomTimeToEntitySeh(entityAddr, g_bootRandomHour)) {
            int hh = 0;
            int mm = 0;
            FormatHourAsHm(g_bootRandomHour, hh, mm);
            log::Info(
                "TimeOfDayRandomizer: applied starting time %02d:%02d (%.2fh) for single-player session (auth=%d, peers=%d).",
                hh, mm, static_cast<double>(g_bootRandomHour), authState, activeConns);
        }
    } else if (verdict == SessionVerdict::Multiplayer) {
        g_pendingEntity.store(0ULL, std::memory_order_release);
        log::Debug(
            "TimeOfDayRandomizer: kept server time for multiplayer session (auth=%d, peers=%d).",
            authState, activeConns);
    } else {
        g_pendingEntity.store(entityAddr, std::memory_order_release);
        log::Debug(
            "TimeOfDayRandomizer: deferred starting time until session state settles (auth=%d, peers=%d).",
            authState, activeConns);
    }
    return result;
}

void* __fastcall Hooked_ClientToDCtor(void* self, void* creationInfo, void* entityData) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    void* result = self;
    if (*g_clientToDCtorHook) {
        result = g_clientToDCtorHook->call<void*>(self, creationInfo, entityData);
    }

    const auto entityAddr = reinterpret_cast<uintptr_t>(result);
    if (entityAddr == 0ULL) {
        return result;
    }

    int32_t authState = -1;
    int32_t activeConns = 0;
    const SessionVerdict verdict = EvaluateSessionForToDSeh(authState, activeConns);
    if (verdict == SessionVerdict::SinglePlayer &&
        ApplyRandomTimeToClientEntitySeh(entityAddr, g_bootRandomHour)) {
        int hh = 0;
        int mm = 0;
        FormatHourAsHm(g_bootRandomHour, hh, mm);
        log::Debug(
            "TimeOfDayRandomizer: synced client starting time %02d:%02d (%.2fh) at construction (auth=%d, peers=%d).",
            hh, mm, static_cast<double>(g_bootRandomHour), authState, activeConns);
    }
    return result;
}

void __fastcall Hooked_ServerToDPostQueryUpdate(void* updater, void* updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    uintptr_t pending = g_pendingEntity.load(std::memory_order_acquire);
    if (pending != 0ULL) {
        // Flush pending +1/-1 updater commands before inspecting entriesBegin..entriesEnd so
        // tick 1 sees newly initialized entities and never observes a deferred-removed pointer.
        if (updater != nullptr && g_updaterFlushVerified.load(std::memory_order_acquire)) {
            using FnSimpleUpdaterFlush = void(__fastcall*)(void* self);
            reinterpret_cast<FnSimpleUpdaterFlush>(ru::frostbite::kAddrSimpleUpdaterFlush)(updater);
        }
        if (UpdaterContainsEntitySeh(reinterpret_cast<uintptr_t>(updater), pending)) {
            int32_t authState = -1;
            int32_t activeConns = 0;
            const SessionVerdict verdict = EvaluateSessionForToDSeh(authState, activeConns);
            if (verdict == SessionVerdict::SinglePlayer) {
                if (g_pendingEntity.compare_exchange_strong(pending, 0ULL, std::memory_order_acq_rel) &&
                    ApplyRandomTimeToEntitySeh(pending, g_bootRandomHour)) {
                    int hh = 0;
                    int mm = 0;
                    FormatHourAsHm(g_bootRandomHour, hh, mm);
                    log::Info(
                        "TimeOfDayRandomizer: applied deferred starting time %02d:%02d (%.2fh) for single-player session (auth=%d, peers=%d).",
                        hh, mm, static_cast<double>(g_bootRandomHour), authState, activeConns);
                }
            } else if (verdict == SessionVerdict::Multiplayer) {
                g_pendingEntity.compare_exchange_strong(pending, 0ULL, std::memory_order_acq_rel);
                log::Debug(
                    "TimeOfDayRandomizer: cleared deferred time for multiplayer session (auth=%d, peers=%d).",
                    authState, activeConns);
            }
        }
    }

    if (*g_serverToDPostQueryUpdateHook) {
        g_serverToDPostQueryUpdateHook->call<void>(updater, updateInfo);
    }
}

} // namespace

void InstallTimeOfDayRandomizer(bool enabled) {
    if (!enabled || !ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    g_bootRandomHour = RollBootRandomHour();
    g_updaterFlushVerified.store(
        ru::hooks::VerifyFunctionPdataAndPrologue(
            ru::frostbite::kAddrSimpleUpdaterFlush,
            kAddrSimpleUpdaterFlushEnd,
            kSigSimpleUpdaterFlush,
            sizeof(kSigSimpleUpdaterFlush),
            "SimpleUpdaterBase::flushCommandBuffer",
            true),
        std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddInlineVerified(
            g_serverToDCtorHook,
            kAddrServerToDCtor,
            kAddrServerToDCtorEnd,
            kSigServerToDCtor,
            sizeof(kSigServerToDCtor),
            reinterpret_cast<void*>(&Hooked_ServerToDCtor),
            "ServerTimeOfDayGlobalTimeEntity::ServerTimeOfDayGlobalTimeEntity",
            true) ||
        !tx.AddInlineVerified(
            g_clientToDCtorHook,
            kAddrClientToDCtor,
            kAddrClientToDCtorEnd,
            kSigClientToDCtor,
            sizeof(kSigClientToDCtor),
            reinterpret_cast<void*>(&Hooked_ClientToDCtor),
            "ClientTimeOfDayGlobalTimeEntity::ClientTimeOfDayGlobalTimeEntity",
            true) ||
        !tx.AddInlineVerified(
            g_serverToDPostQueryUpdateHook,
            kAddrServerToDPostQueryUpdate,
            kAddrServerToDPostQueryEnd,
            kSigServerToDPostQueryUpdate,
            sizeof(kSigServerToDPostQueryUpdate),
            reinterpret_cast<void*>(&Hooked_ServerToDPostQueryUpdate),
            "SimpleUpdater<ServerTimeOfDayGlobalTimeEntity>::postQueryUpdate",
            true)) {
        log::Warn("TimeOfDayRandomizer: failed to install hooks; leaving starting time unchanged.");
        return;
    }
    tx.Commit();

    int hh = 0;
    int mm = 0;
    FormatHourAsHm(g_bootRandomHour, hh, mm);
    log::Info("TimeOfDayRandomizer: armed with boot starting time %02d:%02d (%.2fh).",
              hh, mm, static_cast<double>(g_bootRandomHour));
}

} // namespace ru::gameplay
