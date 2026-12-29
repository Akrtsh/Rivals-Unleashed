// SPDX-License-Identifier: MIT
#pragma once

namespace ru {
struct Config;
}

namespace ru::gameplay {

void InstallGameplayPreBlueprintSubsystems() noexcept;
void InstallGameplayPostBlueprintSubsystems(const Config& cfg) noexcept;
void InstallGameplayBackgroundWorkers(const Config& cfg) noexcept;

} // namespace ru::gameplay
