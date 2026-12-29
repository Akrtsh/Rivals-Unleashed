// SPDX-License-Identifier: MIT
#include "frostbite/Bootstrap.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/Singletons.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/UnpackBarrier.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ru::frostbite {
namespace {

// Verified ExecutionContext::ctor entry in NFS14.exe v1.4.0.0 x64.
constexpr uintptr_t kExecutionContextBegin   = 0x1401685F0ULL;
constexpr uintptr_t kExecutionContextEnd     = 0x140168756ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;
constexpr uint8_t kSigExecutionContextMid[14] = {
    0x48, 0x89, 0x74, 0x24, 0x68, // mov qword ptr [rsp + 0x68], rsi
    0x4D, 0x8B, 0xF0,             // mov r14, r8
    0x48, 0x63, 0xF2,             // movsxd rsi, edx
    0x48, 0x8B, 0xE9,             // mov rbp, rcx
};

constexpr uint32_t kSafeVtPatchSlotCount                    = 736u;       // stock 368
constexpr uint32_t kTargetAudioDataMgrMaxReadIssueCount     = 16u;       // stock 1
constexpr uint32_t kTargetAudioDataMgrMaxReadActiveCount    = 32u;       // stock 2

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

ru::NoDestruct<SafetyHookMid>    g_executionContextHook{};
std::atomic<uint32_t>            g_activeEngineSettingsCalls{0};

ru::NoDestruct<std::vector<std::string>> g_persistedArgStrings{};
ru::NoDestruct<std::vector<char*>> g_persistedArgv{};
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgStrings)>);
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgv)>);

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

constexpr std::string_view kManagedCliFlags[] = {
    "-gametime.maxvariablefps",
    "-gametime.maxinactivevariablefps",
    "-gametime.doublenotickwait",
    "-client.visualframeinterpolation",
    "-disable-client-correction",
    "-gamerender.resolutionscale",
    "-render.resolutionscale",
    "-worldrender.postprocessantialiasingmode",
    "-renderdevice.vsyncenable",
    "-dxdisplay.vsyncenable",
    "-client.vsyncenable",
    "-gamerender.forcevsyncenable",
    "-window.posx",
    "-window.posy",
    "-window.width",
    "-window.height",
    "-window.bordersenable",
    "-window.autosize",
    "-window.fullscreenautosize",
    "-renderdevice.fullscreenmodeenable",
    "-renderdevice.fullscreen",
    "-dxdisplay.fullscreenmodeenable",
    "-dxdisplay.fullscreen",
    "-gamerender.fullscreen",
    "-ant.interpolateposes",
    "-ant.forceposeupdate",
    "-visualterrain.textureskipmipspeed",
    "-visualterrain.textureatlassamplecountxfactor",
    "-visualterrain.textureatlassamplecountyfactor",
    "-visualterrain.texturerenderjobcount",
    "-visualterrain.texturerenderjobslaunchedperframecountmax",
    "-visualterrain.textureclodframecount",
    "-visualterrain.texturestreamabletextureinstancebuffersize",
    "-visualterrain.texturecompressjobcount",
    "-visualterrain.slotreusewaitcount",
    "-visualterrain.patchslotcount",
    "-terrainstreaming.activefreestreamingdataloadjobcount",
    "-terrainstreaming.heightfieldatlassamplecountxfactor",
    "-terrainstreaming.heightfieldatlassamplecountyfactor",
    "-terrainstreaming.maskatlassamplecountxfactor",
    "-terrainstreaming.maskatlassamplecountyfactor",
    "-terrainstreaming.coloratlassamplecountxfactor",
    "-terrainstreaming.coloratlassamplecountyfactor",
};

bool IsManagedCliArg(std::string_view low) noexcept {
    for (std::string_view f : kManagedCliFlags) {
        if (low == f) {
            return true;
        }
    }
    return false;
}

