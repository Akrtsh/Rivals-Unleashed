// SPDX-License-Identifier: MIT
#include "frostbite/FrostbiteLayer.h"

#include "frostbite/BlueprintPatcher.h"
#include "frostbite/CasBundleCacheFix.h"
#include "frostbite/DelayEntityFix.h"
#include "frostbite/EngineLoadingOpt.h"
#include "frostbite/EnginePatches.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/EnlightenFix.h"
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/JobSystemOpt.h"
#include "frostbite/Lz4FastDecoder.h"
#include "frostbite/MainStateObserver.h"
#include "frostbite/PathfindingFix.h"
#include "frostbite/RendererParticleFix.h"
#include "frostbite/ShaderSystemFix.h"
#include "frostbite/StreamingPoolFix.h"
#include "frostbite/TerrainVtFix.h"
#include "frostbite/VegetationFix.h"

namespace ru::frostbite {

void InstallFrostbiteEngineSubsystems() noexcept {
    InstallMainStateObserver();
    InstallJobSystemOpt();
    InstallPathfindingFix();
    InstallEngineSettings();
    InstallEngineLoadingOpt();
    InstallEnginePatches();
    InstallDelayEntityFix();
    InstallTerrainVtFix();
    InstallVegetationFix();
    InstallEnlightenFix();
    InstallCasBundleCacheFix();
    InstallLz4FastDecoder();
    InstallShaderSystemFix();
    InstallStreamingPoolFix();
    InstallRendererParticleFix();
    InstallHavokPhysicsFix();
}

void InstallFrostbiteBlueprintSubsystem() noexcept {
    InstallBlueprintPatcher();
}

} // namespace ru::frostbite
