// SPDX-License-Identifier: MIT
#pragma once

#include "frostbite/EngineLoadingOpt.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::frostbite::loading_detail {

extern std::atomic<bool>                    g_engineLoadingOptEnabled;
extern std::atomic<uint32_t>                g_activeHookCalls;
extern std::atomic<SyncUiDeltaTimeCallback> g_syncUiDeltaCallback;

bool InstallDecoupledLoadingHooks() noexcept;
bool InstallSyncPollSleepHook(size_t& outValidSites, size_t& outTotalSites) noexcept;
bool InstallCasCatSortHook() noexcept;

} // namespace ru::frostbite::loading_detail
