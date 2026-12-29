// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeLayer.h"

#include "photomode/PhotoMode.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeEffects.h"
#include "photomode/PhotoModeUi.h"
#include "photomode/PhotoModeWorld.h"

namespace ru::photomode {

void InstallPhotoModeSubsystems() noexcept {
    InstallPhotoModeEffects();
    InstallPhotoModeWorld();
    InstallPhotoModeUi();
    InstallPhotoMode();
    InstallPhotoModeCapture();
}

} // namespace ru::photomode
