// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs startup boot/intro movie skip and AttractScreen bypass hooks:
// - skipIntro: automatically skips the FrontEnd boot bumper and opening intro movies
//   while preserving the title screen background loop and gameplay cutscenes.
// - skippableWithAnyKey: allows skipping active boot/intro movies with rising-edge
//   keyboard, mouse, or controller input.
void InstallIntroSkipFix(bool skipIntro, bool skippableWithAnyKey);

} // namespace ru::gameplay