void OnExecutionContextCtor(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    const int argcOld = static_cast<int>(ctx.rdx);
    char** const argvOld = reinterpret_cast<char**>(ctx.r8);

    if (argcOld <= 0 || argcOld > 512 || !argvOld) {
        log::Warn("Bootstrap: ExecutionContext hook saw unexpected argc=%d argv=%p; skipping arg injection", argcOld, argvOld);
        return;
    }

    const Config& cfg = Config::Get();
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argcOld) + 64);
    std::string detectedDataPath;

    // Preserve argv[0] (executable path)
    args.emplace_back(argvOld[0] ? argvOld[0] : "NFS14.exe");

    auto isOptionValueToken = [](const char* tok) noexcept -> bool {
        if (!tok || tok[0] == '\0') {
            return false;
        }
        if (tok[0] != '-') {
            return true;
        }
        return std::isdigit(static_cast<unsigned char>(tok[1])) != 0;
    };

    for (int i = 1; i < argcOld; ++i) {
        if (!argvOld[i]) {
            continue;
        }
        const std::string_view tok(argvOld[i]);
        const std::string low = ToLower(tok);

        // Strip physics-breaking simulation rate overrides that conflict with 30 Hz simulation.
        if (low == "-gametime.maxsimfps" || low == "-gametime.forcesimrate") {
            log::Warn(
                "Bootstrap: removed conflicting launch argument '%.*s' so Frostbite physics remain locked at 30 Hz.",
                static_cast<int>(tok.size()),
                tok.data());
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        if (IsManagedCliArg(low)) {
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Keep all other arguments (e.g. Frosty's `-dataPath ModData/Default`, `-Render.ForceFov`, etc.).
        if (low == "-datapath" && i + 1 < argcOld && argvOld[i + 1] != nullptr) {
            detectedDataPath.assign(argvOld[i + 1]);
        } else if (low.size() > 10 && low.compare(0, 10, "-datapath=") == 0) {
            detectedDataPath.assign(tok.substr(10));
        }
        args.emplace_back(tok);
    }

    const float desiredStartupFps = ResolveDesiredMaxVariableFps(cfg, nullptr, true);
    const int effectiveCliMaxFps  = static_cast<int>(std::lround(desiredStartupFps));
    const uint32_t waitFrames     = ComputeTerrainWaitFrames(cfg, desiredStartupFps);
    SetTerrainVtSlotWaitFrames(waitFrames);

    if (cfg.maxFps == 0) {
        log::Debug("Bootstrap: Framerate MaxFps=0 -> unlimited framerate active.");
    }

    auto pushArg = [&](const char* key, std::string val) {
        args.emplace_back(key);
        args.emplace_back(std::move(val));
    };

    pushArg("-disable-client-correction", "false");
    pushArg("-Client.VisualFrameInterpolation", "1");
    pushArg("-GameTime.MaxVariableFps", std::to_string(effectiveCliMaxFps));
    pushArg("-GameTime.MaxInactiveVariableFps", "30");
    // Prevent GameTime::tick Mode 4 (0x1403B73E6) from sleeping a second time on non-sim frames
    // whenever a 30 Hz simulation tick runs slower than non-sim frames.
    pushArg("-GameTime.DoubleNoTickWait", "0");

    if (cfg.windowMode == WindowMode::Borderless) {
        RECT monRect{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        HMONITOR hPrimary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hPrimary && GetMonitorInfoW(hPrimary, &mi)) {
            monRect = mi.rcMonitor;
        }
        const int monW = monRect.right - monRect.left;
        const int monH = monRect.bottom - monRect.top;
        pushArg("-Window.PosX", std::to_string(monRect.left));
        pushArg("-Window.PosY", std::to_string(monRect.top));
        if (monW > 0 && monH > 0) {
            pushArg("-Window.Width", std::to_string(monW));
            pushArg("-Window.Height", std::to_string(monH));
        }
    }
    const bool isFs = (cfg.windowMode == WindowMode::Fullscreen);
    pushArg("-Window.BordersEnable",             cfg.windowMode == WindowMode::Windowed ? "1" : "0");
    pushArg("-Window.FullscreenAutoSize",        cfg.windowMode == WindowMode::Borderless ? "1" : "0");
    pushArg("-RenderDevice.FullscreenModeEnable", isFs ? "1" : "0");
    pushArg("-RenderDevice.Fullscreen",           isFs ? "1" : "0");
    pushArg("-GameRender.Fullscreen",             isFs ? "1" : "0");

    pushArg("-WorldRender.PostProcessAntialiasingMode",
            std::to_string(std::clamp(static_cast<int>(cfg.antiAliasing), 0, 5)));
    {
        const float effectiveScale = std::clamp(GetEffectiveRenderScale(cfg), 0.33f, 1.50f);
        char scaleBuf[32]{};
        std::snprintf(scaleBuf, sizeof(scaleBuf), "%.4f", static_cast<double>(effectiveScale));
        pushArg("-GameRender.ResolutionScale", scaleBuf);
    }

    // GameRenderer::ctor (0x14029420D) registers DxDisplaySettings under "RenderDevice"
    // (Scripts/Game.cfg:615 sets RenderDevice.VsyncEnable 1; ClientSettings.VsyncEnable +0xC9 is dead).
    pushArg("-RenderDevice.VSyncEnable", cfg.vsync ? "1" : "0");
    if (!cfg.vsync) {
        pushArg("-GameRender.ForceVSyncEnable", "0");
    }

    // Static high-FPS ANT / VisualTerrain / TerrainStreaming defaults:
    struct KvArg { const char* key; const char* val; };
    static constexpr KvArg kStaticOverrides[] = {
        {"-Ant.InterpolatePoses",                                   "0"},
        {"-Ant.ForcePoseUpdate",                                    "1"},
        {"-VisualTerrain.TextureSkipMipSpeed",                      "120"},
        {"-VisualTerrain.TextureAtlasSampleCountXFactor",           "2"},
        {"-VisualTerrain.TextureAtlasSampleCountYFactor",           "2"},
        {"-VisualTerrain.TextureRenderJobCount",                    "8"},
        {"-VisualTerrain.TextureRenderJobsLaunchedPerFrameCountMax","8"},
        {"-VisualTerrain.TextureClodFrameCount",                    "15"},
        {"-VisualTerrain.TextureStreamableTextureInstanceBufferSize","1048576"},
        {"-VisualTerrain.TextureCompressJobCount",                  "8"},
        {"-TerrainStreaming.ActiveFreeStreamingDataLoadJobCount",   "8"},
        {"-TerrainStreaming.HeightfieldAtlasSampleCountXFactor",    "2"},
        {"-TerrainStreaming.HeightfieldAtlasSampleCountYFactor",    "2"},
        {"-TerrainStreaming.MaskAtlasSampleCountXFactor",           "2"},
        {"-TerrainStreaming.MaskAtlasSampleCountYFactor",           "2"},
        {"-TerrainStreaming.ColorAtlasSampleCountXFactor",          "2"},
        {"-TerrainStreaming.ColorAtlasSampleCountYFactor",          "2"},
    };
    for (const auto& kv : kStaticOverrides) {
        pushArg(kv.key, kv.val);
    }
    pushArg("-VisualTerrain.SlotReuseWaitCount", std::to_string(waitFrames));
    pushArg("-VisualTerrain.PatchSlotCount", std::to_string(kSafeVtPatchSlotCount));

    // Un-choke SoundDataManager chunk I/O issue/active caps (stock 1 issue/frame, 2 active reads)
    // so first-load UI waves in Hideout are not starved behind world/texture/mesh CAS streaming.
    // Note: vanilla Win32 initfs_Win32 already overrides Audio.DataManagerCacheSize to 104857600 (100 MiB);
    // do not override DataManagerCacheSize downward because HP2 mounts >32 MiB of bundle audio.
    pushArg("-Audio.DataManagerMaxReadIssueCount", std::to_string(kTargetAudioDataMgrMaxReadIssueCount));
    pushArg("-Audio.DataManagerMaxReadActiveCount", std::to_string(kTargetAudioDataMgrMaxReadActiveCount));

    *g_persistedArgStrings = std::move(args);
    g_persistedArgv->clear();
    g_persistedArgv->reserve(g_persistedArgStrings->size() + 1);

    std::string summary;
    for (size_t i = 0; i < g_persistedArgStrings->size(); ++i) {
        g_persistedArgv->push_back((*g_persistedArgStrings)[i].data());
        if (i > 0) {
            if (!summary.empty()) {
                summary += ' ';
            }
            summary += (*g_persistedArgStrings)[i];
        }
    }
    g_persistedArgv->push_back(nullptr);

    ctx.rdx = static_cast<uintptr_t>(g_persistedArgStrings->size());
    ctx.r8 = reinterpret_cast<uintptr_t>(g_persistedArgv->data());

    log::Debug("Bootstrap: applied ExecutionContext arguments (%zu tokens).", g_persistedArgStrings->size());
    if (!detectedDataPath.empty()) {
        log::Info("Bootstrap: preserving -dataPath '%s'.", detectedDataPath.c_str());
    }
    log::Debug("Bootstrap: ExecutionContext args: %s", summary.c_str());
    log::Flush();
}

void OnCleanExitShutdownWatchdog() noexcept {
    ru::unpack::Stop(true);
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        ru::unpack::Stop(true);

        log::Debug("Bootstrap: engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
        // installing any hook (mitigates /Zc:threadSafeInit- static init races).
        (void)safetyhook::Allocator::global();

        // Detect legacy FramerateUnlocker.asi or any pre-existing JMP hook on ExecutionContext::ctor (+0x0D).
        {
            const bool hasLegacyAsi = (GetModuleHandleW(L"FramerateUnlocker.asi") != nullptr);
            uint8_t hookBytes[5]{};
            bool hasPreHook = false;
            uintptr_t jumpTarget = 0u;
            if (mem::IsMemoryReadable(kExecutionContextMidAddr, sizeof(hookBytes))) {
                std::memcpy(hookBytes, reinterpret_cast<const void*>(kExecutionContextMidAddr), sizeof(hookBytes));
                if (hookBytes[0] == 0xE9) {
                    int32_t rel = 0;
                    std::memcpy(&rel, hookBytes + 1, sizeof(rel));
                    jumpTarget = static_cast<uintptr_t>(
                        static_cast<intptr_t>(kExecutionContextMidAddr + 5u) + static_cast<intptr_t>(rel));
                    hasPreHook = true;
                }
            }
            if (hasLegacyAsi || hasPreHook) {
                if (hasPreHook) {
                    log::Error(
                        "Bootstrap: CONFLICT DETECTED: Legacy FramerateUnlocker.asi=%d, ExecutionContext hook @ 0x%llX already patched (jmp -> 0x%llX). "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.",
                        hasLegacyAsi ? 1 : 0,
                        static_cast<unsigned long long>(kExecutionContextMidAddr),
                        static_cast<unsigned long long>(jumpTarget));
                } else {
                    log::Error(
                        "Bootstrap: CONFLICT DETECTED: Legacy FramerateUnlocker.asi is loaded alongside Rivals Unleashed. "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.");
                }
                log::WriteCrashLine(
                    "RivalsUnleashed: CONFLICT DETECTED (legacy FramerateUnlocker.asi or pre-hooked ExecutionContext 0x14016860D).\n");
            }
        }

        if (ru::hooks::VerifyFunctionPdataContaining(
                kExecutionContextMidAddr,
                kExecutionContextBegin,
                kExecutionContextEnd,
                "fb::ExecutionContext::ctor",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeEngineSettingsCalls, 200);
            if (tx.AddMidVerified(
                    g_executionContextHook,
                    kExecutionContextMidAddr,
                    kSigExecutionContextMid,
                    sizeof(kSigExecutionContextMid),
                    &OnExecutionContextCtor,
                    "fb::ExecutionContext::ctor")) {
                tx.Commit();
                log::Debug("Bootstrap: installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                tx.Rollback();
                log::Error("Bootstrap: failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("Bootstrap: ExecutionContext .pdata verification failed for 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
        g_engineReadyFired.store(true, std::memory_order_release);
    });
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;
    ru::unpack::Start(&FireEngineReadyInternal, "Bootstrap", true);
    ru::events::RegisterOnCleanExit(&OnCleanExitShutdownWatchdog);
}

} // namespace ru::frostbite
