// SPDX-License-Identifier: MIT
#include "core/Config.h"
#include "core/Callbacks.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace ru {
namespace {

enum class IniLoadOutcome : int {
    NotFound   = 0,
    OpenFailed = 1,
    Loaded     = 2,
};

struct IniLoadReport {
    static constexpr size_t kMaxWarnings = 16u;
    IniLoadOutcome outcome            = IniLoadOutcome::NotFound;
    DWORD          openError          = 0u;
    bool           usedLegacyDebugLog = false;
    uint32_t       warningCount       = 0u;
    uint32_t       droppedWarnings    = 0u;
    char           warnings[kMaxWarnings][256]{};
};

struct LoadContext {
    Config        cfg{};
    IniLoadReport report{};
    bool          hasAmbientOcclusionKey = false;
    bool          hasLogLevelKey         = false;
};

SRWLOCK g_configLock = SRWLOCK_INIT;
SRWLOCK g_saveLock = SRWLOCK_INIT;
Config g_config{};
static_assert(std::is_trivially_copyable_v<Config>, "Config must remain trivially copyable for lock-free reads");
constexpr size_t kConfigWordCount = (sizeof(Config) + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
std::atomic<uint64_t> g_configSeq{0u};
std::atomic<uint64_t> g_configWords[kConfigWordCount]{};
std::atomic<bool>     g_configPublished{false};
IniLoadReport g_loadReport{};
std::atomic<bool> g_singlePlayerPauseEnabled{true};
ru::NoDestruct<std::filesystem::path> g_iniPath{};

// Call only while holding g_configLock exclusively.
void PublishConfigSnapshotLocked(const Config& cfg) noexcept {
    uint64_t words[kConfigWordCount]{};
    std::memcpy(words, &cfg, sizeof(Config));
    const uint64_t seq = g_configSeq.load(std::memory_order_relaxed);
    g_configSeq.store(seq + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    for (size_t i = 0u; i < kConfigWordCount; ++i) {
        g_configWords[i].store(words[i], std::memory_order_relaxed);
    }
    g_configSeq.store(seq + 2u, std::memory_order_release);
    g_configPublished.store(true, std::memory_order_release);
}

void RecordLoadWarning(
    IniLoadReport& rep,
    size_t lineNum,
    const char* keyName,
    std::string_view rawVal,
    const char* expectedHint) noexcept {
    if (rep.warningCount >= IniLoadReport::kMaxWarnings) {
        ++rep.droppedWarnings;
        return;
    }
    const int valLen = static_cast<int>((std::min)(rawVal.size(), static_cast<size_t>(80u)));
    std::snprintf(
        rep.warnings[rep.warningCount],
        sizeof(rep.warnings[0]),
        "Config: line %zu ignored invalid %s='%.*s' (%s).",
        lineNum,
        keyName,
        valLen,
        rawVal.data(),
        expectedHint);
    rep.warnings[rep.warningCount][sizeof(rep.warnings[0]) - 1u] = '\0';
    ++rep.warningCount;
}

std::string Trim(std::string_view sv) {
    size_t first = 0;
    while (first < sv.size() && std::isspace(static_cast<unsigned char>(sv[first]))) {
        ++first;
    }
    size_t last = sv.size();
    while (last > first && std::isspace(static_cast<unsigned char>(sv[last - 1]))) {
        --last;
    }
    return std::string(sv.substr(first, last - first));
}

std::string Unquote(std::string_view sv) {
    std::string s = Trim(sv);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = Trim(std::string_view(s).substr(1, s.size() - 2));
    }
    return s;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string NormalizeToken(std::string_view sv) {
    const std::string unq = ToLowerAscii(Unquote(sv));
    std::string out;
    out.reserve(unq.size());
    for (char ch : unq) {
        if (ch != ' ' && ch != '\t' && ch != '_' && ch != '-') {
            out.push_back(ch);
        }
    }
    return out;
}

size_t FindInlineCommentPos(std::string_view line) noexcept {
    bool inQuotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes && (ch == ';' || ch == '#')) {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string StripInlineComment(std::string_view line) {
    const size_t commentPos = FindInlineCommentPos(line);
    if (commentPos != std::string_view::npos) {
        return Trim(line.substr(0, commentPos));
    }
    return Trim(line);
}

template <typename T>
struct EnumAlias {
    const char* token;
    T           value;
    const char* canonical = nullptr;
};

template <typename T, size_t N>
bool TryParseEnum(std::string_view raw, T& outVal, const EnumAlias<T> (&table)[N]) {
    const std::string tok = NormalizeToken(raw);
    for (const auto& entry : table) {
        if (tok == entry.token) {
            outVal = entry.value;
            return true;
        }
    }
    return false;
}

template <typename T, size_t N>
const char* FormatEnum(T val, const EnumAlias<T> (&table)[N], const char* fallback) noexcept {
    for (const auto& entry : table) {
        if (entry.value == val && entry.canonical != nullptr) {
            return entry.canonical;
        }
    }
    return fallback;
}

template <typename T>
void ClampEnum(T& val, T minVal, T maxVal, T defaultVal) noexcept {
    if (static_cast<int>(val) < static_cast<int>(minVal) ||
        static_cast<int>(val) > static_cast<int>(maxVal)) {
        val = defaultVal;
    }
}

constexpr EnumAlias<LogLevel> kLogLevelAliases[] = {
    {"off", LogLevel::Off}, {"none", LogLevel::Off}, {"disabled", LogLevel::Off}, {"false", LogLevel::Off}, {"0", LogLevel::Off},
    {"error", LogLevel::Error}, {"err", LogLevel::Error}, {"fatal", LogLevel::Error}, {"1", LogLevel::Error},
    {"warn", LogLevel::Warn}, {"warning", LogLevel::Warn}, {"2", LogLevel::Warn},
    {"info", LogLevel::Info}, {"normal", LogLevel::Info}, {"default", LogLevel::Info}, {"3", LogLevel::Info},
    {"debug", LogLevel::Debug}, {"verbose", LogLevel::Debug}, {"trace", LogLevel::Debug}, {"all", LogLevel::Debug}, {"4", LogLevel::Debug},
};

constexpr EnumAlias<WindowMode> kWindowModeAliases[] = {
    {"windowed", WindowMode::Windowed, "windowed"}, {"window", WindowMode::Windowed}, {"0", WindowMode::Windowed},
    {"borderless", WindowMode::Borderless, "borderless"}, {"borderlessfullscreen", WindowMode::Borderless},
    {"borderlesswindowed", WindowMode::Borderless}, {"1", WindowMode::Borderless},
    {"fullscreen", WindowMode::Fullscreen, "fullscreen"}, {"exclusive", WindowMode::Fullscreen},
    {"exclusivefullscreen", WindowMode::Fullscreen}, {"2", WindowMode::Fullscreen},
};

constexpr EnumAlias<AntiAliasingMode> kAntiAliasingAliases[] = {
    {"none", AntiAliasingMode::None, "none"}, {"off", AntiAliasingMode::None}, {"false", AntiAliasingMode::None}, {"0", AntiAliasingMode::None},
    {"fxaalow", AntiAliasingMode::FxaaLow, "fxaalow"}, {"1", AntiAliasingMode::FxaaLow},
    {"fxaamedium", AntiAliasingMode::FxaaMedium, "fxaamedium"}, {"2", AntiAliasingMode::FxaaMedium},
    {"fxaa", AntiAliasingMode::Fxaa, "fxaa"}, {"fxaahigh", AntiAliasingMode::Fxaa}, {"3", AntiAliasingMode::Fxaa},
    {"smaa", AntiAliasingMode::Smaa, "smaa"}, {"smaa1x", AntiAliasingMode::Smaa}, {"4", AntiAliasingMode::Smaa},
    {"smaat2x", AntiAliasingMode::SmaaT2x, "smaat2x"}, {"t2x", AntiAliasingMode::SmaaT2x}, {"5", AntiAliasingMode::SmaaT2x},
    {"fsr3", AntiAliasingMode::Fsr3, "fsr3"}, {"fsr31", AntiAliasingMode::Fsr3}, {"fsr3n", AntiAliasingMode::Fsr3}, {"6", AntiAliasingMode::Fsr3},
    {"fsr4", AntiAliasingMode::Fsr4, "fsr4"}, {"fsr4n", AntiAliasingMode::Fsr4}, {"7", AntiAliasingMode::Fsr4},
};

constexpr EnumAlias<UpscalerPreset> kUpscalerPresetAliases[] = {
    {"nativeaa", UpscalerPreset::NativeAA, "NativeAA"}, {"native", UpscalerPreset::NativeAA}, {"0", UpscalerPreset::NativeAA},
    {"quality", UpscalerPreset::Quality, "Quality"}, {"1", UpscalerPreset::Quality},
    {"balanced", UpscalerPreset::Balanced, "Balanced"}, {"2", UpscalerPreset::Balanced},
    {"performance", UpscalerPreset::Performance, "Performance"}, {"perf", UpscalerPreset::Performance}, {"3", UpscalerPreset::Performance},
    {"ultraperformance", UpscalerPreset::UltraPerformance, "UltraPerformance"},
    {"ultraperf", UpscalerPreset::UltraPerformance}, {"ultra", UpscalerPreset::UltraPerformance}, {"4", UpscalerPreset::UltraPerformance},
};

constexpr EnumAlias<AudioSpeakersMode> kAudioSpeakersAliases[] = {
    {"stereo", AudioSpeakersMode::Stereo, "Stereo"}, {"2.0", AudioSpeakersMode::Stereo},
    {"2ch", AudioSpeakersMode::Stereo}, {"0", AudioSpeakersMode::Stereo},
    {"headphones", AudioSpeakersMode::Headphones, "Headphones"}, {"headphone", AudioSpeakersMode::Headphones},
    {"binaural", AudioSpeakersMode::Headphones}, {"hrtf", AudioSpeakersMode::Headphones}, {"1", AudioSpeakersMode::Headphones},
    {"5.1", AudioSpeakersMode::Surround51, "5.1"}, {"5.1surround", AudioSpeakersMode::Surround51},
    {"surround5.1", AudioSpeakersMode::Surround51}, {"surround51", AudioSpeakersMode::Surround51},
    {"51surround", AudioSpeakersMode::Surround51}, {"51", AudioSpeakersMode::Surround51},
    {"6ch", AudioSpeakersMode::Surround51}, {"2", AudioSpeakersMode::Surround51},
    {"7.1", AudioSpeakersMode::Surround71, "7.1"}, {"7.1surround", AudioSpeakersMode::Surround71},
    {"surround7.1", AudioSpeakersMode::Surround71}, {"surround71", AudioSpeakersMode::Surround71},
    {"71surround", AudioSpeakersMode::Surround71}, {"71", AudioSpeakersMode::Surround71},
    {"8ch", AudioSpeakersMode::Surround71}, {"3", AudioSpeakersMode::Surround71},
};

constexpr EnumAlias<ReflexMode> kReflexModeAliases[] = {
    {"off", ReflexMode::Off, "Off"}, {"false", ReflexMode::Off}, {"0", ReflexMode::Off}, {"no", ReflexMode::Off}, {"disabled", ReflexMode::Off},
    {"on", ReflexMode::On, "On"}, {"true", ReflexMode::On}, {"1", ReflexMode::On}, {"yes", ReflexMode::On}, {"enabled", ReflexMode::On},
    {"boost", ReflexMode::Boost, "Boost"}, {"on+boost", ReflexMode::Boost}, {"onboost", ReflexMode::Boost}, {"2", ReflexMode::Boost},
};

constexpr EnumAlias<TonemapperMode> kTonemapperAliases[] = {
    {"default", TonemapperMode::Default, "Default"}, {"vanilla", TonemapperMode::Default},
    {"frostbite", TonemapperMode::Default}, {"filmicneutral", TonemapperMode::Default}, {"off", TonemapperMode::Default}, {"0", TonemapperMode::Default},
    {"agx", TonemapperMode::AgX, "AgX"}, {"1", TonemapperMode::AgX},
    {"gt7", TonemapperMode::GT7, "GT7"}, {"granturismo7", TonemapperMode::GT7}, {"granturismo", TonemapperMode::GT7}, {"2", TonemapperMode::GT7},
};

constexpr EnumAlias<AmbientOcclusionMode> kAmbientOcclusionAliases[] = {
    {"default", AmbientOcclusionMode::Default, "Default"}, {"stock", AmbientOcclusionMode::Default},
    {"vanilla", AmbientOcclusionMode::Default}, {"off", AmbientOcclusionMode::Default}, {"hbao", AmbientOcclusionMode::Default}, {"0", AmbientOcclusionMode::Default},
    {"hbaofull", AmbientOcclusionMode::HbaoFull, "HbaoFull"}, {"full", AmbientOcclusionMode::HbaoFull},
    {"fullhbao", AmbientOcclusionMode::HbaoFull}, {"1", AmbientOcclusionMode::HbaoFull},
    {"gtao", AmbientOcclusionMode::Gtao, "GTAO"}, {"2", AmbientOcclusionMode::Gtao},
};

constexpr EnumAlias<LightingQualityMode> kLightingQualityAliases[] = {
    {"default", LightingQualityMode::Default, "Default"}, {"stock", LightingQualityMode::Default},
    {"vanilla", LightingQualityMode::Default}, {"off", LightingQualityMode::Default}, {"ultra", LightingQualityMode::Default}, {"0", LightingQualityMode::Default},
    {"unleashed", LightingQualityMode::Unleashed, "Unleashed"}, {"pcss", LightingQualityMode::Unleashed},
    {"on", LightingQualityMode::Unleashed}, {"true", LightingQualityMode::Unleashed}, {"1", LightingQualityMode::Unleashed},
};

constexpr EnumAlias<ReflectionQualityMode> kReflectionQualityAliases[] = {
    {"default", ReflectionQualityMode::Default, "Default"}, {"stock", ReflectionQualityMode::Default},
    {"vanilla", ReflectionQualityMode::Default}, {"off", ReflectionQualityMode::Default}, {"ultra", ReflectionQualityMode::Default}, {"0", ReflectionQualityMode::Default},
    {"unleashed", ReflectionQualityMode::Unleashed, "Unleashed"}, {"1024", ReflectionQualityMode::Unleashed},
    {"on", ReflectionQualityMode::Unleashed}, {"true", ReflectionQualityMode::Unleashed}, {"1", ReflectionQualityMode::Unleashed},
};

bool TryParseBool(std::string_view raw, bool& outVal) {
    const std::string v = ToLowerAscii(Unquote(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        outVal = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        outVal = false;
        return true;
    }
    return false;
}

bool TryParseInt(std::string_view raw, int& outVal) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outVal = static_cast<int>(parsed);
    return true;
}

// Parses a floating-point value with optional trailing '%' (divides by 100 when present).
bool TryParseScaledFloat(
    std::string_view raw,
    float& outVal,
    float minVal,
    float maxVal,
    bool allowZero) {
    std::string v = Unquote(raw);
    bool isPercent = false;
    if (!v.empty() && v.back() == '%') {
        isPercent = true;
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const double d = std::strtod(v.c_str(), &endPtr);
    const bool signOk = allowZero ? (d >= 0.0) : (d > 0.0);
    if (endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(d) || !signOk) {
        return false;
    }
    const double val = isPercent ? (d / 100.0) : d;
    outVal = std::clamp(static_cast<float>(val), minVal, maxVal);
    return true;
}

// Parses an integer or decimal value with optional trailing '%'.
// floatSignMode: 0 = any finite float, 1 = require >= 0, 2 = require > 0.
// When floatScaleThreshold >= 0, floats <= threshold are multiplied by 100.
bool TryParsePercentInt(
    std::string_view raw,
    int& outVal,
    int minVal,
    int maxVal,
    double floatScaleThreshold,
    int floatSignMode) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        const bool signOk = (floatSignMode == 0) ||
                            (floatSignMode == 1 ? d >= 0.0 : d > 0.0);
        if (endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(d) || !signOk) {
            return false;
        }
        const double scaled = (floatScaleThreshold >= 0.0 && d <= floatScaleThreshold) ? (d * 100.0) : d;
        outVal = std::clamp(static_cast<int>(std::lround(scaled)), minVal, maxVal);
        return true;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outVal = std::clamp(static_cast<int>(parsed), minVal, maxVal);
    return true;
}

bool TryParsePhotoModeKeyboardKey(std::string_view raw, int& outKey) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 0);
    if (endPtr == v.c_str() || *endPtr != '\0' || parsed < 2 || parsed > 0xFE) {
        return false;
    }
    outKey = static_cast<int>(parsed);
    return true;
}

bool TryParsePhotoModeCaptureScale(std::string_view raw, int& outScale) {
    std::string tok = NormalizeToken(raw);
    if (!tok.empty() && tok.back() == '%') {
        tok.pop_back();
    }
    if (tok == "current" || tok == "native" || tok == "default" || tok == "100" || tok == "0") {
        outScale = 0;
        return true;
    }
    if (tok == "150" || tok == "1.5" || tok == "1.5x" || tok == "1") {
        outScale = 1;
        return true;
    }
    if (tok == "200" || tok == "2.0" || tok == "2x" || tok == "2") {
        outScale = 2;
        return true;
    }
    int parsed = 0;
    if (TryParseInt(raw, parsed)) {
        outScale = std::clamp(parsed, 0, 2);
        return true;
    }
    return false;
}

int ClampMaxFps(int fps) noexcept {
    if (fps < 0) {
        return -1;
    }
    if (fps == 0) {
        return 0;
    }
    return std::clamp(fps, 30, 10000);
}

const char* FormatBoolValue(bool v) noexcept {
    return v ? "true" : "false";
}

std::string FormatHexByteValue(int value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    const unsigned int u = static_cast<unsigned int>(value) & 0xFFu;
    std::string out = "0x00";
    out[2] = kHex[(u >> 4) & 0x0Fu];
    out[3] = kHex[u & 0x0Fu];
    return out;
}

std::string FormatFixedFloatValue(float v) {
    const float clamped = std::isfinite(v) ? v : 1.0f;
    const int scaled    = static_cast<int>(std::lround(static_cast<double>(clamped) * 100.0));
    const bool neg      = (scaled < 0);
    const int absScaled = neg ? -scaled : scaled;
    const int whole     = absScaled / 100;
    const int frac      = absScaled % 100;
    std::string out;
    if (neg && absScaled > 0) {
        out.push_back('-');
    }
    out += std::to_string(whole);
    out.push_back('.');
    out.push_back(static_cast<char>('0' + (frac / 10)));
    if ((frac % 10) != 0) {
        out.push_back(static_cast<char>('0' + (frac % 10)));
    }
    return out;
}

Config SanitizeConfig(Config cfg) noexcept {
    cfg.maxFps = ClampMaxFps(cfg.maxFps);

    ClampEnum(cfg.nvidiaReflex, ReflexMode::Off, ReflexMode::Boost, ReflexMode::On);
    ClampEnum(cfg.windowMode, WindowMode::Windowed, WindowMode::Fullscreen, WindowMode::Borderless);
    ClampEnum(cfg.antiAliasing, AntiAliasingMode::None, AntiAliasingMode::Fsr4, AntiAliasingMode::Smaa);
    ClampEnum(cfg.upscalerPreset, UpscalerPreset::NativeAA, UpscalerPreset::UltraPerformance, UpscalerPreset::Quality);
    ClampEnum(cfg.tonemapper, TonemapperMode::Default, TonemapperMode::GT7, TonemapperMode::Default);
    ClampEnum(cfg.ambientOcclusion, AmbientOcclusionMode::Default, AmbientOcclusionMode::Gtao, AmbientOcclusionMode::Default);
    ClampEnum(cfg.lightingQuality, LightingQualityMode::Default, LightingQualityMode::Unleashed, LightingQualityMode::Default);
    ClampEnum(cfg.reflectionQuality, ReflectionQualityMode::Default, ReflectionQualityMode::Unleashed, ReflectionQualityMode::Default);
    ClampEnum(cfg.speakers, AudioSpeakersMode::Stereo, AudioSpeakersMode::Surround71, AudioSpeakersMode::Stereo);
    ClampEnum(cfg.logLevel, LogLevel::Off, LogLevel::Debug, LogLevel::Info);

    cfg.upscalerSharpness = std::isfinite(cfg.upscalerSharpness)
                                ? std::clamp(cfg.upscalerSharpness, 0.0f, 1.0f)
                                : 0.50f;
    cfg.resolutionScale = std::clamp(cfg.resolutionScale, GetMinManualResolutionScale(cfg.antiAliasing), 150);
    cfg.masterVolume = std::clamp(cfg.masterVolume, 0, 100);
    cfg.stickDeadzone = std::clamp(cfg.stickDeadzone, 0, 30);
    cfg.photoModeMouseSensitivity = std::isfinite(cfg.photoModeMouseSensitivity)
                                        ? std::clamp(cfg.photoModeMouseSensitivity, 0.1f, 5.0f)
                                        : 1.0f;

    if (cfg.photoModeKeyboardKey < 2 || cfg.photoModeKeyboardKey > 0xFE) {
        cfg.photoModeKeyboardKey = 0x3C; // DIK_F2
    }
    cfg.photoModeCaptureScale = std::clamp(cfg.photoModeCaptureScale, 0, 2);
    return cfg;
}

enum class SectionScope : uint8_t {
    DisplayGraphicsOrFramerate,
    Framerate,
    Audio,
    DisplayAndInput,
    Gameplay,
    Discord,
    PhotoMode,
    Diagnostics,
};

enum class InsertTarget : uint8_t {
    None, // INI-only key; never written during Save.
    Framerate,
    DisplayAndInput,
    GraphicsOrDisplayAndInput,
    Audio,
    Gameplay,
    Discord,
    PhotoMode,
};

bool SectionMatches(SectionScope scope, std::string_view section) noexcept {
    if (section.empty()) {
        return true;
    }
    switch (scope) {
        case SectionScope::DisplayGraphicsOrFramerate:
            return section == "displayandinput" || section == "display" ||
                   section == "graphics" || section == "framerate";
        case SectionScope::Framerate:       return section == "framerate";
        case SectionScope::Audio:           return section == "audio";
        case SectionScope::DisplayAndInput: return section == "displayandinput";
        case SectionScope::Gameplay:        return section == "gameplay";
        case SectionScope::Discord:         return section == "discord";
        case SectionScope::PhotoMode:       return section == "photomode";
        case SectionScope::Diagnostics:     return section == "diagnostics";
        default:                            return false;
    }
}

template <bool Config::* Member>
bool ParseBoolField(std::string_view raw, LoadContext& ctx) {
    return TryParseBool(raw, ctx.cfg.*Member);
}

template <bool Config::* Member>
std::string FormatBoolField(const Config& cfg) {
    return FormatBoolValue(cfg.*Member);
}

template <int Config::* Member>
std::string FormatIntField(const Config& cfg) {
    return std::to_string(cfg.*Member);
}

struct ConfigFieldDesc {
    const char*  canonicalKey;
    const char*  keyLower;
    const char*  aliasKeyLower;
    SectionScope scope;
    InsertTarget insertTarget;
    const char*  expectedHint;
    const char*  insertComment;
    bool (*parse)(std::string_view raw, LoadContext& ctx);
    std::string (*format)(const Config& cfg);
};

// Ordered to match canonical Save insertion order across sections.
constexpr ConfigFieldDesc kConfigFields[] = {
    {"MaxFps", "maxfps", nullptr, SectionScope::Framerate, InsertTarget::Framerate,
     "expected -1, 0, >=30, auto, or unlimited", nullptr,
     [](std::string_view raw, LoadContext& ctx) {
         const std::string lowVal = ToLowerAscii(Unquote(raw));
         if (lowVal == "auto" || lowVal == "display" || lowVal == "monitor" ||
             lowVal == "refresh" || lowVal == "refreshrate" || lowVal == "native") {
             ctx.cfg.maxFps = -1;
             return true;
         }
         if (lowVal == "unlimited" || lowVal == "uncapped" || lowVal == "none" || lowVal == "off") {
             ctx.cfg.maxFps = 0;
             return true;
         }
         int fps = 0;
         if (!TryParseInt(raw, fps)) {
             return false;
         }
         ctx.cfg.maxFps = ClampMaxFps(fps);
         return true;
     },
     &FormatIntField<&Config::maxFps>},
    {"VSync", "vsync", nullptr, SectionScope::Framerate, InsertTarget::Framerate,
     "expected true|false|1|0", nullptr,
     [](std::string_view raw, LoadContext& ctx) {
         if (TryParseBool(raw, ctx.cfg.vsync)) {
             return true;
         }
         int legacyVs = 0;
         if (TryParseInt(raw, legacyVs) && legacyVs == -1) {
             // Legacy -1 ("game default (on)") migrates silently to true.
             ctx.cfg.vsync = true;
             return true;
         }
         return false;
     },
     &FormatBoolField<&Config::vsync>},
    {"AntiLag2", "antilag2", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::Framerate,
     "expected true|false", nullptr, &ParseBoolField<&Config::antiLag2>, &FormatBoolField<&Config::antiLag2>},
    {"Reflex", "reflex", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::Framerate,
     "expected Off|On|Boost", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.nvidiaReflex, kReflexModeAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.nvidiaReflex, kReflexModeAliases, "On")); }},
    {"WindowMode", "windowmode", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::DisplayAndInput,
     "expected windowed|borderless|fullscreen", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.windowMode, kWindowModeAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.windowMode, kWindowModeAliases, "borderless")); }},
    {"AntiAliasing", "antialiasing", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected none|fxaalow|fxaamedium|fxaa|smaa|smaat2x|fsr3|fsr4", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.antiAliasing, kAntiAliasingAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.antiAliasing, kAntiAliasingAliases, "smaa")); }},
    {"ResolutionScale", "resolutionscale", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected 50..150 or 0.50..1.50", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParsePercentInt(r, c.cfg.resolutionScale, 50, 150, 5.0, 2); },
     &FormatIntField<&Config::resolutionScale>},
    {"UpscalerPreset", "upscalerpreset", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected NativeAA|Quality|Balanced|Performance|UltraPerformance", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.upscalerPreset, kUpscalerPresetAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.upscalerPreset, kUpscalerPresetAliases, "Quality")); }},
    {"UpscalerSharpness", "upscalersharpness", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected 0.0..1.0", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseScaledFloat(r, c.cfg.upscalerSharpness, 0.0f, 1.0f, true); },
     [](const Config& c) { return FormatFixedFloatValue(c.upscalerSharpness); }},
    {"AmbientOcclusion", "ambientocclusion", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected Default|HbaoFull|GTAO", nullptr,
     [](std::string_view r, LoadContext& c) {
         if (!TryParseEnum(r, c.cfg.ambientOcclusion, kAmbientOcclusionAliases)) return false;
         c.hasAmbientOcclusionKey = true;
         return true;
     },
     [](const Config& c) { return std::string(FormatEnum(c.ambientOcclusion, kAmbientOcclusionAliases, "Default")); }},
    {"LightingQuality", "lightingquality", "shadowquality", SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected Default|Unleashed", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.lightingQuality, kLightingQualityAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.lightingQuality, kLightingQualityAliases, "Default")); }},
    {"ReflectionQuality", "reflectionquality", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected Default|Unleashed", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.reflectionQuality, kReflectionQualityAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.reflectionQuality, kReflectionQualityAliases, "Default")); }},
    {"Tonemapper", "tonemapper", nullptr, SectionScope::DisplayGraphicsOrFramerate, InsertTarget::GraphicsOrDisplayAndInput,
     "expected Default|AgX|GT7", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.tonemapper, kTonemapperAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.tonemapper, kTonemapperAliases, "Default")); }},
    {"MasterVolume", "mastervolume", nullptr, SectionScope::Audio, InsertTarget::Audio,
     "expected 0..100", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParsePercentInt(r, c.cfg.masterVolume, 0, 100, -1.0, 0); },
     &FormatIntField<&Config::masterVolume>},
    {"Speakers", "speakers", nullptr, SectionScope::Audio, InsertTarget::Audio,
     "expected Stereo|Headphones|5.1|7.1", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseEnum(r, c.cfg.speakers, kAudioSpeakersAliases); },
     [](const Config& c) { return std::string(FormatEnum(c.speakers, kAudioSpeakersAliases, "Stereo")); }},
    {"EnableImpulseTriggers", "enableimpulsetriggers", nullptr, SectionScope::DisplayAndInput, InsertTarget::DisplayAndInput,
     "expected true|false", nullptr, &ParseBoolField<&Config::enableImpulseTriggers>, &FormatBoolField<&Config::enableImpulseTriggers>},
    {"StickDeadzone", "stickdeadzone", nullptr, SectionScope::DisplayAndInput, InsertTarget::DisplayAndInput,
     "expected 0..30", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParsePercentInt(r, c.cfg.stickDeadzone, 0, 30, 1.0, 1); },
     &FormatIntField<&Config::stickDeadzone>},
    {"SkipServerShutdownPopups", "skipservershutdownpopups", nullptr, SectionScope::Gameplay, InsertTarget::Gameplay,
     "expected true|false",
     " ; When true, skips dead official EA Blaze sign-in at boot unless gosredirector.ea.com resolves to an active custom server",
     &ParseBoolField<&Config::skipServerShutdownPopups>, &FormatBoolField<&Config::skipServerShutdownPopups>},
    {"SkipIntro", "skipintro", nullptr, SectionScope::Gameplay, InsertTarget::Gameplay,
     "expected true|false", nullptr, &ParseBoolField<&Config::skipIntro>, &FormatBoolField<&Config::skipIntro>},
    {"SinglePlayerPause", "singleplayerpause", nullptr, SectionScope::Gameplay, InsertTarget::Gameplay,
     "expected true|false", nullptr, &ParseBoolField<&Config::singlePlayerPause>, &FormatBoolField<&Config::singlePlayerPause>},
    {"EnableDiscordRichPresence", "enablediscordrichpresence", nullptr, SectionScope::Discord, InsertTarget::Discord,
     "expected true|false", nullptr, &ParseBoolField<&Config::enableDiscordRichPresence>, &FormatBoolField<&Config::enableDiscordRichPresence>},
    {"EnablePhotoMode", "enablephotomode", nullptr, SectionScope::PhotoMode, InsertTarget::PhotoMode,
     "expected true|false", nullptr, &ParseBoolField<&Config::enablePhotoMode>, &FormatBoolField<&Config::enablePhotoMode>},
    {"PhotoModeKeyboardKey", "photomodekeyboardkey", nullptr, SectionScope::PhotoMode, InsertTarget::PhotoMode,
     "expected DIK scancode 0x02..0xFE", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParsePhotoModeKeyboardKey(r, c.cfg.photoModeKeyboardKey); },
     [](const Config& c) { return FormatHexByteValue(c.photoModeKeyboardKey); }},
    {"PhotoModeCaptureScale", "photomodecapturescale", nullptr, SectionScope::PhotoMode, InsertTarget::PhotoMode,
     "expected 0|1|2 or 100|150|200", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParsePhotoModeCaptureScale(r, c.cfg.photoModeCaptureScale); },
     &FormatIntField<&Config::photoModeCaptureScale>},
    {"PhotoModeCropToGuide", "photomodecroptoguide", nullptr, SectionScope::PhotoMode, InsertTarget::PhotoMode,
     "expected true|false", nullptr, &ParseBoolField<&Config::photoModeCropToGuide>, &FormatBoolField<&Config::photoModeCropToGuide>},
    {"PhotoModeMouseSensitivity", "photomodemousesensitivity", nullptr, SectionScope::PhotoMode, InsertTarget::PhotoMode,
     "expected 0.1..5.0", nullptr,
     [](std::string_view r, LoadContext& c) { return TryParseScaledFloat(r, c.cfg.photoModeMouseSensitivity, 0.1f, 5.0f, false); },
     [](const Config& c) { return FormatFixedFloatValue(c.photoModeMouseSensitivity); }},
    // INI-only keys: parsed on Load, never written out by Save.
    {"RandomizeTimeOfDay", "randomizetimeofday", nullptr, SectionScope::Gameplay, InsertTarget::None,
     "expected true|false", nullptr, &ParseBoolField<&Config::randomizeTimeOfDay>, nullptr},
    {"UseFlipModel", "useflipmodel", nullptr, SectionScope::DisplayAndInput, InsertTarget::None,
     "expected true|false", nullptr, &ParseBoolField<&Config::useFlipModel>, nullptr},
    {"MuteControllerRumbleOnKeyboard", "mutecontrollerrumbleonkeyboard", nullptr, SectionScope::DisplayAndInput, InsertTarget::None,
     "expected true|false", nullptr, &ParseBoolField<&Config::muteControllerRumbleOnKeyboard>, nullptr},
    {"LogLevel", "loglevel", nullptr, SectionScope::Diagnostics, InsertTarget::None,
     "expected Off|Error|Warn|Info|Debug", nullptr,
     [](std::string_view r, LoadContext& c) {
         if (!TryParseEnum(r, c.cfg.logLevel, kLogLevelAliases)) return false;
         c.hasLogLevelKey = true;
         c.report.usedLegacyDebugLog = false;
         return true;
     },
     nullptr},
    {"HangWatchdog", "hangwatchdog", nullptr, SectionScope::Diagnostics, InsertTarget::None,
     "expected true|false", nullptr, &ParseBoolField<&Config::hangWatchdog>, nullptr},
};

