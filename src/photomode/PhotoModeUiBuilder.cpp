// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeUiInternal.h"

#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "frostbite/EbxBuilder.h"
#include "frostbite/Types.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ru::photomode::detail {
namespace {

SRWLOCK g_blueprintLock = SRWLOCK_INIT;
ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_patchedFadeBlueprints{};
void* g_cachedFrontEndTitleFont    = nullptr; // Harvested from permanently resident UI/StaticBundle if observed
void* g_cachedFrontEndSubtitleFont = nullptr; // Harvested from permanently resident UI/StaticBundle if observed

// ============================================================================
// Priority-Ranked 5-Tier Resident Font & TextureMapping Harvester (Racer/Cop)
// ============================================================================

struct HarvestedHudResources {
    // 5 crisp $FFDIN font tiers verified resident in BOTH uidrivingasracer & uidrivingascop (+ UI/StaticBundle):
    //   Tier 4 (Title / Selected Row, 45pt/40pt, DropShadow): FrontEndTitle > NotificationTitle > EasyDrive_Header
    //   Tier 3 (Unselected Row / Values / Subtitle, 32pt, LetterSpacing=0.0): FrontEndSubtitle > NotificationMessage > EasyDrive_Header > SubObjective
    //   Tier 2 (26pt, DropShadow): SubObjective > FrontEndButtons > RacerFont24pt
    //   Tier 1 (Footer Prompts / Selected Slider Value / Status, 24pt, DropShadow): FrontEndButtons > EventFontShadow24pt > SubObjective > RacerFont24pt
    //   Tier 0 (Compass Numerals / Keycaps, 16pt): RacerFont16pt > HudUnits > FrontEndButtons
    void* fontTitle    = nullptr; int rankTitle    = 99;
    void* fontSubtitle = nullptr; int rankSubtitle = 99;
    void* fontValue    = nullptr; int rankValue    = 99;
    void* fontPrompt   = nullptr; int rankPrompt   = 99;
    void* fontSmall    = nullptr; int rankSmall    = 99;
    void* fontFallback = nullptr;

    std::vector<void*> textureMappings;
    void* textureMappingsArr   = nullptr;
    bool  hasMenuTextures      = false;
    bool  hasEasyDriveTextures = false;
    bool  has360ButtonIcons    = false;
    bool  hasPcButtonIcons     = false;
};

void ConsiderHarvestedFont(void* fontPtr, const char* fontName, HarvestedHudResources& out) noexcept {
    if (!fontPtr || !fontName || fontName[0] == '\0') {
        return;
    }
    if (!out.fontFallback) {
        out.fontFallback = fontPtr;
    }

    auto tryRank = [](void*& dst, int& bestRank, int rank, void* candidate) noexcept {
        if (rank < bestRank) {
            bestRank = rank;
            dst      = candidate;
        }
    };

    // Tier 4: 45pt/40pt $FFDIN + DropShadow (Header Breadcrumb Title & Selected Row Label)
    if (ContainsIgnoreCase(fontName, "FrontEndTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontTitle, out.rankTitle, 2, fontPtr);
    }

    // Tier 3: 32pt $FFDIN + DropShadow (NotificationMessage has LetterSpacing=0.0 matching FrontEndSubtitle; beats EasyDrive_Header LetterSpacing=1.0)
    if (ContainsIgnoreCase(fontName, "FrontEndSubtitle")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationMessage")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 3, fontPtr);
    }

    // Tier 2: 26pt $FFDIN + DropShadow
    if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontValue, out.rankValue, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontValue, out.rankValue, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EventFontShadow24pt")) {
        tryRank(out.fontValue, out.rankValue, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontValue, out.rankValue, 3, fontPtr);
    }

    // Tier 1: 24pt $FFDIN + DropShadow (Exact shipped MenuOverlayWidget Footer Prompt Font & Selected Slider Value)
    if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontPrompt, out.rankPrompt, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EventFontShadow24pt")) {
        tryRank(out.fontPrompt, out.rankPrompt, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontPrompt, out.rankPrompt, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontPrompt, out.rankPrompt, 3, fontPtr);
    }

    // Tier 0: 16pt $FFDIN crisp (Compass Numerals, Scale Caps, Pure Black PC Keycap Text)
    if (ContainsIgnoreCase(fontName, "RacerFont16pt")) {
        tryRank(out.fontSmall, out.rankSmall, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "HudUnits")) {
        tryRank(out.fontSmall, out.rankSmall, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontSmall, out.rankSmall, 2, fontPtr);
    }
}

struct HarvestVtables {
    uintptr_t widgetRef  = 0;
    uintptr_t textField  = 0;
    uintptr_t squashText = 0;
    uintptr_t scrollText = 0;
    uintptr_t dynText    = 0;
    uintptr_t truncText  = 0;

    bool IsTextFieldBase(uintptr_t vft) const noexcept {
        return vft != 0 &&
               (vft == textField || vft == squashText || vft == scrollText || vft == dynText || vft == truncText);
    }
};

void HarvestHudResourcesRecursive(
    uintptr_t widgetBpAddr,
    const HarvestVtables& vfts,
    int depth,
    std::unordered_set<uintptr_t>& visited,
    std::unordered_set<uintptr_t>& seenMappings,
    HarvestedHudResources& out) {
    if (depth > 8 || !IsPlausibleUserPtr(widgetBpAddr) || !visited.insert(widgetBpAddr).second) {
        return;
    }

    uintptr_t rootObj = 0;
    if (!SafeReadPtr(widgetBpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
        return;
    }

    // Collect ALL unique resident UITextureMappingAsset* across the entire HUD widget hierarchy:
    //   - UI/Textures/Generic/AutoSphere/MenuTextureMapping (HeaderSection, HeaderEnd, TabSquare, TabBox,
    //     arrow, NavArrow, fader, reward_line, reward_line_blur, frontend_fill_*, frontend_line_*, frontend_shadow_*, item_locked)
    //   - UI/Textures/Generic/ControlIcons/360ButtonIconTextureMappingAsset (25 Xbox 360 icons incl. D_ALL)
    //   - UI/Textures/Generic/ControlIcons/PCButtonIconTextureMappingAsset (12 PC keycap textures incl. Arrows/Space/Tab)
    void* const* mappings = nullptr;
    const size_t mappingCount = ReadFbArraySpan<void*>(rootObj + 0x28, mappings);
    for (size_t mi = 0; mi < mappingCount && mi < 128; ++mi) {
        const auto mAddr = reinterpret_cast<uintptr_t>(mappings[mi]);
        if (!IsPlausibleUserPtr(mAddr) || !seenMappings.insert(mAddr).second) {
            continue;
        }
        out.textureMappings.push_back(mappings[mi]);
        const char* mappingName = nullptr;
        if (SafeReadCStr(mAddr + 0x10, mappingName) && mappingName) {
            if (ContainsIgnoreCase(mappingName, "MenuTextureMapping")) {
                out.hasMenuTextures = true;
            }
            if (ContainsIgnoreCase(mappingName, "SharedEasyDriveTextureMap")) {
                out.hasEasyDriveTextures = true;
            }
            if (ContainsIgnoreCase(mappingName, "360ButtonIconTextureMappingAsset")) {
                out.has360ButtonIcons = true;
            }
            if (ContainsIgnoreCase(mappingName, "PCButtonIconTextureMappingAsset")) {
                out.hasPcButtonIcons = true;
            }
        }
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        void* const* elems = nullptr;
        const size_t elemCount = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(layers[li]) + 0x20, elems);
        for (size_t ei = 0; ei < elemCount; ++ei) {
            if (!elems[ei]) {
                continue;
            }
            const auto elemAddr = reinterpret_cast<uintptr_t>(elems[ei]);
            uintptr_t elemVft = 0;
            if (!SafeReadPtr(elemAddr, elemVft)) {
                continue;
            }

            if (elemVft == vfts.widgetRef) {
                uintptr_t childBp = 0;
                if (SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleUserPtr(childBp)) {
                    HarvestHudResourcesRecursive(childBp, vfts, depth + 1, visited, seenMappings, out);
                }
                continue;
            }

            if (vfts.IsTextFieldBase(elemVft)) {
                uintptr_t fontPtr = 0;
                const char* fontName = nullptr;
                if (SafeReadPtr(elemAddr + 0x100, fontPtr) && IsPlausibleUserPtr(fontPtr) &&
                    SafeReadCStr(fontPtr + 0x10, fontName) && fontName && fontName[0] != '\0') {
                    ConsiderHarvestedFont(reinterpret_cast<void*>(fontPtr), fontName, out);
                }
            }
        }
    }
}

// Deep-clones a harvested EBX UIElementFontStyle (+ Hd/Sd UIElementFontDefinitions, localized arrays,
// CStrings, and TextFilter PODs) into our permanent arena so UIElementTextHandle::setColor (0x1403587C0 ->
// 0x140351C30) never dereferences freed UIDrivingAsRacer/UIDrivingAsCop EBX memory during crashes/wrecks.
const char* CloneCStringPermanent(const char* src) noexcept {
    if (!src || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(src))) {
        return GetEmptyFbCString();
    }
    char stackBuf[256]{};
    size_t len = 0;
    for (; len + 1 < sizeof(stackBuf); ++len) {
        uint8_t ch = 0;
        if (!SafeReadU8(reinterpret_cast<uintptr_t>(src) + len, ch) || ch == 0) {
            break;
        }
        stackBuf[len] = static_cast<char>(ch);
    }
    if (len == 0) {
        return GetEmptyFbCString();
    }
    auto* dst = static_cast<char*>(AllocPermanentAligned(len + 1, 8));
    if (!dst) {
        return GetEmptyFbCString();
    }
    std::memcpy(dst, stackBuf, len);
    dst[len] = '\0';
    return dst;
}

void* CloneTextFilterPermanent(const void* srcFilter) noexcept {
    const auto fAddr = reinterpret_cast<uintptr_t>(srcFilter);
    if (!IsPlausibleUserPtr(fAddr)) {
        return nullptr;
    }
    uintptr_t vft = 0;
    if (!SafeReadPtr(fAddr, vft) || !IsPlausibleUserPtr(vft)) {
        return nullptr;
    }

    size_t filterSize = 0;
    if (vft == kVtableUIElementTextFilterGlow ||
        vft == kVtableUIElementTextFilterShadow) {
        filterSize = 0x50; // 80 bytes pure POD (X, Y, Color, Strength, [Angle, Distance], flags)
    } else if (vft == kVtableUIElementTextFilterBlur) {
        filterSize = 0x20; // 32 bytes pure POD (X, Y, Strength)
    } else if (vft == kVtableUIElementTextFilterBase) {
        filterSize = 0x10; // 16 bytes base DataContainer
    } else {
        return nullptr; // Unknown subclass: safely omit rather than retaining a dangling EBX pointer
    }

    return CloneDataContainer(srcFilter, filterSize);
}

