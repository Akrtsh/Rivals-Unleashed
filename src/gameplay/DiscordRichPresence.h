// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs native Rich Presence status-capture hooks and starts the background Discord IPC client
// if `enabled` is true. Hooks always remain installed so Discord Rich Presence can be toggled
// live via config change without restarting the game.
void InstallDiscordRichPresence(bool enabled, const char* clientIdOverride = nullptr) noexcept;

} // namespace ru::gameplay
