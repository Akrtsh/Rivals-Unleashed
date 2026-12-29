// SPDX-License-Identifier: MIT
#pragma once

namespace ru {
struct Config;
}

namespace ru::input {

void InstallInputSubsystems() noexcept;
void InstallInputBackgroundWorkers(const Config& cfg) noexcept;

} // namespace ru::input