struct FontLocEntry {
    const char* name;
    int32_t     languageMapping;
    uint32_t    valueBits; // Float32 (FontSize) or Int32 (RowSpacing)
};
static_assert(sizeof(FontLocEntry) == 0x10, "FontLocEntry must match Frostbite 16-byte layout");

template <typename Key, size_t MaxEntries>
struct FixedPtrCache {
    struct Entry {
        Key   key{};
        void* value = nullptr;
    };
    std::array<Entry, MaxEntries> entries{};
    size_t count = 0u;

    bool Find(Key key, void*& outVal) const noexcept {
        for (size_t i = 0u; i < count; ++i) {
            if (entries[i].key == key) {
                outVal = entries[i].value;
                return true;
            }
        }
        return false;
    }

    void Insert(Key key, void* value) noexcept {
        for (size_t i = 0u; i < count; ++i) {
            if (entries[i].key == key) {
                entries[i].value = value;
                return;
            }
        }
        if (count < MaxEntries) {
            entries[count++] = {key, value};
        }
    }
};

void* CloneFontDefinitionPermanent(const void* srcDef) noexcept {
    const auto dAddr = reinterpret_cast<uintptr_t>(srcDef);
    if (!IsPlausibleUserPtr(dAddr)) {
        return nullptr;
    }
    // UIElementFontDefinition: sizeof == 0x70 (112 bytes)
    void* dstDef = CloneDataContainer(srcDef, 0x70);
    if (!dstDef) {
        return nullptr;
    }
    const auto outAddr = reinterpret_cast<uintptr_t>(dstDef);

    // +0x10: Font.ScaleformFontName (CString)
    const char* sfFontName = nullptr;
    (void)SafeReadCStr(dAddr + 0x10, sfFontName);
    *reinterpret_cast<const char**>(outAddr + 0x10) = CloneCStringPermanent(sfFontName);

    // +0x20: Font.FontSizeLocalization (Array<UIElementFontSizeLocalization>, stride 0x10)
    // +0x30: RowSpacingLocalization (Array<UIElementRowSpacingLocalization>, stride 0x10)
    auto cloneLocArray = [&](size_t fieldOff) noexcept {
        const FontLocEntry* srcArr = nullptr;
        const size_t count = ReadFbArraySpan<FontLocEntry>(dAddr + fieldOff, srcArr);
        if (count == 0 || !srcArr || count > 128) {
            *reinterpret_cast<void**>(outAddr + fieldOff) = GetEmptyFbArray();
            return;
        }
        std::array<FontLocEntry, 128> cloned{};
        for (size_t i = 0; i < count; ++i) {
            FontLocEntry e = srcArr[i];
            e.name = CloneCStringPermanent(e.name);
            cloned[i] = e;
        }
        void* arr = AllocFbArray(cloned.data(), count);
        *reinterpret_cast<void**>(outAddr + fieldOff) = arr ? arr : GetEmptyFbArray();
    };
    cloneLocArray(0x20);
    cloneLocArray(0x30);

    // +0x60: Filters (Array<UIElementTextFilter*>)
    void* const* srcFilters = nullptr;
    const size_t filterCount = ReadFbArraySpan<void*>(dAddr + 0x60, srcFilters);
    if (filterCount > 0 && srcFilters && filterCount <= 32) {
        std::array<void*, 32> clonedFilters{};
        size_t clonedCount = 0u;
        for (size_t i = 0; i < filterCount; ++i) {
            if (void* cf = CloneTextFilterPermanent(srcFilters[i])) {
                clonedFilters[clonedCount++] = cf;
            }
        }
        void* arr = (clonedCount == 0u) ? nullptr : AllocFbArray(clonedFilters.data(), clonedCount);
        *reinterpret_cast<void**>(outAddr + 0x60) = arr ? arr : GetEmptyFbArray();
    } else {
        *reinterpret_cast<void**>(outAddr + 0x60) = GetEmptyFbArray();
    }

    return dstDef;
}

void* CloneFontStylePermanent(
    const void* srcStyle,
    FixedPtrCache<const void*, 8>& styleCache) noexcept {
    if (!srcStyle || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcStyle))) {
        return nullptr;
    }
    if (void* cachedStyle = nullptr; styleCache.Find(srcStyle, cachedStyle)) {
        return cachedStyle;
    }

    // UIElementFontStyle: sizeof == 0x38 (56 bytes)
    void* dstStyle = CloneDataContainer(srcStyle, 0x38);
    if (!dstStyle) {
        return nullptr;
    }
    const auto sAddr   = reinterpret_cast<uintptr_t>(srcStyle);
    const auto outAddr = reinterpret_cast<uintptr_t>(dstStyle);

    // +0x10: Asset::Name (CString)
    const char* styleName = nullptr;
    (void)SafeReadCStr(sAddr + 0x10, styleName);
    *reinterpret_cast<const char**>(outAddr + 0x10) = CloneCStringPermanent(styleName);

    // +0x18 Hd, +0x20 HdColorBlind, +0x28 Sd, +0x30 SdColorBlind (UIElementFontDefinition*)
    FixedPtrCache<uintptr_t, 4> defCache{};
    constexpr size_t kDefOffsets[4] = {0x18, 0x20, 0x28, 0x30};
    for (size_t off : kDefOffsets) {
        uintptr_t srcDefPtr = 0;
        if (SafeReadPtr(sAddr + off, srcDefPtr) && IsPlausibleUserPtr(srcDefPtr)) {
            void* clonedDef = nullptr;
            if (!defCache.Find(srcDefPtr, clonedDef)) {
                clonedDef = CloneFontDefinitionPermanent(reinterpret_cast<const void*>(srcDefPtr));
                defCache.Insert(srcDefPtr, clonedDef);
            }
            *reinterpret_cast<void**>(outAddr + off) = clonedDef;
        } else {
            *reinterpret_cast<void**>(outAddr + off) = nullptr;
        }
    }

    styleCache.Insert(srcStyle, dstStyle);
    return dstStyle;
}

void FinalizeHarvestedResources(HarvestedHudResources& res) noexcept {
    if (!res.fontPrompt)   res.fontPrompt   = res.fontValue ? res.fontValue : (res.fontSubtitle ? res.fontSubtitle : res.fontFallback);
    if (!res.fontValue)    res.fontValue    = res.fontPrompt ? res.fontPrompt : res.fontFallback;
    if (!res.fontSubtitle) res.fontSubtitle = res.fontValue ? res.fontValue : res.fontFallback;
    if (!res.fontTitle)    res.fontTitle    = res.fontSubtitle ? res.fontSubtitle : res.fontFallback;
    if (!res.fontSmall)    res.fontSmall    = res.fontPrompt ? res.fontPrompt : res.fontFallback;

    // Deep-clone all resolved FontStyles into our permanent heap so they remain 100% valid
    // when UIDrivingAsRacer/UIDrivingAsCop unmounts during crashes, wrecks, busts, or Hideout.
    FixedPtrCache<const void*, 8> styleCache{};
    auto cloneSlot = [&](void*& slot) noexcept {
        if (void* cloned = CloneFontStylePermanent(slot, styleCache)) {
            slot = cloned;
        }
    };
    cloneSlot(res.fontTitle);
    cloneSlot(res.fontSubtitle);
    cloneSlot(res.fontValue);
    cloneSlot(res.fontPrompt);
    cloneSlot(res.fontSmall);
    cloneSlot(res.fontFallback);

    if (!res.textureMappings.empty()) {
        res.textureMappingsArr = AllocFbArray(res.textureMappings.data(), res.textureMappings.size());
    }
}

void* ResolveFontForTier(const HarvestedHudResources& res, uint8_t tier) noexcept {
    switch (tier) {
        case 4:  return res.fontTitle;
        case 3:  return res.fontSubtitle;
        case 2:  return res.fontValue;
        case 1:  return res.fontPrompt;
        case 0:
        default: return res.fontSmall;
    }
}

// ============================================================================
// Self-Contained Native Frostbite 3 Element Builders (Arena-Backed)
// ============================================================================


} // namespace

bool EnsureElementArenaAllocated() noexcept {
    if (g_elementArena != nullptr) {
        return true;
    }
    g_elementArena = static_cast<uint8_t*>(AllocPermanentAligned(kArenaTotalSize, 16));
    if (!g_elementArena) {
        return false;
    }
    g_arenaBegin = reinterpret_cast<uintptr_t>(g_elementArena);
    g_arenaEnd   = g_arenaBegin + kArenaTotalSize;
    return true;
}


