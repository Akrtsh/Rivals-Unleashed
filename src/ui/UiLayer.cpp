// SPDX-License-Identifier: MIT
#include "ui/UiLayer.h"

#include "ui/ScaleformFix.h"
#include "ui/SettingsMenuMod.h"

namespace ru::ui {

void InstallUiPreBlueprintSubsystems() noexcept {
    InstallScaleformFix();
}

void InstallUiMenuSubsystems() noexcept {
    InstallSettingsMenuMod();
}

} // namespace ru::ui