std::filesystem::path ResolveDefaultIniPath() {
    HMODULE selfMod = nullptr;
    (void)GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&ResolveDefaultIniPath),
        &selfMod);

    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(selfMod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return std::filesystem::path(L"RivalsUnleashed.ini");
    }
    return std::filesystem::path(buf).parent_path() / L"RivalsUnleashed.ini";
}

std::string ReplaceKeyLineValue(std::string_view rawLine, std::string_view canonicalKey, std::string_view newVal) {
    // Preserve leading indentation and any trailing inline comment (`; ...` or `# ...`).
    size_t indentEnd = 0;
    while (indentEnd < rawLine.size() &&
           (rawLine[indentEnd] == ' ' || rawLine[indentEnd] == '\t')) {
        ++indentEnd;
    }
    const std::string_view leading = rawLine.substr(0, indentEnd);

    const size_t commentPos = FindInlineCommentPos(rawLine);
    std::string suffix;
    if (commentPos != std::string_view::npos) {
        size_t wsStart = commentPos;
        while (wsStart > indentEnd &&
               (rawLine[wsStart - 1] == ' ' || rawLine[wsStart - 1] == '\t')) {
            --wsStart;
        }
        if (wsStart < commentPos) {
            suffix = std::string(rawLine.substr(wsStart));
        } else {
            suffix = " " + std::string(rawLine.substr(commentPos));
        }
    }

    std::string rebuilt;
    rebuilt.reserve(leading.size() + canonicalKey.size() + 3 + newVal.size() + suffix.size());
    rebuilt.append(leading);
    rebuilt.append(canonicalKey);
    rebuilt.append(newVal.empty() ? " =" : " = ");
    rebuilt.append(newVal);
    rebuilt.append(suffix);
    return rebuilt;
}

} // namespace