namespace {

using ru::frostbite::InitUIElementBase;

inline void InitRaceUIElementPart(uintptr_t addr, RgbColor tint, float alpha, int32_t blendMode = kBlendAlpha) noexcept {
    ru::frostbite::InitRaceUIElementPart(addr, tint.r, tint.g, tint.b, alpha, blendMode);
}

int AllocSlot(ElementKind kind, void*& outDataPtr) noexcept {
    outDataPtr = nullptr;
    const size_t idx = g_slotCount.load(std::memory_order_acquire);
    if (idx >= kMaxUiSlots || !EnsureElementArenaAllocated()) {
        return -1;
    }
    void* ptr = g_elementArena + idx * kArenaStride;
    std::memset(ptr, 0, kArenaStride);
    g_slots[idx].dataPtr = ptr;
    g_slots[idx].liveEntity.store(nullptr, std::memory_order_relaxed);
    g_slots[idx].kind       = kind;
    g_slots[idx].textBuf[0] = '\0';
    g_slotCount.store(idx + 1, std::memory_order_release);
    outDataPtr              = ptr;
    return static_cast<int>(idx);
}

int InitSlotElement(
    std::vector<void*>& layerElems,
    int idx,
    void* ptr,
    const char* name,
    float x,
    float y,
    float w,
    float h,
    bool visible,
    float anchorX,
    float anchorY,
    RgbColor tint,
    float alpha) {
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    (void)name;
    layerElems.push_back(ptr);
    return idx;
}

int BeginRaceSlot(
    ElementKind kind,
    uintptr_t vft,
    const char* name,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible,
    float anchorX,
    float anchorY,
    float rotZDeg,
    int32_t blendMode,
    void*& outPtr) noexcept {
    const int idx = AllocSlot(kind, outPtr);
    if (idx < 0 || !outPtr) {
        return -1;
    }
    const auto addr = reinterpret_cast<uintptr_t>(outPtr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY, rotZDeg);
    InitRaceUIElementPart(addr, tint, alpha, blendMode);
    return idx;
}

int CreateFillElement(
    std::vector<void*>& layerElems,
    const char* name,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    int32_t blendMode = kBlendAlpha) {
    void* ptr = nullptr;
    const int idx = BeginRaceSlot(
        ElementKind::Fill, kVtableRaceUIFillEntityData, name,
        x, y, w, h, tint, alpha, visible, anchorX, anchorY, 0.0f, blendMode, ptr);
    if (idx < 0) {
        return -1;
    }
    return InitSlotElement(layerElems, idx, ptr, name, x, y, w, h, visible, anchorX, anchorY, tint, alpha);
}

int CreateBitmapElement(
    std::vector<void*>& layerElems,
    const char* name,
    const char* textureId,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = false,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    float rotZDeg = 0.0f,
    int32_t blendMode = kBlendAlpha) {
    void* ptr = nullptr;
    const int idx = BeginRaceSlot(
        ElementKind::Bitmap, kVtableRaceUIBitmapEntityData, name,
        x, y, w, h, tint, alpha, visible, anchorX, anchorY, rotZDeg, blendMode, ptr);
    if (idx < 0) {
        return -1;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", textureId ? textureId : "");
    // RaceUIElementBitmapEntityData::TextureId (+0x100): read live by ClientRaceUIElementBitmapEntity::draw
    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(ptr) + 0x100) =
        (s.textBuf[0] != '\0') ? s.textBuf : GetEmptyFbCString();
    return InitSlotElement(layerElems, idx, ptr, name, x, y, w, h, visible, anchorX, anchorY, tint, alpha);
}

// Native RaceUIElementHorizontalThreeSliceEntityData (vft 0x1415C4D88, sizeof 0x130)
// Exact vanilla MenuOverlayBaseWidget header & footer divider rule with 45-deg angled corner wings.
int CreateHorizontalThreeSliceElement(
    std::vector<void*>& layerElems,
    const char* name,
    const char* centerTex,
    int32_t centerOrient,
    const char* leftTex,
    float leftW,
    int32_t leftOrient,
    const char* rightTex,
    float rightW,
    int32_t rightOrient,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.5f,
    float anchorY = 0.0f) {
    void* ptr = nullptr;
    const int idx = BeginRaceSlot(
        ElementKind::HorizThreeSlice, kVtableRaceUIHThreeSliceData, name,
        x, y, w, h, tint, alpha, visible, anchorX, anchorY, 0.0f, kBlendAlpha, ptr);
    if (idx < 0) {
        return -1;
    }
    const char* const emptyStr = GetEmptyFbCString();
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    *reinterpret_cast<const char**>(addr + 0x100) = (centerTex && centerTex[0]) ? centerTex : emptyStr;
    *reinterpret_cast<int32_t*>(addr + 0x108)     = centerOrient;
    *reinterpret_cast<const char**>(addr + 0x110) = (leftTex && leftTex[0]) ? leftTex : emptyStr;
    *reinterpret_cast<float*>(addr + 0x118)       = leftW;
    *reinterpret_cast<int32_t*>(addr + 0x11C)     = leftOrient;
    *reinterpret_cast<const char**>(addr + 0x120) = (rightTex && rightTex[0]) ? rightTex : emptyStr;
    *reinterpret_cast<float*>(addr + 0x128)       = rightW;
    *reinterpret_cast<int32_t*>(addr + 0x12C)     = rightOrient;
    return InitSlotElement(layerElems, idx, ptr, name, x, y, w, h, visible, anchorX, anchorY, tint, alpha);
}

// Native RaceUIElementNineSliceEntityData (vft 0x1415C4DF8, sizeof 0x190)
// Supports both closed symmetrical panels (MapFilterBG / PopupWidget / ButtonText)
// and right-fading vanilla selection highlights (UIMenuButtonBackground with RightWidth = 0.0 on fill)
struct NineSliceSpec {
    const char* center   = "";
    const char* left     = "";
    const char* right    = "";
    const char* top      = "";
    const char* bottom   = "";
    const char* topLeft  = "";
    const char* topRight = "";
    const char* botLeft  = "";
    const char* botRight = "";
    float leftW  = 16.0f;
    float rightW = 16.0f;
    float edgeH  = 16.0f;
};

int CreateNineSliceElement(
    std::vector<void*>& layerElems,
    const char* name,
    const NineSliceSpec& spec,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    int32_t blendMode = kBlendAlpha) {
    void* ptr = nullptr;
    const int idx = BeginRaceSlot(
        ElementKind::NineSlice, kVtableRaceUINineSliceData, name,
        x, y, w, h, tint, alpha, visible, anchorX, anchorY, 0.0f, blendMode, ptr);
    if (idx < 0) {
        return -1;
    }
    const char* const emptyStr = GetEmptyFbCString();
    auto texOrEmpty = [emptyStr](const char* t) noexcept -> const char* {
        return (t && t[0] != '\0') ? t : emptyStr;
    };
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    *reinterpret_cast<const char**>(addr + 0x100) = texOrEmpty(spec.center);
    *reinterpret_cast<int32_t*>(addr + 0x108)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x110) = texOrEmpty(spec.left);
    *reinterpret_cast<float*>(addr + 0x118)       = spec.leftW;
    *reinterpret_cast<int32_t*>(addr + 0x11C)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x120) = texOrEmpty(spec.right);
    *reinterpret_cast<float*>(addr + 0x128)       = spec.rightW;
    *reinterpret_cast<int32_t*>(addr + 0x12C)     = kTexOrientFlipHorizontal;
    *reinterpret_cast<const char**>(addr + 0x130) = texOrEmpty(spec.top);
    *reinterpret_cast<float*>(addr + 0x138)       = spec.edgeH;
    *reinterpret_cast<int32_t*>(addr + 0x13C)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x140) = texOrEmpty(spec.bottom);
    *reinterpret_cast<float*>(addr + 0x148)       = spec.edgeH;
    *reinterpret_cast<int32_t*>(addr + 0x14C)     = kTexOrientFlipVertical;
    *reinterpret_cast<const char**>(addr + 0x150) = texOrEmpty(spec.topLeft);
    *reinterpret_cast<int32_t*>(addr + 0x158)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x160) = texOrEmpty(spec.topRight);
    *reinterpret_cast<int32_t*>(addr + 0x168)     = kTexOrientFlipHorizontal;
    *reinterpret_cast<const char**>(addr + 0x170) = texOrEmpty(spec.botLeft);
    *reinterpret_cast<int32_t*>(addr + 0x178)     = kTexOrientFlipVertical;
    *reinterpret_cast<const char**>(addr + 0x180) = texOrEmpty(spec.botRight);
    *reinterpret_cast<int32_t*>(addr + 0x188)     = kTexOrientFlipBoth;
    return InitSlotElement(layerElems, idx, ptr, name, x, y, w, h, visible, anchorX, anchorY, tint, alpha);
}

// Preset NineSlice specs verified byte-for-byte from shipped NFS Rivals EBX
// Exact UI/Core/Input/ButtonText OBJ[1] textBg NineSlice (16x16 slices -> 7px transparent bleed, 42px H = 28px visible pill)
constexpr NineSliceSpec kSpecPillFill = {
    "frontend_fill_center", "frontend_fill_left", "frontend_fill_left",
    "frontend_fill_top", "frontend_fill_top",
    "frontend_fill_corner", "frontend_fill_corner",
    "frontend_fill_corner", "frontend_fill_corner",
    16.0f, 16.0f, 16.0f,
};
// Exact UIMenuButtonBackground right-fading frosted selection highlight specs.
// NOTE: RightWidth = 0.0 on fill_bg (OBJ[6]) so frontend_fill_center_fade stretches smoothly to right edge.
constexpr NineSliceSpec kSpecFadeFill = {
    "frontend_fill_center_fade", "frontend_fill_left", "",
    "frontend_fill_top_fade", "frontend_fill_top_fade",
    "frontend_fill_corner", "",
    "frontend_fill_corner", "",
    16.0f, 0.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeLine = {
    "", "frontend_line_left", "",
    "frontend_line_top_fade", "frontend_line_top_fade",
    "frontend_line_corner", "",
    "frontend_line_corner", "",
    16.0f, 16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeShadow = {
    "", "frontend_shadow_left", "",
    "frontend_shadow_top_fade", "frontend_shadow_top_fade",
    "frontend_shadow_corner", "",
    "frontend_shadow_corner", "",
    16.0f, 16.0f, 16.0f,
};

// Creates an exact vanilla UIMenuButtonBackground 5-layer right-fading chromatic panel:
// shadow + fill + additive R/G/B outlines.
RivalsChromaticPanelSlots CreateRivalsChromaticPanel(
    std::vector<void*>& layerElems,
    const char* prefix,
    float ox,
    float oy,
    float w,
    float h,
    RgbColor fillTint,
    float fillAlpha,
    float outlineAlpha,
    float shadowAlpha,
    bool visible,
    float ax = 0.0f,
    float ay = 0.0f) {
    RivalsChromaticPanelSlots p{};
    char nm[32]{};

    const float bx = ox + (2.0f * ax - 1.0f) * kNineSliceBleed;
    const float by = oy + (2.0f * ay - 1.0f) * kNineSliceBleed;
    const float bw = w + 2.0f * kNineSliceBleed;
    const float bh = h + 2.0f * kNineSliceBleed;

    std::snprintf(nm, sizeof(nm), "%s_sh", prefix);
    p.shadow = CreateNineSliceElement(
        layerElems, nm, kSpecFadeShadow, bx, by, bw, bh, kColorBlack, shadowAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_bg", prefix);
    p.bg = CreateNineSliceElement(
        layerElems, nm, kSpecFadeFill, bx, by, bw, bh, fillTint, fillAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_lr", prefix);
    p.lineR = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorRedChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    std::snprintf(nm, sizeof(nm), "%s_lg", prefix);
    p.lineG = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorGreenChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    std::snprintf(nm, sizeof(nm), "%s_lb", prefix);
    p.lineB = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorBlueChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    return p;
}

int CreateTextElement(
    std::vector<void*>& layerElems,
    const HarvestedHudResources& res,
    uint8_t fontTier,
    const char* name,
    const char* initialText,
    float x,
    float y,
    float w,
    float h,
    int32_t hAlign,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    bool squashable = false) {
    void* fontStyle = ResolveFontForTier(res, fontTier);
    if (!fontStyle) {
        return -1; // Never instantiate a TextField with a null FontStyle.
    }
    void* ptr = nullptr;
    const uintptr_t vft = squashable ? kVtableRaceUISquashTextData : kVtableRaceUITextFieldData;
    const int idx = BeginRaceSlot(
        ElementKind::TextField, vft, name,
        x, y, w, h, tint, alpha, visible, anchorX, anchorY, 0.0f, kBlendAlpha, ptr);
    if (idx < 0) {
        return -1;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    s.fontTier = fontTier;
    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", initialText ? initialText : "");

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    // RaceUIElementTextFieldBaseEntityData (+0x100..+0x112) & RaceUIElementTextFieldEntityData (+0x120)
    *reinterpret_cast<void**>(addr + 0x100)       = fontStyle;
    *reinterpret_cast<int32_t*>(addr + 0x108)     = kAlignCenter; // VerticalAlignment
    *reinterpret_cast<int32_t*>(addr + 0x10C)     = hAlign;       // HorizontalAlignment
    *reinterpret_cast<uint8_t*>(addr + 0x110)     = 0;            // Multiline
    *reinterpret_cast<uint8_t*>(addr + 0x111)     = 0;            // Wordwrap
    *reinterpret_cast<uint8_t*>(addr + 0x112)     = 1;            // ApplyTintToEffects
    *reinterpret_cast<const char**>(addr + 0x120) = s.textBuf;
    return InitSlotElement(layerElems, idx, ptr, name, x, y, w, h, visible, anchorX, anchorY, tint, alpha);
}

int CreateLetterBoxElement(
    std::vector<void*>& layerElems,
    const char* name) {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::LetterBox, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, kVtableRaceUILetterBoxData, s.nameBuf, 0.0f, 0.0f, 1920.0f, 804.0f, false, 0.5f, 0.5f);
    // LetterBox reads UIElementEntityData::Color (+0x50..+0x60) directly -> dark cinema bars
    *reinterpret_cast<float*>(addr + 0x50)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x54)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x58)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x60)   = 0.94f;
    *reinterpret_cast<float*>(addr + 0xD0)   = 0.0f; // PortionToDraw
    *reinterpret_cast<uint8_t*>(addr + 0xD4) = 0;    // DrawSides
    return InitSlotElement(layerElems, idx, ptr, name, 0.0f, 0.0f, 1920.0f, 804.0f, false, 0.5f, 0.5f, kColorBlack, 1.0f);
}

struct FillDesc {
    int*        slot;
    const char* name;
    float       x, y, w, h;
    RgbColor    tint;
    float       alpha;
    bool        visible = true;
    float       ax = 0.0f;
    float       ay = 0.0f;
    int32_t     blend = kBlendAlpha;
};

struct BitmapDesc {
    int*        slot;
    const char* name;
    const char* tex;
    float       x, y, w, h;
    RgbColor    tint;
    float       alpha;
    bool        visible = true;
    float       ax = 0.0f;
    float       ay = 0.0f;
    float       rot = 0.0f;
    int32_t     blend = kBlendAlpha;
};

struct TextDesc {
    int*        slot;
    uint8_t     tier;
    const char* name;
    const char* text;
    float       x, y, w, h;
    int32_t     align;
    RgbColor    tint;
    float       alpha;
    bool        visible = true;
    float       ax = 0.0f;
    float       ay = 0.0f;
    bool        squash = false;
};

void EmitFills(std::vector<void*>& elems, const FillDesc* descs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        *d.slot = CreateFillElement(elems, d.name, d.x, d.y, d.w, d.h, d.tint, d.alpha, d.visible, d.ax, d.ay, d.blend);
    }
}

