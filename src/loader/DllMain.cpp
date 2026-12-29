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

#include "audio/AudioLayer.h"
#include "display/passes/RenderLayer.h"
#include "display/window/WindowLayer.h"
#include "frostbite/Bootstrap.h"
#include "frostbite/FrostbiteLayer.h"
#include "gameplay/GameplayLayer.h"
#include "input/InputLayer.h"
#include "interpolation/InterpolationLayer.h"
#include "photomode/PhotoModeLayer.h"
#include "ui/UiLayer.h"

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

struct LayerInitStep {
    InitPhase phase;
    void (*init)(const Config&);
};

constexpr LayerInitStep kInitSteps[] = {
    // Phase 0: Diagnostics
    { InitPhase::Diagnostics,       [](const Config&) { diag::InstallHangDebugger(); } },
    // Phase 1: Engine core and Frostbite systems
    { InitPhase::Engine,            [](const Config&) { frostbite::InstallFrostbiteEngineSubsystems(); } },
    // Phase 2: Audio, UI blueprint hooks, and gameplay systems (BlueprintPatcher precedes its consumers)
    { InitPhase::GameplayAndAudio,  [](const Config&) { audio::InstallAudioCoreSubsystems(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { ui::InstallUiPreBlueprintSubsystems(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { gameplay::InstallGameplayPreBlueprintSubsystems(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { frostbite::InstallFrostbiteBlueprintSubsystem(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { audio::InstallAudioDataSubsystem(); } },
    { InitPhase::GameplayAndAudio,  [](const Config&) { ui::InstallUiMenuSubsystems(); } },
    { InitPhase::GameplayAndAudio,  [](const Config& cfg) { gameplay::InstallGameplayPostBlueprintSubsystems(cfg); } },
    // Phase 3: Frame interpolation and dependent engine-audio timing
    { InitPhase::Interpolation,     [](const Config&) { interp::InstallInterpolationSubsystems(); } },
    { InitPhase::Interpolation,     [](const Config&) { audio::InstallAudioInterpolationSubsystem(); } },
    // Phase 4: RHI and WorldRenderer pass pipeline
    { InitPhase::RenderPipeline,    [](const Config&) { display::InstallRenderPipelineSubsystems(); } },
    // Phase 5: Windowing, low-latency pacing, and input
    { InitPhase::WindowAndLatency,  [](const Config&) { display::InstallWindowAndLatencySubsystems(); } },
    { InitPhase::WindowAndLatency,  [](const Config&) { input::InstallInputSubsystems(); } },
    // Phase 6: Photo Mode composition layers
    { InitPhase::OverlaysAndUi,     [](const Config&) { photomode::InstallPhotoModeSubsystems(); } },
    // Phase 7: Thread-spawning subsystems (hang watchdog, Discord IPC, WinRT/WGI) run last
    // so hook installation completes before extra background threads start.
    { InitPhase::BackgroundWorkers, [](const Config&) { diag::StartHangDebuggerWatchdog(); } },
    { InitPhase::BackgroundWorkers, [](const Config& cfg) { gameplay::InstallGameplayBackgroundWorkers(cfg); } },
    { InitPhase::BackgroundWorkers, [](const Config& cfg) { input::InstallInputBackgroundWorkers(cfg); } },
};

constexpr bool AreStepsOrderedByPhase() noexcept {
    for (size_t i = 1; i < std::size(kInitSteps); ++i) {
        if (static_cast<uint8_t>(kInitSteps[i].phase) < static_cast<uint8_t>(kInitSteps[i - 1].phase)) {
            return false;
        }
    }
    return true;
}
static_assert(AreStepsOrderedByPhase(), "kInitSteps entries must be ordered by InitPhase.");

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
    for (const LayerInitStep& step : kInitSteps) {
        if (step.init != nullptr) {
            step.init(cfg);
        }
    }
    ru::events::DispatchSubsystemPostInit();

    log::Info("Rivals-Unleashed: all subsystems initialized.");
    log::Flush();
}

void OnProcessAttach(HINSTANCE hinstDLL) {
    DisableThreadLibraryCalls(hinstDLL);

    // Quick check before creating mutex/log: ignore helper processes like ActivationUI.exe.
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Single-instance per-process guard (prevents double-hooking if both dinput8.dll and .asi exist).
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

    // Apply Per-Monitor DPI Awareness V2 immediately before any game window is created.
    display::ApplyEarlyWindowDpiFix();

    // Arm Loader-Lock-safe deferred initialization (never suspends threads or installs hooks inside DllMain).
    frostbite::InstallEarlyExecutionContextHook(&InitializeAllSubsystems);
}

void OnProcessDetach(LPVOID lpvReserved) {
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
