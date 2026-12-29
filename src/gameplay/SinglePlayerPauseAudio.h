// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>

namespace ru::hooks {
class HookTransaction;
}

namespace ru::gameplay::pause_audio {

// Verifies .pdata bounds and prologue bytes for MixManager and AudioCore pause targets.
bool VerifyTargets() noexcept;

// Adds the SoundGraphVoiceUpdater::update inline hook and drain counter to `tx`.
bool AddHooks(ru::hooks::HookTransaction& tx) noexcept;

// Updates install and simulation-pause state mirrored from SinglePlayerPauseFix.
void SetInstalled(bool installed) noexcept;
void SetPausedByUs(bool paused) noexcept;

// Pauses the global MixManager root (+1) while excluding UI/HUD, UI_FullScreen, and Music (-1).
bool PauseWorldAudio(size_t& outExcludedCount) noexcept;

// Arms the non-'Pau0' drain window and symmetrically restores MixManager ref-counts.
void RestoreWorldAudio() noexcept;

} // namespace ru::gameplay::pause_audio