void EmitBitmaps(std::vector<void*>& elems, const BitmapDesc* descs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        *d.slot = CreateBitmapElement(elems, d.name, d.tex, d.x, d.y, d.w, d.h, d.tint, d.alpha, d.visible, d.ax, d.ay, d.rot, d.blend);
    }
}

void EmitTexts(std::vector<void*>& elems, const HarvestedHudResources& res, const TextDesc* descs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const auto& d = descs[i];
        *d.slot = CreateTextElement(elems, res, d.tier, d.name, d.text, d.x, d.y, d.w, d.h, d.align, d.tint, d.alpha, d.visible, d.ax, d.ay, d.squash);
    }
}

void* CreateLayerData(const char* layerName, const std::vector<void*>& elems) noexcept {
    void* layer = AllocPermanentAligned(0x68, 16);
    if (!layer) {
        return nullptr;
    }
    constexpr uintptr_t vft = kVtableUIElementLayerEntityData;

    const char* const emptyStr = GetEmptyFbCString();
    const auto addr = reinterpret_cast<uintptr_t>(layer);
    *reinterpret_cast<uintptr_t*>(addr + 0x00)   = vft;
    PinDataContainerRefCount(layer);
    *reinterpret_cast<uint32_t*>(addr + 0x10)    = 0x02000000U;
    *reinterpret_cast<const char**>(addr + 0x18) = (layerName && layerName[0] != '\0') ? layerName : emptyStr;
    void** elemArr = elems.empty() ? nullptr : AllocFbArray(elems.data(), elems.size());
    *reinterpret_cast<void***>(addr + 0x20)      =
        elemArr ? elemArr : static_cast<void**>(GetEmptyFbArray());
    *reinterpret_cast<void**>(addr + 0x28)       = GetEmptyFbArray(); // CustomInclusionCritera (NEVER nullptr)
    *reinterpret_cast<uint32_t*>(addr + 0x30)    = 0x01010101U;       // SP, MP, Win32, Xenon
    *reinterpret_cast<uint32_t*>(addr + 0x34)    = 0x01010101U;       // Ps3, Gen4a, Gen4b, SD
    *reinterpret_cast<uint8_t*>(addr + 0x38)     = 1;                 // HD
    *reinterpret_cast<const char**>(addr + 0x50) = emptyStr;
    *reinterpret_cast<const char**>(addr + 0x58) = emptyStr;
    *reinterpret_cast<uint8_t*>(addr + 0x60)     = 1;                 // Visible
    return layer;
}

// Updates resident FontStyle* & TextureMappings* pointers if HUD compartment reloaded (Racer <-> Cop switch)
void RefreshBlueprintResources(const HarvestedHudResources& res) noexcept {
    if (!g_layout.built) {
        return;
    }
    g_layout.hasMenuTextures      = res.hasMenuTextures;
    g_layout.hasEasyDriveTextures = res.hasEasyDriveTextures;
    g_layout.has360ButtonIcons    = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons     = res.hasPcButtonIcons;
    if (g_layout.rootWidgetData && res.textureMappingsArr) {
        *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(g_layout.rootWidgetData) + 0x28) = res.textureMappingsArr;
    }
    const size_t slotCount = g_slotCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < slotCount && i < kMaxUiSlots; ++i) {
        if (g_slots[i].kind == ElementKind::TextField && g_slots[i].dataPtr) {
            if (void* f = ResolveFontForTier(res, g_slots[i].fontTier); f != nullptr) {
                *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(g_slots[i].dataPtr) + 0x100) = f;
            }
        }
    }
}

