// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Randomizes the starting world time of day once per game boot for Single-Player
// sessions by updating ServerTimeOfDayGlobalTimeEntity while leaving Multiplayer
// sessions on the synced server clock. No hooks are installed when enabled is false.
void InstallTimeOfDayRandomizer(bool enabled);

} // namespace ru::gameplay
