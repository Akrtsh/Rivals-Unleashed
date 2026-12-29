// SPDX-License-Identifier: MIT
#include "core/Version.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HangDebugger.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/ProfilerBridge.h"
#include "core/SehMemory.h"

#include "audio/EaAudioCoreFix.h"
#include "audio/GinsuAudioFix.h"
#include "audio/HeadphoneBinauralFix.h"
#include "audio/SoundDataManagerFix.h"
#include "display/window/AntiLag2.h"
#include "display/world/ArOverlayFix.h"
#include "display/passes/AutoExposureFix.h"
#include "display/passes/DiaphragmDof.h"
#include "display/window/DisplayHub.h"
#include "display/lighting/DynamicEnvmapOpt.h"
#include "display/rhi/Dx11RhiOpt.h"
#include "display/passes/HbaoTemporalFix.h"
#include "display/world/HudScalingFix.h"
#include "display/temporal/JitterController.h"
#include "display/window/LowLatencyCommon.h"
#include "display/passes/MotionBlur.h"
#include "display/temporal/MotionVectors.h"
#include "display/world/OcclusionScaleFix.h"
#include "display/lighting/PlanarReflectionOpt.h"
#include "display/temporal/RenderPipeline.h"
#include "display/temporal/ResampleFix.h"
#include "display/world/SamplerBiasFix.h"
#include "display/lighting/ShadowCascadeCache.h"
#include "display/temporal/SmaaT2xFix.h"
#include "display/temporal/TemporalAa.h"
#include "display/lighting/TiledLightsFix.h"
#include "display/passes/Tonemapper.h"
#include "display/lighting/UnleashedShadows.h"
#include "display/temporal/Upscaler.h"
#include "display/world/VehicleRenderFix.h"
#include "display/world/WorldRenderPatches.h"
#include "display/passes/Gtao.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Bootstrap.h"
#include "frostbite/CasBundleCacheFix.h"
#include "frostbite/DelayEntityFix.h"
#include "frostbite/Lz4FastDecoder.h"
#include "frostbite/EngineLoadingOpt.h"
#include "frostbite/EnginePatches.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/EnlightenFix.h"
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/JobSystemOpt.h"
#include "frostbite/MainStateObserver.h"
#include "frostbite/PathfindingFix.h"
#include "frostbite/RendererParticleFix.h"
#include "frostbite/ShaderSystemFix.h"
#include "frostbite/StreamingPoolFix.h"
#include "frostbite/TerrainVtFix.h"
#include "frostbite/VegetationFix.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/EmpTargetingFix.h"
#include "gameplay/EventSpawnerFix.h"
#include "gameplay/IntroSkipFix.h"
#include "gameplay/OnlineNetworkFix.h"
#include "gameplay/VideoSlotFix.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SaveIntegrityFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "gameplay/TimeOfDayRandomizer.h"
#include "input/ImpulseTriggerFix.h"
#include "input/MenuInputFix.h"
#include "input/RawInputFix.h"
#include "interpolation/CameraInterpolation.h"
#include "interpolation/DriverAndAeroInterpolation.h"
#include "interpolation/HelicopterInterpolation.h"
#include "interpolation/UiAndWorldInterpolation.h"
#include "interpolation/VehicleInterpolation.h"
#include "interpolation/WeaponInterpolation.h"
#include "interpolation/WheelAndFxInterpolation.h"
#include "photomode/PhotoMode.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeEffects.h"
#include "photomode/PhotoModeUi.h"
#include "photomode/PhotoModeWorld.h"
#include "ui/ScaleformFix.h"
#include "ui/SettingsMenuMod.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <windows.h>

#include <cwchar>
#include <filesystem>
#include <iterator>