void* BuildOrUpdatePhotoModeRootBlueprint(const HarvestedHudResources& res) {
    if (g_layout.built && g_layout.rootBlueprint != nullptr) {
        RefreshBlueprintResources(res);
        return g_layout.rootBlueprint;
    }

    if (!EnsureElementArenaAllocated()) {
        return nullptr;
    }
    g_slotCount.store(0, std::memory_order_release);
    g_layout.hasMenuTextures      = res.hasMenuTextures;
    g_layout.hasEasyDriveTextures = res.hasEasyDriveTextures;
    g_layout.has360ButtonIcons    = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons     = res.hasPcButtonIcons;

    // Layer 1: Composition Guides + ALL Background Scrims (behind Layers 2-4)
    std::vector<void*> layer1Elems;
    g_layout.letterBox = CreateLetterBoxElement(layer1Elems, "pm_letterbox");
    const FillDesc kLayer1Fills[] = {
        {&g_layout.gridLines[0], "pm_grid_v1", 0.0f, 0.0f,    2.0f, 1080.0f, kColorWhite, 0.34f, false, 1.0f / 3.0f, 0.5f},
        {&g_layout.gridLines[1], "pm_grid_v2", 0.0f, 0.0f,    2.0f, 1080.0f, kColorWhite, 0.34f, false, 2.0f / 3.0f, 0.5f},
        {&g_layout.gridLines[2], "pm_grid_h1", 0.0f, 0.0f, 1920.0f,    2.0f, kColorWhite, 0.34f, false, 0.5f, 1.0f / 3.0f},
        {&g_layout.gridLines[3], "pm_grid_h2", 0.0f, 0.0f, 1920.0f,    2.0f, kColorWhite, 0.34f, false, 0.5f, 2.0f / 3.0f},
    };
    EmitFills(layer1Elems, kLayer1Fills, std::size(kLayer1Fills));

    const BitmapDesc kLayer1Scrims[] = {
        {&g_layout.headerFade,     "pm_hdr_fade",  "fader",                     0.0f, 0.0f, 3840.0f,  196.0f, kColorBlack, 0.50f, true, 0.5f, 0.0f,   0.0f},
        {&g_layout.footerFade,     "pm_ftr_fade",  "fader",                     0.0f, 0.0f, 3840.0f,  168.0f, kColorBlack, 0.50f, true, 0.5f, 1.0f, 180.0f},
        {&g_layout.drawerLeftFade, "pm_drw_lfade", "frontend_fill_center_fade", 0.0f, 0.0f, 1040.0f, 1080.0f, kColorBlack, 0.50f, true, 0.0f, 0.0f,   0.0f},
    };
    EmitBitmaps(layer1Elems, kLayer1Scrims, std::size(kLayer1Scrims));
    void* layer1 = CreateLayerData("PM_Layer_Guides_Scrims", layer1Elems);

    // Layer 2: Header, Paginator, Dual-Axis Optical Compass, Status & Reticle
    std::vector<void*> layer2Elems;
    g_layout.headerRule = CreateHorizontalThreeSliceElement(
        layer2Elems, "pm_hdr_rule",
        "HeaderSection", kTexOrientNormal,
        "HeaderEnd", 104.0f, kTexOrientNormal,
        "HeaderEnd", 104.0f, kTexOrientFlipHorizontal,
        0.0f, 68.0f, 1784.0f, 104.0f, kColorWhite, 0.50f, true, 0.5f, 0.0f);
    g_layout.headerRuleFall = CreateFillElement(
        layer2Elems, "pm_hdr_divf", 0.0f, 158.0f, 1728.0f, 1.0f, kColorWhite, 0.50f, false, 0.5f, 0.0f);
    g_layout.headerTitle = CreateTextElement(
        layer2Elems, res, 4, "pm_hdr_title", kTabBreadcrumbTitles[0],
        kMarginX, 72.0f, 420.0f, 48.0f, kAlignLeft, kColorWhite, 1.00f, true, 0.0f, 0.0f, true);

    g_layout.headerLbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_lb_bg", kSpecPillFill,
        kMarginX - kNineSliceBleed, 114.0f, 78.0f + 2.0f * kNineSliceBleed, 42.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerLbText = CreateTextElement(
        layer2Elems, res, 1, "pm_hdr_lb_tx", "Page Up",
        kMarginX + 2.0f, 118.0f, 74.0f, 32.0f, kAlignCenter, kColorBlack, 1.00f, true, 0.0f, 0.0f, true);
    g_layout.headerLbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_lb_ic", "ID_CONTROL_ID_BUTTON_LEFT_1",
        kMarginX, 122.57f, 40.0f, 22.86f, kColorWhite, 1.00f, false, 0.0f, 0.0f);

    for (size_t t = 0; t < static_cast<size_t>(PhotoModeTab::Count); ++t) {
        char nm[24]{};
        std::snprintf(nm, sizeof(nm), "pm_tpip_%zu", t);
        g_layout.headerTabPips[t] = CreateBitmapElement(
            layer2Elems, nm, "TabSquare",
            238.0f + static_cast<float>(t) * 30.0f, 122.0f, 24.0f, 24.0f,
            kColorWhite, 0.50f, true, 0.0f, 0.0f);
    }
    g_layout.headerTabHi = CreateBitmapElement(
        layer2Elems, "pm_tpip_hi", "TabBox",
        238.0f, 122.0f, 24.0f, 24.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerRbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_rb_bg", kSpecPillFill,
        378.0f - kNineSliceBleed, 114.0f, 100.0f + 2.0f * kNineSliceBleed, 42.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerRbText = CreateTextElement(
        layer2Elems, res, 1, "pm_hdr_rb_tx", "Page Down",
        378.0f + 2.0f, 118.0f, 96.0f, 32.0f, kAlignCenter, kColorBlack, 1.00f, true, 0.0f, 0.0f, true);
    g_layout.headerRbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_rb_ic", "ID_CONTROL_ID_BUTTON_RIGHT_1",
        328.0f, 122.57f, 40.0f, 22.86f, kColorWhite, 1.00f, false, 0.0f, 0.0f);

    const BitmapDesc kCompassBgs[] = {
        {&g_layout.compassBackdrop,      "pm_cmp_bg",  "reward_line", 0.0f, kCompassTopY,           740.0f, 90.0f, kColorBlack,    0.44f, true,  0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.compassTopRule,       "pm_cmp_tr",  "reward_line", 0.0f, kCompassTopY,           640.0f,  1.0f, kColorWhite,    0.22f, true,  0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.compassBotRule,       "pm_cmp_br",  "reward_line", 0.0f, kCompassTopY + 89.0f,   640.0f,  1.0f, kColorWhite,    0.22f, true,  0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.compassFocalFlash,    "pm_cmp_ffl", "reward_line", 0.0f, kCompassTopY + 2.0f,    560.0f, 41.0f, kColorIceFrost, 0.0f,  false, 0.5f, 0.0f, 0.0f, kBlendAdditive},
        {&g_layout.compassApertureFlash, "pm_cmp_afl", "reward_line", 0.0f, kCompassSpineY + 2.0f,  560.0f, 41.0f, kColorIceFrost, 0.0f,  false, 0.5f, 0.0f, 0.0f, kBlendAdditive},
    };
    EmitBitmaps(layer2Elems, kCompassBgs, std::size(kCompassBgs));

    const FillDesc kCompassGlows[] = {
        {&g_layout.compassFocalGlow,    "pm_cmp_fgl", 0.0f, kCompassTopY + 5.0f,    38.0f, 22.0f, kColorIceFrost, 0.24f, true, 0.5f, 0.0f},
        {&g_layout.compassApertureGlow, "pm_cmp_agl", 0.0f, kCompassSpineY + 18.0f, 40.0f, 22.0f, kColorIceFrost, 0.24f, true, 0.5f, 0.0f},
    };
    EmitFills(layer2Elems, kCompassGlows, std::size(kCompassGlows));

    g_layout.compassSpine = CreateBitmapElement(
        layer2Elems, "pm_cmp_spn", "reward_line",
        0.0f, kCompassSpineY, 508.0f, 2.0f, kColorWhite, 0.55f, true, 0.5f, 0.0f, 0.0f);

    const FillDesc kCompassIris[] = {
        {&g_layout.compassIrisBar,      "pm_cmp_irs", 0.0f, kCompassSpineY,        240.0f, 3.0f, kColorIceFrost, 0.88f, true, 0.5f, 0.0f},
        {&g_layout.compassIrisLeftCap,  "pm_cmp_ilc", 0.0f, kCompassSpineY - 3.0f,   2.0f, 9.0f, kColorWhite,    0.90f, true, 0.5f, 0.0f},
        {&g_layout.compassIrisRightCap, "pm_cmp_irc", 0.0f, kCompassSpineY - 3.0f,   2.0f, 9.0f, kColorWhite,    0.90f, true, 0.5f, 0.0f},
    };
    EmitFills(layer2Elems, kCompassIris, std::size(kCompassIris));

    const TextDesc kCompassLabels[] = {
        {&g_layout.compassFocalUnit,    0, "pm_cmp_fu",  "mm",     -278.0f, kCompassTopY + 5.0f,    36.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.45f, true, 0.5f, 0.0f, false},
        {&g_layout.compassApertureUnit, 0, "pm_cmp_au",  "f/",     -278.0f, kCompassSpineY + 18.0f, 36.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.45f, true, 0.5f, 0.0f, false},
        {&g_layout.compassFocusText,    0, "pm_cmp_foc", "AF 4.2m",-302.0f, kCompassSpineY - 11.0f, 84.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.62f, true, 0.5f, 0.0f, true},
        {&g_layout.compassEvText,       0, "pm_cmp_ev",  "0.0 EV",  302.0f, kCompassSpineY - 11.0f, 84.0f, 22.0f, kAlignLeft,  kColorSoftWhite, 0.52f, true, 0.5f, 0.0f, true},
    };
    EmitTexts(layer2Elems, res, kCompassLabels, std::size(kCompassLabels));

    // Upper Scale: 11 real 35mm prime ticks & numerals
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        const float relX  = static_cast<float>(i - 5) * kCompassFocalPitch;
        const bool major  = kPrimeIsMajor[i];
        const float tickH = major ? 9.0f : 5.0f;
        const float tickW = major ? 2.0f : 1.0f;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_ptick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_plbl_%d", i);
        g_layout.compassPrimeTicks[i] = CreateFillElement(
            layer2Elems, nTick, relX, kCompassSpineY - tickH, tickW, tickH, kColorWhite, 0.40f, true, 0.5f, 0.0f);
        g_layout.compassPrimeLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kPrimeLabels[i],
            relX, kCompassTopY + 5.0f, 44.0f, 22.0f, kAlignCenter, kColorWhite, 0.40f, true, 0.5f, 0.0f);
    }

    // Lower Scale: 9 physical f-stop ticks & numerals
    for (int i = 0; i < kApertureCount; ++i) {
        const float relX  = static_cast<float>(i - 4) * kCompassAperturePitch;
        const bool major  = kApertureIsMajor[i];
        const float tickH = major ? 8.0f : 5.0f;
        const float tickW = major ? 2.0f : 1.0f;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_atick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_albl_%d", i);
        g_layout.compassApertureTicks[i] = CreateFillElement(
            layer2Elems, nTick, relX, kCompassSpineY + 3.0f, tickW, tickH, kColorWhite, 0.40f, true, 0.5f, 0.0f);
        g_layout.compassApertureLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kApertureLabels[i],
            relX, kCompassSpineY + 18.0f, 48.0f, 22.0f, kAlignCenter, kColorWhite, 0.40f, true, 0.5f, 0.0f);
    }

    const BitmapDesc kCompassNeedles[] = {
        {&g_layout.compassFocalNeedle,    "pm_cmp_fnd", "arrow", 0.0f, kCompassSpineY - 14.0f, 12.0f, 12.0f, kColorWhite, 1.00f, true, 0.5f, 0.0f, -90.0f},
        {&g_layout.compassApertureNeedle, "pm_cmp_and", "arrow", 0.0f, kCompassSpineY + 4.0f,  12.0f, 12.0f, kColorWhite, 1.00f, true, 0.5f, 0.0f,  90.0f},
    };
    EmitBitmaps(layer2Elems, kCompassNeedles, std::size(kCompassNeedles));

    const TextDesc kStatusTexts[] = {
        {&g_layout.statusModeText,  3, "pm_st_md", "ORBIT CAMERA", -kProfileRightMarginX,  74.0f, 360.0f, 36.0f, kAlignRight, kColorWhite,  1.00f, true, 1.0f, 0.0f, false},
        {&g_layout.statusStateText, 1, "pm_st_tx", "PAUSED",       -kProfileRightMarginX, 112.0f, 360.0f, 28.0f, kAlignRight, kColorGoldSp, 1.00f, true, 1.0f, 0.0f, false},
    };
    EmitTexts(layer2Elems, res, kStatusTexts, std::size(kStatusTexts));

    const FillDesc kReticleFills[] = {
        {&g_layout.reticleCorners[0], "pm_ret_tl_h", -30.50f, -23.25f, 11.0f, 1.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[1], "pm_ret_tl_v", -35.25f, -17.75f,  1.5f, 9.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[2], "pm_ret_tr_h",  30.50f, -23.25f, 11.0f, 1.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[3], "pm_ret_tr_v",  35.25f, -17.75f,  1.5f, 9.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[4], "pm_ret_bl_h", -30.50f,  23.25f, 11.0f, 1.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[5], "pm_ret_bl_v", -35.25f,  17.75f,  1.5f, 9.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[6], "pm_ret_br_h",  30.50f,  23.25f, 11.0f, 1.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCorners[7], "pm_ret_br_v",  35.25f,  17.75f,  1.5f, 9.5f, kColorWhite,     0.40f, true, 0.5f, 0.5f},
        {&g_layout.reticleCenterDot,  "pm_ret_dot",    0.00f,   0.00f,  2.0f, 2.0f, kColorWhite,     0.55f, true, 0.5f, 0.5f},
        {&g_layout.horizonRef[0],     "pm_hor_rl",   -50.0f,    0.0f,  12.0f, 1.5f, kColorWhite,     0.34f, true, 0.5f, 0.5f},
        {&g_layout.horizonRef[1],     "pm_hor_rr",    50.0f,    0.0f,  12.0f, 1.5f, kColorWhite,     0.34f, true, 0.5f, 0.5f},
        {&g_layout.horizonBars[0],    "pm_hor_bl",     0.0f,    0.0f,  20.0f, 1.5f, kColorLevelLock, 0.78f, true, 0.5f, 0.5f},
        {&g_layout.horizonBars[1],    "pm_hor_br",     0.0f,    0.0f,  20.0f, 1.5f, kColorLevelLock, 0.78f, true, 0.5f, 0.5f},
    };
    EmitFills(layer2Elems, kReticleFills, std::size(kReticleFills));

    void* layer2 = CreateLayerData("PM_Layer_Header_Compass", layer2Elems);

    // Layer 3: Borderless Left Settings List
    std::vector<void*> layer3Elems;
    g_layout.drawerSel = CreateRivalsChromaticPanel(
        layer3Elems, "pm_dsel",
        kListX, kListFirstRowY, kListW, kListRowH,
        kColorIceFrost, 0.50f, 1.00f, 0.75f, true, 0.0f, 0.0f);
    g_layout.drawerSelFlash = CreateNineSliceElement(
        layer3Elems, "pm_dsel_fl", kSpecFadeFill,
        kListX - kNineSliceBleed, kListFirstRowY - kNineSliceBleed,
        kListW + 2.0f * kNineSliceBleed, kListRowH + 2.0f * kNineSliceBleed,
        kColorWhite, 0.0f, false, 0.0f, 0.0f, kBlendAlpha);
    g_layout.drawerSelLabel = CreateTextElement(
        layer3Elems, res, 4, "pm_dsel_lbl", "",
        kListLabelX, kListFirstRowY - 2.0f, kListLabelW, kListRowH,
        kAlignLeft, kColorWhite, 1.00f, false, 0.0f, 0.0f, true);

    const BitmapDesc kSelArrows[] = {
        {&g_layout.drawerSelLeftArrow,  "pm_sarr_l", "arrow", kListLeftArrowX,  kListFirstRowY + 20.0f, 24.0f, 24.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f,   0.0f},
        {&g_layout.drawerSelRightArrow, "pm_sarr_r", "arrow", kListRightArrowX, kListFirstRowY + 20.0f, 24.0f, 24.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f, 180.0f},
    };
    EmitBitmaps(layer3Elems, kSelArrows, std::size(kSelArrows));

    const FillDesc kSelSliderFills[] = {
        {&g_layout.drawerSelSliderTrack,    "pm_strk", kListValueX,                       kListFirstRowY + 28.0f, kListValueW, 8.0f,  kColorWhite, 0.25f, false, 0.0f, 0.0f},
        {&g_layout.drawerSelSliderFill,     "pm_sfil", kListValueX,                       kListFirstRowY + 28.0f, 112.0f,      8.0f,  kColorWhite, 1.00f, false, 0.0f, 0.0f},
        {&g_layout.drawerSelSliderZeroTick, "pm_szro", kListValueX + kListValueW * 0.5f - 1.0f, kListFirstRowY + 26.0f, 2.0f, 12.0f, kColorWhite, 0.72f, false, 0.0f, 0.0f},
    };
    EmitFills(layer3Elems, kSelSliderFills, std::size(kSelSliderFills));

    g_layout.drawerSelSliderVal = CreateTextElement(
        layer3Elems, res, 1, "pm_sval", "",
        kListSliderValX, kListFirstRowY, kListSliderValW, kListRowH,
        kAlignLeft, kColorWhite, 0.96f, false, 0.0f, 0.0f, true);

    const char* scrollTex = res.hasEasyDriveTextures ? "WhiteArrow" : "NavArrow";
    const float scrollW   = res.hasEasyDriveTextures ? 32.0f : 12.0f;
    const float scrollH   = res.hasEasyDriveTextures ? 32.0f : 24.0f;
    const BitmapDesc kScrollArrows[] = {
        {&g_layout.drawerScrollUp,   "pm_scr_up", scrollTex, kListX + kListW * 0.5f - scrollW * 0.5f, kListFirstRowY - scrollH - 4.0f,                      scrollW, scrollH, kColorWhite, 1.00f, false, 0.0f, 0.0f, -90.0f},
        {&g_layout.drawerScrollDown, "pm_scr_dn", scrollTex, kListX + kListW * 0.5f - scrollW * 0.5f, kListFirstRowY + 8.0f * kListRowPitch + kListRowH + 8.0f, scrollW, scrollH, kColorWhite, 1.00f, false, 0.0f, 0.0f,  90.0f},
    };
    EmitBitmaps(layer3Elems, kScrollArrows, std::size(kScrollArrows));

    for (int r = 0; r < PhotoModeUiViewModel::kMaxVisibleRows; ++r) {
        const float ry = kListFirstRowY + static_cast<float>(r) * kListRowPitch;
        char nLbl[32]{}, nVal[32]{}, nLck[32]{};
        std::snprintf(nLbl, sizeof(nLbl), "pm_rlbl_%d", r);
        std::snprintf(nVal, sizeof(nVal), "pm_rval_%d", r);
        std::snprintf(nLck, sizeof(nLck), "pm_rlck_%d", r);

        auto& slot    = g_layout.drawerRows[r];
        slot.label    = CreateTextElement(layer3Elems, res, 3, nLbl, "", kListLabelX, ry, kListLabelW, kListRowH, kAlignLeft, kColorWhite, 0.50f, false, 0.0f, 0.0f, true);
        slot.value    = CreateTextElement(layer3Elems, res, 3, nVal, "", kListValueX, ry, kListValueW, kListRowH, kAlignCenter, kColorWhite, 0.50f, false, 0.0f, 0.0f, true);
        slot.lockIcon = CreateBitmapElement(layer3Elems, nLck, "item_locked", kListValueX - 32.0f, ry + 21.0f, 22.0f, 22.0f, kColorWhite, 0.30f, false, 0.0f, 0.0f);
    }

    void* layer3 = CreateLayerData("PM_Layer_Drawer", layer3Elems);

    // Layer 4: Footer, Prompts, Toast Banner & Shutter Flash
    std::vector<void*> layer4Elems;
    g_layout.footerRule = CreateHorizontalThreeSliceElement(
        layer4Elems, "pm_ftr_rule",
        "HeaderSection", kTexOrientFlipVertical,
        "HeaderEnd", 104.0f, kTexOrientFlipVertical,
        "HeaderEnd", 104.0f, kTexOrientFlipBoth,
        0.0f, -68.0f, 1784.0f, 104.0f, kColorWhite, 0.50f, true, 0.5f, 1.0f);
    g_layout.footerRuleFall = CreateFillElement(
        layer4Elems, "pm_ftr_divf", 0.0f, -158.0f, 1728.0f, 1.0f, kColorWhite, 0.50f, false, 0.5f, 1.0f);

    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        char nKBg[32]{}, nKTxt[32]{}, nKIco[32]{}, nLbl[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_pkbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_pktx_%d", i);
        std::snprintf(nKIco, sizeof(nKIco), "pm_pkic_%d", i);
        std::snprintf(nLbl,  sizeof(nLbl),  "pm_plb_%d",  i);

        g_layout.promptKeyBg[i] = CreateNineSliceElement(
            layer4Elems, nKBg, kSpecPillFill,
            kMarginX - kNineSliceBleed, -100.0f, 42.0f, 42.0f, kColorWhite, 0.75f, false, 0.0f, 1.0f);
        g_layout.promptKeyText[i] = CreateTextElement(
            layer4Elems, res, 1, nKTxt, "",
            kMarginX + 2.0f, -106.0f, 24.0f, 32.0f, kAlignCenter, kColorBlack, 0.75f, false, 0.0f, 1.0f, true);
        g_layout.promptKeyIcon[i] = CreateBitmapElement(
            layer4Elems, nKIco, "ID_CONTROL_ID_BUTTON_PRIMARY",
            kMarginX, -102.0f, 40.0f, 40.0f, kColorWhite, 0.75f, false, 0.0f, 1.0f);
        g_layout.promptLabelText[i] = CreateTextElement(
            layer4Elems, res, 1, nLbl, "",
            kMarginX + 48.0f, -106.0f, 150.0f, 32.0f, kAlignLeft, kColorWhite, 0.75f, false, 0.0f, 1.0f);
    }

    constexpr float kToastY = 176.0f;
    const BitmapDesc kToastBitmaps[] = {
        {&g_layout.toastBg,        "pm_tst_bg",  "reward_line",      0.0f, kToastY,         820.0f, 56.0f, kColorBlack, 0.52f, false, 0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.toastTopShadow, "pm_tst_tsh", "reward_line_blur", 0.0f, kToastY - 4.0f,  820.0f,  8.0f, kColorBlack, 0.28f, false, 0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.toastBotShadow, "pm_tst_bsh", "reward_line_blur", 0.0f, kToastY + 52.0f, 820.0f,  8.0f, kColorBlack, 0.28f, false, 0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.toastTopLine,   "pm_tst_tln", "reward_line",      0.0f, kToastY,         860.0f,  2.0f, kColorWhite, 0.45f, false, 0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.toastBotLine,   "pm_tst_bln", "reward_line",      0.0f, kToastY + 54.0f, 860.0f,  2.0f, kColorWhite, 0.45f, false, 0.5f, 0.0f, 0.0f, kBlendAlpha},
        {&g_layout.toastFlash,     "pm_tst_fl",  "reward_line",      0.0f, kToastY,         920.0f, 56.0f, kColorWhite, 0.0f,  false, 0.5f, 0.0f, 0.0f, kBlendAdditive},
    };
    EmitBitmaps(layer4Elems, kToastBitmaps, std::size(kToastBitmaps));

    g_layout.toastText = CreateTextElement(
        layer4Elems, res, 3, "pm_tst_tx", "",
        0.0f, kToastY + 2.0f, 780.0f, 52.0f, kAlignCenter, kColorWhite, 1.00f, false, 0.5f, 0.0f);
    g_layout.shutterFlash = CreateFillElement(
        layer4Elems, "pm_shutter", 0.0f, 0.0f, 3840.0f, 2160.0f, kColorWhite, 0.0f, false, 0.5f, 0.5f);

    void* layer4 = CreateLayerData("PM_Layer_Footer", layer4Elems);

    // ------------------------------------------------------------------------
    // Root RaceUIWidgetEntityData + UIWidgetBlueprint
    // ------------------------------------------------------------------------
    void* rootWidget = AllocPermanentAligned(0xB0, 16);
    void* rootBp     = AllocPermanentAligned(0x48, 16);
    if (!rootWidget || !rootBp || !layer1 || !layer2 || !layer3 || !layer4) {
        return nullptr;
    }

    void* allLayers[4]{layer1, layer2, layer3, layer4};
    constexpr uintptr_t widgetVft = kVtableRaceUIWidgetEntityData;
    constexpr uintptr_t bpVft     = kVtableUIWidgetBlueprint;

    const char* const emptyStr = GetEmptyFbCString();
    const auto wAddr = reinterpret_cast<uintptr_t>(rootWidget);
    *reinterpret_cast<uintptr_t*>(wAddr + 0x00)   = widgetVft;
    PinDataContainerRefCount(rootWidget);
    *reinterpret_cast<uint32_t*>(wAddr + 0x10)    = 0x02000000U;
    *reinterpret_cast<float*>(wAddr + 0x18)       = 1920.0f;
    *reinterpret_cast<float*>(wAddr + 0x1C)       = 1080.0f;
    void** layerArr = AllocFbArray(allLayers, 4);
    *reinterpret_cast<void***>(wAddr + 0x20)      = layerArr ? layerArr : static_cast<void**>(GetEmptyFbArray());
    *reinterpret_cast<void**>(wAddr + 0x28)       = res.textureMappingsArr ? res.textureMappingsArr : GetEmptyFbArray();
    *reinterpret_cast<void**>(wAddr + 0x30)       = GetEmptyFbArray(); // Components
    *reinterpret_cast<const char**>(wAddr + 0x48) = emptyStr;
    *reinterpret_cast<const char**>(wAddr + 0x50) = emptyStr;
    *reinterpret_cast<void**>(wAddr + 0x58)       = GetEmptyFbArray(); // InputEvents
    *reinterpret_cast<uint8_t*>(wAddr + 0x60)     = 1;    // Visible
    *reinterpret_cast<float*>(wAddr + 0x68)       = 1.0f; // WidgetAlpha
    *reinterpret_cast<float*>(wAddr + 0x70)       = 1.0f; // WidgetTint
    *reinterpret_cast<float*>(wAddr + 0x74)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0x78)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0xA0)       = 1.0f; // WidgetScale
    *reinterpret_cast<float*>(wAddr + 0xA4)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0xA8)       = 1.0f;

    const auto bAddr = reinterpret_cast<uintptr_t>(rootBp);
    *reinterpret_cast<uintptr_t*>(bAddr + 0x00)   = bpVft;
    PinDataContainerRefCount(rootBp);
    *reinterpret_cast<const char**>(bAddr + 0x10) = kPhotoModeBlueprintName;
    *reinterpret_cast<void**>(bAddr + 0x18)       = GetEmptyFbArray(); // PropertyConnections
    *reinterpret_cast<void**>(bAddr + 0x20)       = GetEmptyFbArray(); // LinkConnections
    *reinterpret_cast<void**>(bAddr + 0x28)       = nullptr;           // Interface
    *reinterpret_cast<void**>(bAddr + 0x38)       = GetEmptyFbArray(); // EventConnections
    *reinterpret_cast<void**>(bAddr + 0x40)       = rootWidget;

    g_layout.rootWidgetData = rootWidget;
    g_layout.rootBlueprint  = rootBp;
    g_layout.built          = true;

    log::Debug(
        "PhotoModeUi: built PhotoModeRootWidget blueprint (%zu/%zu slots, menuTex=%s, easyDriveTex=%s, 360icons=%s, pcIcons=%s).",
        g_slotCount.load(std::memory_order_acquire),
        kMaxUiSlots,
        res.hasMenuTextures ? "yes" : "no",
        res.hasEasyDriveTextures ? "yes" : "no",
        res.has360ButtonIcons ? "yes" : "no",
        res.hasPcButtonIcons ? "yes" : "no");
    return rootBp;
}


