// SPDX-License-Identifier: MIT
#pragma once

namespace ru::input {

// Installs menu render-rate input routing (Client::update) and framerate-independent
// UI repeat cadence (UIInputManager::updateActions) hooks.
void InstallMenuInputFix() noexcept;

} // namespace ru::input
