// SPDX-License-Identifier: MIT
#include "input/InputLayer.h"

#include "core/Config.h"
#include "input/ImpulseTriggerFix.h"
#include "input/MenuInputFix.h"
#include "input/RawInputFix.h"

namespace ru::input {

void InstallInputSubsystems() noexcept {
    InstallRawInputFix();
    InstallMenuInputFix();
}

void InstallInputBackgroundWorkers(const Config& cfg) noexcept {
    InstallImpulseTriggerFix(cfg.enableImpulseTriggers);
}

} // namespace ru::input