// ============================================================================
// Blueprint Injection into RacerHUD & CopHUD (100% Driving Residency)
// ============================================================================
// Persistent Freedrive Blueprint Injection (UI/Flow/Logic/FadePrefab) &
// Driving HUD Resource Harvesting (RacerHUD / CopHUD)
// ============================================================================

void ReflectObjectTypeInfoSeh(
    uintptr_t objAddr,
    uintptr_t vftAddr,
    size_t& outTotalSize,
    const char*& outTypeName) noexcept {
    outTotalSize = 0;
    outTypeName  = nullptr;
    uintptr_t getTypeFnAddr = 0;
    if (!IsPlausibleUserPtr(objAddr) || !SafeReadPtr(vftAddr, getTypeFnAddr) || !IsPlausibleUserPtr(getTypeFnAddr)) {
        return;
    }
    using FnGetType = const void*(__fastcall*)(const void*);
    const void* typeInfo = nullptr;
    __try {
        typeInfo = reinterpret_cast<FnGetType>(getTypeFnAddr)(reinterpret_cast<const void*>(objAddr));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    uintptr_t infoDataAddr = 0;
    if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(typeInfo)) ||
        !SafeReadPtr(reinterpret_cast<uintptr_t>(typeInfo), infoDataAddr) ||
        !IsPlausibleUserPtr(infoDataAddr)) {
        return;
    }
    uint16_t totalSize = 0;
    __try {
        totalSize = *reinterpret_cast<const uint16_t*>(infoDataAddr + 0x0A);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        totalSize = 0;
    }
    if (totalSize >= 0x28U && totalSize <= 0x200U) {
        outTotalSize = static_cast<size_t>(totalSize);
    }
    (void)SafeReadCStr(infoDataAddr + 0x00, outTypeName);
}

