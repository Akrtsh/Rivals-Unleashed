// SPDX-License-Identifier: MIT
#include "display/passes/RenderLayer.h"

#include "display/lighting/DynamicEnvmapOpt.h"
#include "display/lighting/PlanarReflectionOpt.h"
#include "display/lighting/ShadowCascadeCache.h"
#include "display/lighting/TiledLightsFix.h"
#include "display/lighting/UnleashedShadows.h"
#include "display/passes/AutoExposureFix.h"
#include "display/passes/DiaphragmDof.h"
#include "display/passes/Gtao.h"
#include "display/passes/HbaoTemporalFix.h"
#include "display/passes/MotionBlur.h"
#include "display/passes/Tonemapper.h"
#include "display/rhi/Dx11RhiOpt.h"
#include "display/temporal/JitterController.h"
#include "display/temporal/MotionVectors.h"
#include "display/temporal/RenderPipeline.h"
#include "display/temporal/ResampleFix.h"
#include "display/temporal/SmaaT2xFix.h"
#include "display/temporal/TemporalAa.h"
#include "display/temporal/Upscaler.h"
#include "display/world/ArOverlayFix.h"
#include "display/world/HudScalingFix.h"
#include "display/world/OcclusionScaleFix.h"
#include "display/world/SamplerBiasFix.h"
#include "display/world/VehicleRenderFix.h"
#include "display/world/WorldRenderPatches.h"

namespace ru::display {

void InstallRenderPipelineSubsystems() noexcept {
    InstallDx11RhiOpt();
    InstallWorldRenderPatches();
    InstallArOverlayFix();
    InstallJitterController();
    InstallMotionVectors();
    InstallMotionBlur();
    InstallRenderPipeline();
    InstallSmaaT2xFix();
    // TemporalAa must initialize before Upscaler registers its delegate.
    InitTemporalAa();
    InitUpscaler();
    InstallTiledLightsFix();
    InstallPlanarReflectionOpt();
    InstallResampleFix();
    InstallOcclusionScaleFix();
    InstallSamplerBiasFix();
    InstallDiaphragmDof();
    InstallAutoExposureFix();
    InstallTonemapper();
    InstallUnleashedShadows();
    InstallShadowCascadeCache();
    InstallDynamicEnvmapOpt();
    InstallGtao();
    InstallHbaoTemporalFix();
    InstallVehicleRenderFix();
    InstallHudScalingFix();
}

} // namespace ru::display