namespace ru::loader {
namespace {

HANDLE g_singleInstanceMutex = nullptr;
ru::NoDestruct<std::filesystem::path> g_exeDir{};

std::filesystem::path GetModuleDirectory(HMODULE mod) {
    return std::filesystem::path(ru::mem::GetModuleDirectoryW(mod));
}

const char* GetBuildTargetName() {
    return "RivalsUnleashed.asi";
}

enum class InitPhase : uint8_t {
    Diagnostics = 0,
    Engine,
    GameplayAndAudio,
    Interpolation,
    RenderPipeline,
    WindowAndLatency,
    OverlaysAndUi,
    BackgroundWorkers,
};

struct SubsystemDesc {
    InitPhase phase;
    void (*init)(const Config&);
};

constexpr SubsystemDesc kSubsystems[] = {
    // Phase 0: Diagnostics
    { InitPhase::Diagnostics,       [](const Config&) { diag::InstallHangDebugger(); } },
    // Phase 1: Engine core and Frostbite systems
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallMainStateObserver(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallJobSystemOpt(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallPathfindingFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallEngineSettings(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallEngineLoadingOpt(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallEnginePatches(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallDelayEntityFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallTerrainVtFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallVegetationFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallEnlightenFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallCasBundleCacheFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallLz4FastDecoder(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallShaderSystemFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallStreamingPoolFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallRendererParticleFix(); } },
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallHavokPhysicsFix(); } },
    // Phase 2: Audio, UI blueprint hooks, and gameplay systems (BlueprintPatcher precedes its consumers)
    { InitPhase::GameplayAndAudio,  [](const Config&) { audio::InstallEaAudioCoreFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { audio::InstallHeadphoneBinauralFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { ui::InstallScaleformFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallEmpTargetingFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallEventSpawnerFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { frostbite::InstallBlueprintPatcher(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { audio::InstallSoundDataManagerFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { ui::InstallSettingsMenuMod(); } },
    { InitPhase::GameplayAndAudio,  [](const Config& cfg) { gameplay::InstallIntroSkipFix(cfg.skipIntro, true); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallVideoSlotFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallOnlineNetworkFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallSinglePlayerPauseFix(); } },
    { InitPhase::GameplayAndAudio,  [](const Config& cfg) { gameplay::InstallTimeOfDayRandomizer(cfg.randomizeTimeOfDay); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallLoadingFix(true); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallSaveIntegrityFix(); } },
    // Phase 3: Frame interpolation and dependent engine-audio timing
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallVehicleInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallWheelAndFxInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallCameraInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallDriverAndAeroInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallHelicopterInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallUiAndWorldInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallWeaponInterpolation(); } },
    { InitPhase::Interpolation,     [](const Config&) { audio::InstallGinsuAudioFix(); } },
    // Phase 4: RHI and WorldRenderer pass pipeline (TemporalAa precedes Upscaler)
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallDx11RhiOpt(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallWorldRenderPatches(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallArOverlayFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallJitterController(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallMotionVectors(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallMotionBlur(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallRenderPipeline(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallSmaaT2xFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InitTemporalAa(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InitUpscaler(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallTiledLightsFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallPlanarReflectionOpt(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallResampleFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallOcclusionScaleFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallSamplerBiasFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallDiaphragmDof(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallAutoExposureFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallTonemapper(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallUnleashedShadows(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallShadowCascadeCache(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallDynamicEnvmapOpt(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallGtao(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallHbaoTemporalFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallVehicleRenderFix(); } },
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallHudScalingFix(); } },
    // Phase 5: Low-latency hooks precede DisplayHub (which hooks CreateSwapChain), then input
    { InitPhase::WindowAndLatency,  [](const Config&) { display::InstallLowLatencyCommon(); } },
    { InitPhase::WindowAndLatency,  [](const Config&) { display::InstallAntiLag2(); } },
    { InitPhase::WindowAndLatency,  [](const Config&) { display::InstallDisplayHub(); } },
    { InitPhase::WindowAndLatency,  [](const Config&) { input::InstallRawInputFix(); } },
    { InitPhase::WindowAndLatency,  [](const Config&) { input::InstallMenuInputFix(); } },
    // Phase 6: Photo Mode composition layers
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoModeEffects(); } },
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoModeWorld(); } },
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoModeUi(); } },
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoMode(); } },
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoModeCapture(); } },
    // Phase 7: Thread-spawning subsystems (hang watchdog, Discord IPC, WinRT/WGI) run last
    // so hook installation completes before extra background threads start.
    { InitPhase::BackgroundWorkers, [](const Config&) { diag::StartHangDebuggerWatchdog(); } },
    { InitPhase::BackgroundWorkers, [](const Config& cfg) { gameplay::InstallDiscordRichPresence(cfg.enableDiscordRichPresence, nullptr); } },
    { InitPhase::BackgroundWorkers, [](const Config& cfg) { input::InstallImpulseTriggerFix(cfg.enableImpulseTriggers); } },
};

constexpr bool AreSubsystemsOrderedByPhase() noexcept {
    for (size_t i = 1; i < std::size(kSubsystems); ++i) {
        if (static_cast<uint8_t>(kSubsystems[i].phase) < static_cast<uint8_t>(kSubsystems[i - 1].phase)) {
            return false;
        }
    }
    return true;
}
static_assert(AreSubsystemsOrderedByPhase(), "kSubsystems entries must be ordered by InitPhase.");

void InitializeAllSubsystems() {
    // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
    // any concurrent subsystem installs hooks (mitigates /Zc:threadSafeInit- static init).
    (void)safetyhook::Allocator::global();

    const Config& cfg = Config::Get();
    log::Info(
        "Initializing Rivals-Unleashed (%s): MaxFps=%d, VSync=%d, AntiLag2=%d, Reflex=%d, MasterVol=%d, Speakers=%d, WinMode=%d, FlipModel=%d, AA=%d, ResScale=%d, AO=%d, Tonemapper=%d, Lighting=%d, Reflections=%d, ImpulseTriggers=%d, MuteKbRumble=%d, Deadzone=%d%%, SkipPopups=%d, SkipIntro=%d, SPPause=%d, RandToD=%d, DiscordRP=%d, PhotoMode=%d, PhotoKey=0x%02X, PhotoRes=%d, PhotoCrop=%d, PhotoSens=%.2f, LogLevel=%s, Watchdog=%d",
        GetBuildTargetName(),
        cfg.maxFps,
        cfg.vsync ? 1 : 0,
        cfg.antiLag2 ? 1 : 0,
        static_cast<int>(cfg.nvidiaReflex),
        cfg.masterVolume,
        static_cast<int>(cfg.speakers),
        static_cast<int>(cfg.windowMode),
        cfg.useFlipModel ? 1 : 0,
        static_cast<int>(cfg.antiAliasing),
        cfg.resolutionScale,
        static_cast<int>(cfg.ambientOcclusion),
        static_cast<int>(cfg.tonemapper),
        static_cast<int>(cfg.lightingQuality),
        static_cast<int>(cfg.reflectionQuality),
        cfg.enableImpulseTriggers ? 1 : 0,
        cfg.muteControllerRumbleOnKeyboard ? 1 : 0,
        cfg.stickDeadzone,
        cfg.skipServerShutdownPopups ? 1 : 0,
        cfg.skipIntro ? 1 : 0,
        cfg.singlePlayerPause ? 1 : 0,
        cfg.randomizeTimeOfDay ? 1 : 0,
        cfg.enableDiscordRichPresence ? 1 : 0,
        cfg.enablePhotoMode ? 1 : 0,
        cfg.photoModeKeyboardKey,
        cfg.photoModeCaptureScale,
        cfg.photoModeCropToGuide ? 1 : 0,
        static_cast<double>(cfg.photoModeMouseSensitivity),
        log::FormatLogLevel(cfg.logLevel),
        cfg.hangWatchdog ? 1 : 0);

    ru::AttachProfilerIfLoaded(g_exeDir->c_str());
    ru::events::DispatchSubsystemPreInit();
    for (size_t i = 0; i < std::size(kSubsystems); ++i) {
        if (kSubsystems[i].init != nullptr) {
            kSubsystems[i].init(cfg);
        }
    }
    ru::events::DispatchSubsystemPostInit();

    log::Info("Rivals-Unleashed: all subsystems initialized.");
    log::Flush();
}

void OnProcessAttach(HINSTANCE hinstDLL) {
    DisableThreadLibraryCalls(hinstDLL);

    // Quick check before creating mutex/log: ignore helper processes like ActivationUI.exe
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Single-instance per-process guard (prevents double-hooking if both dinput8.dll and .asi exist)
    wchar_t mutexName[96]{};
    std::swprintf(mutexName, std::size(mutexName), L"Local\\RivalsUnleashed_Loaded_%lu", GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, mutexName);
    if (!hMutex) {
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return;
    }
    g_singleInstanceMutex = hMutex;

    // Pin our module immediately in process attach so external FreeLibrary calls
    // cannot unmap early IAT detours, the unpack watchdog thread, or cloned strings.
    HMODULE pinnedMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&OnProcessAttach),
            &pinnedMod)) {
        CloseHandle(hMutex);
        g_singleInstanceMutex = nullptr;
        return;
    }

    const std::filesystem::path exeDir = GetModuleDirectory(nullptr);
    const std::filesystem::path dllDir = GetModuleDirectory(hinstDLL);
    *g_exeDir = exeDir;

    const std::filesystem::path defaultDir = !dllDir.empty() ? dllDir : exeDir;
    if (!defaultDir.empty()) {
        const std::filesystem::path iniPath = defaultDir / L"RivalsUnleashed.ini";
        Config::SetIniPath(iniPath);
        (void)Config::Load(iniPath);
    }

    const Config& cfg = Config::Get();
    log::Init(defaultDir / L"RivalsUnleashed.log", cfg.logLevel);
    log::Info("Rivals-Unleashed v" RU_VERSION_STRING " loaded via %s (PID=%lu).", GetBuildTargetName(), GetCurrentProcessId());
    Config::FlushLoadDiagnostics();

    ru::events::RegisterOnCleanExit([]() {
        ru::seh::DumpFaultSummary();
        log::Info("Rivals-Unleashed: shutting down; flushing log.");
        log::Flush();
    });

    // Apply Per-Monitor DPI Awareness V2 immediately before any game window is created
    display::ApplyEarlyDpiFix();

    // Arm Loader-Lock-safe deferred initialization (never suspends threads or installs hooks inside DllMain)
    frostbite::InstallEarlyExecutionContextHook(&InitializeAllSubsystems);
}

void OnProcessDetach(LPVOID lpvReserved) {
    // Module is pinned via GET_MODULE_HANDLE_EX_FLAG_PIN for the lifetime of the process,
    // so dynamic FreeLibrary unload cannot occur. Clean-exit diagnostics run from the
    // WM_NCDESTROY callback before process termination. On exit (lpvReserved != nullptr),
    // return immediately without touching locks or threads.
    if (lpvReserved != nullptr) {
        return;
    }

    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

} // namespace

} // namespace ru::loader

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        ru::loader::OnProcessAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        ru::loader::OnProcessDetach(lpvReserved);
    }
    return TRUE;
}