void PatchFadePrefabBlueprint(uintptr_t bpAddr) {
    {
        ru::SrwExclusiveLock bpLock(g_blueprintLock);

        uintptr_t liveObjectsArr = 0;
        (void)SafeReadPtr(bpAddr + 0x40, liveObjectsArr);

        const auto it = g_patchedFadeBlueprints->find(bpAddr);
        const bool alreadyPatched =
            (it != g_patchedFadeBlueprints->end() && liveObjectsArr != 0 && it->second == liveObjectsArr);

        void* const* origObjects = nullptr;
        const size_t objCount = ReadFbArraySpan<void*>(bpAddr + 0x40, origObjects);
        if (objCount == 0 || !origObjects) {
            return;
        }

        constexpr uintptr_t screenRenderVft = kVtableUIScreenRenderEntityData;

        const void* fadeScreenData = nullptr;
        const void* existingPhotoScreen = g_photoModeScreenDataPersistent.load(std::memory_order_acquire);
        bool alreadyHasPhotoScreen = false;
        for (size_t i = 0; i < objCount; ++i) {
            if (!origObjects[i]) {
                continue;
            }
            if (origObjects[i] == existingPhotoScreen) {
                alreadyHasPhotoScreen = true;
                continue;
            }
            const auto objAddr = reinterpret_cast<uintptr_t>(origObjects[i]);
            uintptr_t vft = 0;
            uintptr_t childBp = 0;
            const char* childName = nullptr;
            if (SafeReadPtr(objAddr, vft) && vft == screenRenderVft &&
                SafeReadPtr(objAddr + 0x18, childBp) && IsPlausibleUserPtr(childBp) &&
                SafeReadCStr(childBp + 0x10, childName) && childName) {
                if (std::strcmp(childName, kPhotoModeBlueprintName) == 0) {
                    alreadyHasPhotoScreen = true;
                    g_photoModeScreenDataPersistent.store(origObjects[i], std::memory_order_release);
                } else if (!fadeScreenData) {
                    fadeScreenData = origObjects[i];
                }
            }
        }

        if (alreadyPatched || alreadyHasPhotoScreen) {
            (*g_patchedFadeBlueprints)[bpAddr] = liveObjectsArr;
            return;
        }
        if (!fadeScreenData) {
            return;
        }

        // Clone UIScreenRenderEntityData (0x100) + ScreenData (RaceUIScreenData 0x40 / UICppScreenData 0x28,
        // LayoutWithSafeZone = 0) with ZERO EventConnections targeting it: stays dormant (m_enabled=0,
        // mScreen=nullptr) during Freedrive load and is enabled once RacerHUD/CopHUD finishes harvesting
        // fonts & texture mappings, then persists untouched across crashes, wrecks, busts, and Hideout visits.
        void* photoScreenData = CloneDataContainer(fadeScreenData, 0x100);
        if (!photoScreenData) {
            return;
        }
        const auto psAddr = reinterpret_cast<uintptr_t>(photoScreenData);
        uintptr_t origCppScreenData = 0;
        size_t clonedScreenDataSize = 0;
        bool clonedIsRaceScreenData = false;
        if (SafeReadPtr(psAddr + 0x90, origCppScreenData) && IsPlausibleUserPtr(origCppScreenData)) {
            uintptr_t screenDataVft = 0;
            (void)SafeReadPtr(origCppScreenData, screenDataVft);

            size_t reflectedSize = 0;
            const char* reflectedName = nullptr;
            ReflectObjectTypeInfoSeh(origCppScreenData, screenDataVft, reflectedSize, reflectedName);

            const bool isRaceScreenData =
                (screenDataVft == kVtableRaceUIScreenData) ||
                (reflectedName != nullptr && std::strcmp(reflectedName, "RaceUIScreenData") == 0);
            size_t screenDataSize = reflectedSize;
            if (screenDataSize < 0x28U) {
                screenDataSize = isRaceScreenData ? 0x40U : 0x28U;
            }
            if (isRaceScreenData && screenDataSize < 0x40U) {
                screenDataSize = 0x40U;
            }
            clonedScreenDataSize   = screenDataSize;
            clonedIsRaceScreenData = isRaceScreenData;

            if (void* clonedCppScreen = CloneDataContainer(reinterpret_cast<const void*>(origCppScreenData), screenDataSize)) {
                const auto csAddr = reinterpret_cast<uintptr_t>(clonedCppScreen);
                const char* screenName = nullptr;
                (void)SafeReadCStr(origCppScreenData + 0x10, screenName);
                *reinterpret_cast<const char**>(csAddr + 0x10) = CloneCStringPermanent(screenName);
                *reinterpret_cast<uint8_t*>(csAddr + 0x27) = 0; // LayoutWithSafeZone = false
                if (isRaceScreenData) {
                    *reinterpret_cast<float*>(csAddr + 0x30) = 0.5f;
                    *reinterpret_cast<float*>(csAddr + 0x34) = 0.5f;
                    *reinterpret_cast<float*>(csAddr + 0x38) = 0.0f;
                    *reinterpret_cast<float*>(csAddr + 0x3C) = 0.0f;
                }
                *reinterpret_cast<void**>(psAddr + 0x90) = clonedCppScreen;
            }
        }
        if (g_layout.built && g_layout.rootBlueprint != nullptr) {
            *reinterpret_cast<void**>(psAddr + 0x18) = g_layout.rootBlueprint;
        }

        *reinterpret_cast<uint8_t*>(psAddr + 0x74) = 0;               // Excluded = false
        *reinterpret_cast<float*>(psAddr + 0x98)   = 1.0f;            // Scale = 1.0
        *reinterpret_cast<int32_t*>(psAddr + 0x9C) = kProjDefault;    // ProjectionMode = Default (2D)
        *reinterpret_cast<int32_t*>(psAddr + 0xA0) = kPassAboveFlash; // RenderPass = AboveFlash
        *reinterpret_cast<int32_t*>(psAddr + 0xA8) = 0;               // RenderToRootView = 0
        *reinterpret_cast<uint8_t*>(psAddr + 0xF8) = 0;               // UseGameViewProjection = false
        *reinterpret_cast<uint8_t*>(psAddr + 0xF9) = 0;               // EnableDepthCulling = false
        *reinterpret_cast<uint8_t*>(psAddr + 0xFA) = 0;               // CenterScreen = false

        void* const emptyArr = GetEmptyFbArray();
        *reinterpret_cast<void**>(psAddr + 0xB0) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xB8) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xC0) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xC8) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xD0) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xD8) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xE0) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xE8) = emptyArr;
        *reinterpret_cast<void**>(psAddr + 0xF0) = emptyArr;

        std::vector<void*> newObjects(origObjects, origObjects + objCount);
        newObjects.push_back(photoScreenData);
        if (void** newObjArr = AllocFbArray(newObjects.data(), newObjects.size())) {
            WriteFieldSafe<void**>(bpAddr + 0x40, newObjArr);
        }

        g_photoModeScreenDataPersistent.store(photoScreenData, std::memory_order_release);

        uintptr_t postObjectsArr = 0;
        if (SafeReadPtr(bpAddr + 0x40, postObjectsArr) && postObjectsArr != 0) {
            (*g_patchedFadeBlueprints)[bpAddr] = postObjectsArr;
        }

        log::Debug(
            "PhotoModeUi: injected PhotoModeRootWidget into UI/Flow/Logic/FadePrefab (screenData=0x%zX, raceScreen=%d).",
            clonedScreenDataSize,
            clonedIsRaceScreenData ? 1 : 0);
    }
}

