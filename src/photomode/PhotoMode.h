// SPDX-License-Identifier: MIT
#pragma once

namespace ru::photomode {

// Installs Photo Mode input hooks (XInputGetState IAT 0x1413AB150, InputCache::getLevel 0x14028AB50),
// keyboard/mouse routing callbacks, and camera override callback.
void InstallPhotoMode() noexcept;

// Fast lock-free state query.
bool IsPhotoModeActive() noexcept;

} // namespace ru::photomode