Config Config::Get() {
    if (!g_configPublished.load(std::memory_order_acquire)) {
        SrwSharedLock lock(g_configLock);
        return g_config;
    }
    uint64_t words[kConfigWordCount]{};
    for (;;) {
        const uint64_t seq0 = g_configSeq.load(std::memory_order_acquire);
        if ((seq0 & 1u) != 0u) {
            YieldProcessor();
            continue;
        }
        for (size_t i = 0u; i < kConfigWordCount; ++i) {
            words[i] = g_configWords[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t seq1 = g_configSeq.load(std::memory_order_relaxed);
        if (seq0 == seq1) {
            Config out{};
            std::memcpy(&out, words, sizeof(Config));
            return out;
        }
    }
}

Config Config::GetShippedDefaults() {
    return Config{};
}

void Config::SetIniPath(const std::filesystem::path& iniPath) {
    SrwExclusiveLock lock(g_configLock);
    *g_iniPath = iniPath;
}

void Config::Update(const Config& updated) {
    static SRWLOCK g_configDispatchLock = SRWLOCK_INIT;
    SrwExclusiveLock dispatchGuard(g_configDispatchLock);
    const Config sanitized = SanitizeConfig(updated);
    {
        SrwExclusiveLock lock(g_configLock);
        g_config = sanitized;
        PublishConfigSnapshotLocked(sanitized);
        g_singlePlayerPauseEnabled.store(sanitized.singlePlayerPause, std::memory_order_release);
    }
    ru::state::NotifyPausedSceneDirty();
    events::DispatchConfigChanged(sanitized);
}

bool Config::IsSinglePlayerPauseEnabled() noexcept {
    return g_singlePlayerPauseEnabled.load(std::memory_order_acquire);
}

void Config::SetSinglePlayerPauseEnabled(bool enabled) noexcept {
    SrwExclusiveLock lock(g_configLock);
    g_config.singlePlayerPause = enabled;
    PublishConfigSnapshotLocked(g_config);
    g_singlePlayerPauseEnabled.store(enabled, std::memory_order_release);
}

void Config::FlushLoadDiagnostics() noexcept {
    IniLoadReport report{};
    Config snap{};
    std::filesystem::path iniPathSnap{};
    {
        SrwExclusiveLock lock(g_configLock);
        report = g_loadReport;
        snap   = g_config;
        try {
            iniPathSnap = *g_iniPath;
        } catch (...) {
        }
        g_loadReport.warningCount       = 0u;
        g_loadReport.droppedWarnings    = 0u;
        g_loadReport.usedLegacyDebugLog = false;
    }

    std::string pathUtf8;
    try {
        pathUtf8 = ru::mem::WideToUtf8(iniPathSnap.native());
    } catch (...) {
    }
    const char* const pathStr = pathUtf8.empty() ? "RivalsUnleashed.ini" : pathUtf8.c_str();
    if (report.outcome == IniLoadOutcome::OpenFailed) {
        log::Error(
            "Config: failed to open '%s' (err=%lu); using built-in defaults (LogLevel=%s, MaxFps=%d).",
            pathStr,
            static_cast<unsigned long>(report.openError),
            log::FormatLogLevel(snap.logLevel),
            snap.maxFps);
    } else if (report.outcome == IniLoadOutcome::NotFound) {
        log::Info(
            "Config: RivalsUnleashed.ini not found; using defaults (LogLevel=%s, MaxFps=%d).",
            log::FormatLogLevel(snap.logLevel),
            snap.maxFps);
    } else {
        log::Info(
            "Config: loaded %s (LogLevel=%s).",
            pathStr,
            log::FormatLogLevel(snap.logLevel));
    }

    if (report.usedLegacyDebugLog) {
        log::Debug(
            "Config: mapped legacy DebugLog key to LogLevel=%s (prefer LogLevel = Off|Error|Warn|Info|Debug under [Diagnostics]).",
            log::FormatLogLevel(snap.logLevel));
    }
    for (uint32_t i = 0; i < report.warningCount; ++i) {
        log::Warn("%s", report.warnings[i]);
    }
    if (report.droppedWarnings > 0u) {
        log::Warn("Config: %u additional INI warning(s) omitted.", report.droppedWarnings);
    }
}

bool Config::Load(const std::filesystem::path& iniPath) {
    SrwExclusiveLock saveGuard(g_saveLock);
    LoadContext loadCtx{};

    std::error_code ec;
    const bool fileExists = std::filesystem::exists(iniPath, ec) && !ec;

    {
        SrwExclusiveLock lock(g_configLock);
        if (fileExists || g_iniPath->empty()) {
            *g_iniPath = iniPath;
        }
    }

    if (!fileExists) {
        loadCtx.report.outcome = IniLoadOutcome::NotFound;
        SrwExclusiveLock lock(g_configLock);
        g_config     = loadCtx.cfg;
        g_loadReport = loadCtx.report;
        PublishConfigSnapshotLocked(loadCtx.cfg);
        g_singlePlayerPauseEnabled.store(loadCtx.cfg.singlePlayerPause, std::memory_order_release);
        return false;
    }

    std::ifstream file(iniPath, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        loadCtx.report.outcome   = IniLoadOutcome::OpenFailed;
        loadCtx.report.openError = GetLastError();
        SrwExclusiveLock lock(g_configLock);
        g_config     = loadCtx.cfg;
        g_loadReport = loadCtx.report;
        PublishConfigSnapshotLocked(loadCtx.cfg);
        g_singlePlayerPauseEnabled.store(loadCtx.cfg.singlePlayerPause, std::memory_order_release);
        return false;
    }

    loadCtx.report.outcome = IniLoadOutcome::Loaded;

    std::string section;
    std::string line;
    size_t lineNum = 0;
    bool firstLine = true;

    while (std::getline(file, line)) {
        ++lineNum;
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        const std::string cleaned = StripInlineComment(line);
        if (cleaned.empty()) {
            continue;
        }

        if (cleaned.front() == '[' && cleaned.back() == ']') {
            section = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
            continue;
        }

        const size_t eqPos = cleaned.find('=');
        if (eqPos == std::string::npos) {
            continue;
        }

        const std::string key = ToLowerAscii(Trim(std::string_view(cleaned).substr(0, eqPos)));
        const std::string val = Trim(std::string_view(cleaned).substr(eqPos + 1));

        bool handled = false;
        for (const auto& desc : kConfigFields) {
            if (!SectionMatches(desc.scope, section)) {
                continue;
            }
            if (key == desc.keyLower || (desc.aliasKeyLower != nullptr && key == desc.aliasKeyLower)) {
                if (!desc.parse(val, loadCtx)) {
                    RecordLoadWarning(loadCtx.report, lineNum, desc.canonicalKey, val, desc.expectedHint);
                }
                handled = true;
                break;
            }
        }
        if (handled) {
            continue;
        }

        if (SectionMatches(SectionScope::DisplayGraphicsOrFramerate, section)) {
            if (key == "fsr1sharpness" || key == "fsr3sharpness" || key == "fsr4sharpness") {
                continue;
            }
            if (key == "hbaofull") {
                if (!loadCtx.hasAmbientOcclusionKey) {
                    bool legacyFull = false;
                    if (TryParseBool(val, legacyFull)) {
                        loadCtx.cfg.ambientOcclusion =
                            legacyFull ? AmbientOcclusionMode::HbaoFull : AmbientOcclusionMode::Default;
                    } else {
                        RecordLoadWarning(loadCtx.report, lineNum, "HbaoFull", val, "expected true|false");
                    }
                }
                continue;
            }
        }

        if (SectionMatches(SectionScope::Diagnostics, section) && key == "debuglog") {
            if (!loadCtx.hasLogLevelKey) {
                bool dbg = false;
                if (TryParseBool(val, dbg)) {
                    loadCtx.cfg.logLevel = dbg ? LogLevel::Debug : LogLevel::Info;
                    loadCtx.report.usedLegacyDebugLog = true;
                } else {
                    RecordLoadWarning(loadCtx.report, lineNum, "DebugLog", val, "expected true|false");
                }
            }
            continue;
        }
    }

    loadCtx.cfg = SanitizeConfig(loadCtx.cfg);

    SrwExclusiveLock lock(g_configLock);
    g_config     = loadCtx.cfg;
    g_loadReport = loadCtx.report;
    PublishConfigSnapshotLocked(loadCtx.cfg);
    g_singlePlayerPauseEnabled.store(loadCtx.cfg.singlePlayerPause, std::memory_order_release);
    return true;
}

bool Config::Save() {
    SrwExclusiveLock saveGuard(g_saveLock);

    Config snap{};
    std::filesystem::path targetPath{};
    {
        SrwSharedLock lock(g_configLock);
        snap = g_config;
        targetPath = *g_iniPath;
    }

    snap = SanitizeConfig(snap);
    if (targetPath.empty()) {
        targetPath = ResolveDefaultIniPath();
        SrwExclusiveLock lock(g_configLock);
        if (g_iniPath->empty()) {
            *g_iniPath = targetPath;
        } else {
            targetPath = *g_iniPath;
        }
    }

    std::string rawContent;
    {
        std::error_code ec;
        if (std::filesystem::exists(targetPath, ec) && !ec) {
            std::ifstream in(targetPath, std::ios::in | std::ios::binary);
            if (!in.is_open()) {
                log::Error(
                    "Config: failed to read existing INI '%s' before save (err=%lu).",
                    ru::mem::WideToUtf8(targetPath.native()).c_str(),
                    static_cast<unsigned long>(GetLastError()));
                return false;
            }
            in.seekg(0, std::ios::end);
            const std::streamoff sz = in.tellg();
            if (sz < 0 || sz >= (4 * 1024 * 1024)) {
                log::Error(
                    "Config: refusing to overwrite invalid/oversized INI '%s' (%lld bytes).",
                    ru::mem::WideToUtf8(targetPath.native()).c_str(),
                    static_cast<long long>(sz));
                return false;
            }
            if (sz > 0) {
                rawContent.resize(static_cast<size_t>(sz));
                in.seekg(0, std::ios::beg);
                if (!in.read(rawContent.data(), sz) || in.gcount() != sz) {
                    log::Error(
                        "Config: short read while loading '%s' before save.",
                        ru::mem::WideToUtf8(targetPath.native()).c_str());
                    return false;
                }
            }
        }
    }

    bool hasUtf8Bom = false;
    if (rawContent.size() >= 3 &&
        static_cast<unsigned char>(rawContent[0]) == 0xEF &&
        static_cast<unsigned char>(rawContent[1]) == 0xBB &&
        static_cast<unsigned char>(rawContent[2]) == 0xBF) {
        hasUtf8Bom = true;
        rawContent.erase(0, 3);
    }

    const bool useCrLf = (rawContent.empty() || rawContent.find("\r\n") != std::string::npos);
    const std::string_view newline = useCrLf ? "\r\n" : "\n";
    const bool hadTrailingNewline = (!rawContent.empty() && rawContent.back() == '\n');

    std::vector<std::string> lines;
    if (!rawContent.empty()) {
        size_t pos = 0;
        while (pos < rawContent.size()) {
            const size_t nl = rawContent.find('\n', pos);
            if (nl == std::string::npos) {
                std::string tail = rawContent.substr(pos);
                if (!tail.empty() && tail.back() == '\r') {
                    tail.pop_back();
                }
                lines.push_back(std::move(tail));
                break;
            }
            std::string seg = rawContent.substr(pos, nl - pos);
            if (!seg.empty() && seg.back() == '\r') {
                seg.pop_back();
            }
            lines.push_back(std::move(seg));
            pos = nl + 1;
        }
    }

    bool updated[std::size(kConfigFields)]{};
    bool hasGraphicsSection = false;
    const std::string valLegacyHbaoFull = FormatBoolValue(snap.ambientOcclusion == AmbientOcclusionMode::HbaoFull);

    std::string section;
    std::vector<size_t> legacyLinesToStrip;
    for (size_t lineIdx = 0; lineIdx < lines.size(); ++lineIdx) {
        std::string& line = lines[lineIdx];
        const std::string cleaned = StripInlineComment(line);
        if (cleaned.empty()) {
            continue;
        }
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            section = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
            if (section == "graphics") {
                hasGraphicsSection = true;
            }
            continue;
        }
        const size_t eqPos = cleaned.find('=');
        if (eqPos == std::string::npos) {
            continue;
        }

        const std::string key = ToLowerAscii(Trim(std::string_view(cleaned).substr(0, eqPos)));

        if (SectionMatches(SectionScope::DisplayGraphicsOrFramerate, section)) {
            if (key == "upscalerbackend" || key == "upscaler" || key == "taasharpness" ||
                key == "fsr1sharpness" || key == "fsr3sharpness" || key == "fsr4sharpness") {
                legacyLinesToStrip.push_back(lineIdx);
                continue;
            }
            if (key == "hbaofull") {
                line = ReplaceKeyLineValue(line, "HbaoFull", valLegacyHbaoFull);
                continue;
            }
        }

        for (size_t i = 0; i < std::size(kConfigFields); ++i) {
            const auto& desc = kConfigFields[i];
            if (desc.insertTarget == InsertTarget::None || !SectionMatches(desc.scope, section)) {
                continue;
            }
            if (key == desc.keyLower || (desc.aliasKeyLower != nullptr && key == desc.aliasKeyLower)) {
                line = ReplaceKeyLineValue(line, desc.canonicalKey, desc.format(snap));
                updated[i] = true;
                break;
            }
        }
    }

    auto insertUnderSection = [&](std::string_view sectionTitle,
                                  std::string_view sectionLower,
                                  const std::string& kvLine) {
        size_t secHeaderIdx = lines.size();
        size_t nextSecIdx   = lines.size();

        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string cleaned = StripInlineComment(lines[i]);
            if (cleaned.size() >= 2 && cleaned.front() == '[' && cleaned.back() == ']') {
                const std::string s = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
                if (secHeaderIdx == lines.size()) {
                    if (s == sectionLower) {
                        secHeaderIdx = i;
                    }
                } else {
                    nextSecIdx = i;
                    break;
                }
            }
        }

        if (secHeaderIdx == lines.size()) {
            if (!lines.empty() && !Trim(lines.back()).empty()) {
                lines.emplace_back("");
            }
            lines.push_back("[" + std::string(sectionTitle) + "]");
            lines.push_back(kvLine);
            return;
        }

        // Insert right after the last key=value entry inside this section so trailing blank/comment
        // blocks preceding the next section remain intact.
        size_t insertPos = secHeaderIdx + 1;
        for (size_t i = secHeaderIdx + 1; i < nextSecIdx; ++i) {
            const std::string cleaned = StripInlineComment(lines[i]);
            if (!cleaned.empty() && cleaned.find('=') != std::string::npos) {
                insertPos = i + 1;
            }
        }
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), kvLine);
    };

    for (auto it = legacyLinesToStrip.rbegin(); it != legacyLinesToStrip.rend(); ++it) {
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(*it));
    }

    for (size_t i = 0; i < std::size(kConfigFields); ++i) {
        const auto& desc = kConfigFields[i];
        if (desc.insertTarget == InsertTarget::None || updated[i]) {
            continue;
        }
        std::string_view sectionTitle;
        std::string_view sectionLower;
        switch (desc.insertTarget) {
            case InsertTarget::Framerate:
                sectionTitle = "Framerate";
                sectionLower = "framerate";
                break;
            case InsertTarget::DisplayAndInput:
                sectionTitle = "DisplayAndInput";
                sectionLower = "displayandinput";
                break;
            case InsertTarget::GraphicsOrDisplayAndInput:
                sectionTitle = hasGraphicsSection ? "Graphics" : "DisplayAndInput";
                sectionLower = hasGraphicsSection ? "graphics" : "displayandinput";
                break;
            case InsertTarget::Audio:
                sectionTitle = "Audio";
                sectionLower = "audio";
                break;
            case InsertTarget::Gameplay:
                sectionTitle = "Gameplay";
                sectionLower = "gameplay";
                break;
            case InsertTarget::Discord:
                sectionTitle = "Discord";
                sectionLower = "discord";
                break;
            case InsertTarget::PhotoMode:
                sectionTitle = "PhotoMode";
                sectionLower = "photomode";
                break;
            default:
                continue;
        }
        std::string kvLine = std::string(desc.canonicalKey) + " = " + desc.format(snap);
        if (desc.insertComment != nullptr) {
            kvLine += desc.insertComment;
        }
        insertUnderSection(sectionTitle, sectionLower, kvLine);
    }

    std::string outBytes;
    outBytes.reserve(rawContent.size() + 256);
    if (hasUtf8Bom) {
        outBytes.append("\xEF\xBB\xBF", 3);
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        outBytes.append(lines[i]);
        if (i + 1 < lines.size() || hadTrailingNewline || rawContent.empty()) {
            outBytes.append(newline);
        }
    }

    std::error_code dirEc;
    if (targetPath.has_parent_path()) {
        std::filesystem::create_directories(targetPath.parent_path(), dirEc);
    }

    std::filesystem::path tmpPath = targetPath;
    tmpPath += L".tmp";
    DWORD atomicSaveErr = 0u;
    {
        std::ofstream tmpOut(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
        if (tmpOut.is_open()) {
            tmpOut.write(outBytes.data(), static_cast<std::streamsize>(outBytes.size()));
            tmpOut.flush();
            if (tmpOut.good()) {
                tmpOut.close();
                if (MoveFileExW(
                        tmpPath.c_str(),
                        targetPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
                    log::Debug("Config: saved settings to %s.", ru::mem::WideToUtf8(targetPath.native()).c_str());
                    return true;
                }
                atomicSaveErr = GetLastError();
            } else {
                atomicSaveErr = GetLastError();
                tmpOut.close();
            }
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
        } else {
            atomicSaveErr = GetLastError();
        }
    }

    log::Warn(
        "Config: atomic INI save to '%s' failed (err=%lu); falling back to direct write.",
        ru::mem::WideToUtf8(targetPath.native()).c_str(),
        static_cast<unsigned long>(atomicSaveErr));

    std::ofstream directOut(targetPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!directOut.is_open()) {
        log::Error(
            "Config: failed to write '%s' (err=%lu).",
            ru::mem::WideToUtf8(targetPath.native()).c_str(),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }
    directOut.write(outBytes.data(), static_cast<std::streamsize>(outBytes.size()));
    directOut.flush();
    if (!directOut.good()) {
        log::Error(
            "Config: write error while flushing '%s' (err=%lu).",
            ru::mem::WideToUtf8(targetPath.native()).c_str(),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }
    log::Debug("Config: saved settings directly to %s.", ru::mem::WideToUtf8(targetPath.native()).c_str());
    return true;
}

AntiAliasingMode ResolveEffectiveAntiAliasingMode(const Config& cfg) noexcept {
    if (cfg.antiAliasing == AntiAliasingMode::Fsr3) {
        return state::IsFsr3Supported() ? AntiAliasingMode::Fsr3 : AntiAliasingMode::SmaaT2x;
    }
    if (cfg.antiAliasing == AntiAliasingMode::Fsr4) {
        return state::IsFsr4Supported() ? AntiAliasingMode::Fsr4 : AntiAliasingMode::SmaaT2x;
    }
    return cfg.antiAliasing;
}

} // namespace ru