void HarvestDrivingHudBlueprint(uintptr_t bpAddr, bool isCopHud) {
    void* const* origObjects = nullptr;
    const size_t objCount = ReadFbArraySpan<void*>(bpAddr + 0x40, origObjects);
    if (objCount == 0 || !origObjects) {
        return;
    }

    constexpr uintptr_t screenRenderVft = kVtableUIScreenRenderEntityData;

    const void* hudScreenData = nullptr;
    uintptr_t hudWidgetBp     = 0;
    for (size_t i = 0; i < objCount; ++i) {
        if (!origObjects[i]) {
            continue;
        }
        const auto objAddr = reinterpret_cast<uintptr_t>(origObjects[i]);
        uintptr_t vft      = 0;
        uintptr_t childBp  = 0;
        const char* childName = nullptr;
        if (SafeReadPtr(objAddr, vft) && vft == screenRenderVft &&
            SafeReadPtr(objAddr + 0x18, childBp) && IsPlausibleUserPtr(childBp) &&
            SafeReadCStr(childBp + 0x10, childName) && childName) {
            if (MatchSuffixIgnoreCase(childName, "RacerHudRootWidget") ||
                MatchSuffixIgnoreCase(childName, "CopHudRootWidget")) {
                hudScreenData = origObjects[i];
                hudWidgetBp   = childBp;
                break;
            }
        }
    }
    if (!hudScreenData || hudWidgetBp == 0) {
        return;
    }

    g_currentHudIsCop.store(isCopHud, std::memory_order_release);
    if (isCopHud) {
        g_copHudScreenData.store(hudScreenData, std::memory_order_release);
    } else {
        g_racerHudScreenData.store(hudScreenData, std::memory_order_release);
    }

    // If our persistent Freedrive PhotoMode screen is ALREADY created & live in VRAM (with DxTexture::addRef()
    // on all 38 atlases and permanently deep-cloned UIElementFontStyles), skip re-harvesting on crash recovery
    // or Cop/Racer re-stream so live UI slots are never mutated concurrently with rendering.
    if (g_persistentScreenReady.load(std::memory_order_acquire) &&
        g_hasFullHarvestedResources.load(std::memory_order_acquire)) {
        return;
    }

    // Harvest resident fonts & TextureMappings from RacerHudRootWidget / CopHudRootWidget
    HarvestVtables vfts{};
    vfts.widgetRef  = kVtableWidgetRefEntityData;
    vfts.textField  = kVtableRaceUITextFieldData;
    vfts.squashText = kVtableRaceUISquashTextData;
    vfts.scrollText = kVtableRaceUIScrollTextData;
    vfts.dynText    = kVtableRaceUIDynTextData;
    vfts.truncText  = kVtableRaceUITruncTextData;

    HarvestedHudResources res{};
    // Feed permanently resident UI/StaticBundle FrontEndTitle (45pt) & FrontEndSubtitle (32pt) if harvested
    void* staticTitleFont    = nullptr;
    void* staticSubtitleFont = nullptr;
    {
        ru::SrwSharedLock lock(g_blueprintLock);
        staticTitleFont    = g_cachedFrontEndTitleFont;
        staticSubtitleFont = g_cachedFrontEndSubtitleFont;
    }
    auto isCachedFontLive = [](void* fontPtr, const char* expectedSubstr) noexcept -> bool {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(fontPtr);
        if (!IsPlausibleUserPtr(addr)) {
            return false;
        }
        uintptr_t vtbl = 0;
        const char* fontName = nullptr;
        return SafeReadPtr(addr, vtbl) && IsPlausibleUserPtr(vtbl) &&
               SafeReadCStr(addr + 0x10, fontName) && fontName &&
               ContainsIgnoreCase(fontName, expectedSubstr);
    };

    if (staticTitleFont) {
        if (isCachedFontLive(staticTitleFont, "FrontEndTitle")) {
            ConsiderHarvestedFont(staticTitleFont, "FrontEndTitle", res);
        } else {
            ru::SrwExclusiveLock lock(g_blueprintLock);
            if (g_cachedFrontEndTitleFont == staticTitleFont) {
                g_cachedFrontEndTitleFont = nullptr;
            }
        }
    }
    if (staticSubtitleFont) {
        if (isCachedFontLive(staticSubtitleFont, "FrontEndSubtitle")) {
            ConsiderHarvestedFont(staticSubtitleFont, "FrontEndSubtitle", res);
        } else {
            ru::SrwExclusiveLock lock(g_blueprintLock);
            if (g_cachedFrontEndSubtitleFont == staticSubtitleFont) {
                g_cachedFrontEndSubtitleFont = nullptr;
            }
        }
    }

    std::unordered_set<uintptr_t> visited;
    std::unordered_set<uintptr_t> seenMappings;
    HarvestHudResourcesRecursive(hudWidgetBp, vfts, 0, visited, seenMappings, res);
    FinalizeHarvestedResources(res);

    void* photoModeBp = nullptr;
    {
        ru::SrwExclusiveLock lock(g_blueprintLock);
        LockScreenState();
        photoModeBp = BuildOrUpdatePhotoModeRootBlueprint(res);
        UnlockScreenState();
    }
    if (!photoModeBp) {
        return;
    }

    if (const void* persistentData = g_photoModeScreenDataPersistent.load(std::memory_order_acquire)) {
        WriteFieldSafe<void*>(reinterpret_cast<uintptr_t>(persistentData) + 0x18, photoModeBp);
    }
    g_hasFullHarvestedResources.store(true, std::memory_order_release);

    log::Debug(
        "PhotoModeUi: harvested %s resources into persistent PhotoModeRootWidget (mappings=%zu, menuTex=%s, 360=%s, pc=%s, clonedFonts=yes).",
        isCopHud ? "UI/Hud/Cop/CopHUD" : "UI/Hud/Racer/RacerHUD",
        res.textureMappings.size(),
        res.hasMenuTextures ? "yes" : "no",
        res.has360ButtonIcons ? "yes" : "no",
        res.hasPcButtonIcons ? "yes" : "no");
}

void TryHarvestStaticBundleFonts(uintptr_t bpAddr) noexcept {
    if (!IsPlausibleUserPtr(bpAddr)) {
        return;
    }
    uintptr_t bpVft = 0;
    if (!SafeReadPtr(bpAddr, bpVft)) {
        return;
    }
    if (bpVft != kVtableUIWidgetBlueprint) {
        return;
    }

    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
        return;
    }

    HarvestVtables vfts{};
    vfts.textField  = kVtableRaceUITextFieldData;
    vfts.squashText = kVtableRaceUISquashTextData;
    vfts.scrollText = kVtableRaceUIScrollTextData;
    vfts.dynText    = kVtableRaceUIDynTextData;
    vfts.truncText  = kVtableRaceUITruncTextData;

    void* foundTitle    = nullptr;
    void* foundSubtitle = nullptr;
    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        void* const* elems = nullptr;
        const size_t elemCount = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(layers[li]) + 0x20, elems);
        for (size_t ei = 0; ei < elemCount; ++ei) {
            if (!elems[ei]) {
                continue;
            }
            const auto elemAddr = reinterpret_cast<uintptr_t>(elems[ei]);
            uintptr_t elemVft = 0;
            if (!SafeReadPtr(elemAddr, elemVft) || !vfts.IsTextFieldBase(elemVft)) {
                continue;
            }
            uintptr_t fontPtr = 0;
            const char* fontName = nullptr;
            if (SafeReadPtr(elemAddr + 0x100, fontPtr) && IsPlausibleUserPtr(fontPtr) &&
                SafeReadCStr(fontPtr + 0x10, fontName) && fontName) {
                if (!foundTitle && ContainsIgnoreCase(fontName, "FrontEndTitle")) {
                    foundTitle = reinterpret_cast<void*>(fontPtr);
                } else if (!foundSubtitle && ContainsIgnoreCase(fontName, "FrontEndSubtitle")) {
                    foundSubtitle = reinterpret_cast<void*>(fontPtr);
                }
            }
        }
    }

    if (foundTitle || foundSubtitle) {
        ru::SrwExclusiveLock lock(g_blueprintLock);
        if (foundTitle && !g_cachedFrontEndTitleFont) {
            g_cachedFrontEndTitleFont = foundTitle;
        }
        if (foundSubtitle && !g_cachedFrontEndSubtitleFont) {
            g_cachedFrontEndSubtitleFont = foundSubtitle;
        }
    }
}


} // namespace

void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName) {
    ru::hooks::ScopedActiveCall<int32_t> activeCall(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) || !dataBusPtr || !rawAssetName) {
        return;
    }
    if (MatchSuffixIgnoreCase(rawAssetName, "UI/Flow/Logic/FadePrefab")) {
        PatchFadePrefabBlueprint(reinterpret_cast<uintptr_t>(dataBusPtr));
        return;
    }

    const bool isRacerHud = MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Racer/RacerHUD");
    const bool isCopHud   = !isRacerHud && MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Cop/CopHUD");
    if (isRacerHud || isCopHud) {
        HarvestDrivingHudBlueprint(reinterpret_cast<uintptr_t>(dataBusPtr), isCopHud);
        return;
    }

    // Opportunistically cache permanently resident UI/StaticBundle FrontEndTitle (45pt) & FrontEndSubtitle (32pt)
    if (ContainsIgnoreCase(rawAssetName, "CriticalPopup") ||
        ContainsIgnoreCase(rawAssetName, "MenuOverlay") ||
        ContainsIgnoreCase(rawAssetName, "UIMenuSelector") ||
        ContainsIgnoreCase(rawAssetName, "UIMenuSlider")) {
        bool needFonts = false;
        {
            ru::SrwSharedLock lock(g_blueprintLock);
            needFonts = (!g_cachedFrontEndTitleFont || !g_cachedFrontEndSubtitleFont);
        }
        if (needFonts) {
            TryHarvestStaticBundleFonts(reinterpret_cast<uintptr_t>(dataBusPtr));
        }
    }
}


} // namespace ru::photomode::detail
