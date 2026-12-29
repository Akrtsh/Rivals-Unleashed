// SPDX-License-Identifier: MIT
#include "interpolation/InterpolationLayer.h"

#include "interpolation/CameraInterpolation.h"
#include "interpolation/DriverAndAeroInterpolation.h"
#include "interpolation/HelicopterInterpolation.h"
#include "interpolation/UiAndWorldInterpolation.h"
#include "interpolation/VehicleInterpolation.h"
#include "interpolation/WeaponInterpolation.h"
#include "interpolation/WheelAndFxInterpolation.h"

namespace ru::interp {

void InstallInterpolationSubsystems() noexcept {
    InstallVehicleInterpolation();
    InstallWheelAndFxInterpolation();
    InstallCameraInterpolation();
    InstallDriverAndAeroInterpolation();
    InstallHelicopterInterpolation();
    InstallUiAndWorldInterpolation();
    InstallWeaponInterpolation();
}

} // namespace ru::interp
