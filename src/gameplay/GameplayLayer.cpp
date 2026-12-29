// SPDX-License-Identifier: MIT
#include "gameplay/GameplayLayer.h"

#include "core/Config.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/EmpTargetingFix.h"
#include "gameplay/EventSpawnerFix.h"
#include "gameplay/IntroSkipFix.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/OnlineNetworkFix.h"
#include "gameplay/SaveIntegrityFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "gameplay/TimeOfDayRandomizer.h"
#include "gameplay/VideoSlotFix.h"

namespace ru::gameplay {

void InstallGameplayPreBlueprintSubsystems() noexcept {
    InstallEmpTargetingFix();
    InstallEventSpawnerFix();
}

void InstallGameplayPostBlueprintSubsystems(const Config& cfg) noexcept {
    InstallIntroSkipFix(cfg.skipIntro, true);
    InstallVideoSlotFix();
    InstallOnlineNetworkFix();
    InstallSinglePlayerPauseFix();
    InstallTimeOfDayRandomizer(cfg.randomizeTimeOfDay);
    InstallLoadingFix(true);
    InstallSaveIntegrityFix();
}

void InstallGameplayBackgroundWorkers(const Config& cfg) noexcept {
    InstallDiscordRichPresence(cfg.enableDiscordRichPresence, nullptr);
}

} // namespace ru::gameplay
