// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeLutLoader.h"

#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

namespace ru::photomode {
namespace {

struct ShippedLutDesc {
    const char* displayName;
    const char* assetPath;
};

// All 20 shipped Redview County 3D LUTs verified in Data\Win32\Levels\HP2\HP2.toc & HP2.sb.
constexpr std::array<ShippedLutDesc, kShippedLutCount> kShippedLuts = {{
    {"Coastal Midday",     "levels/hp2/lighting/ves_costal/lut_costal_midday"},
    {"Coastal Night",      "levels/hp2/lighting/ves_costal/lut_costal_night"},
    {"Coastal Sunrise",    "levels/hp2/lighting/ves_costal/lut_costal_sunrise"},
    {"Coastal Sunset",     "levels/hp2/lighting/ves_costal/lut_costal_sunset"},
    {"Coastal Dawn",       "levels/hp2/lighting/ves_costal/lut_costal_twilightdawn"},
    {"Coastal Storm Dusk", "levels/hp2/lighting/ves_costal/lut_costal_twilightdusk_strom"},
    {"Desert Morning",     "levels/hp2/lighting/ves_desert/lut_desert_morning"},
    {"Desert Midday",      "levels/hp2/lighting/ves_desert/lut_desert_midday"},
    {"Desert Evening",     "levels/hp2/lighting/ves_desert/lut_desert_evening"},
    {"Desert Sunrise",     "levels/hp2/lighting/ves_desert/lut_desert_sunrise"},
    {"Desert Sunset",      "levels/hp2/lighting/ves_desert/lut_desert_sunset"},
    {"Desert Dusk",        "levels/hp2/lighting/ves_desert/lut_desert_twilightdusk"},
    {"Desert Night",       "levels/hp2/lighting/ves_desert/lut_desert_night"},
    {"Forest Midday",      "levels/hp2/lighting/ves_forest/lut_forest_midday"},
    {"Forest Night",       "levels/hp2/lighting/ves_forest/lut_forest_night"},
    {"Mountain Morning",   "levels/hp2/lighting/ves_mountain/lut_mountain_morning"},
    {"Mountain Midday",    "levels/hp2/lighting/ves_mountain/lut_mountain_midday"},
    {"Mountain Evening",   "levels/hp2/lighting/ves_mountain/lut_mountain_evening"},
    {"Mountain Sunrise",   "levels/hp2/lighting/ves_mountain/lut_mountain_sunrise"},
    {"Mountain Dusk",      "levels/hp2/lighting/ves_mountain/lut_mountain_twilightdusk"},
}};

struct alignas(16) SentinelLutKey {
    uint64_t magic;
    uint32_t slotIndex;
    uint32_t reserved;
};

constexpr uint64_t kSentinelMagic = 0x52554C5554334430ULL; // "RULUT3D0"

SentinelLutKey g_sentinelKeys[kShippedLutCount] = {
    {kSentinelMagic,  0, 0}, {kSentinelMagic,  1, 0}, {kSentinelMagic,  2, 0}, {kSentinelMagic,  3, 0},
    {kSentinelMagic,  4, 0}, {kSentinelMagic,  5, 0}, {kSentinelMagic,  6, 0}, {kSentinelMagic,  7, 0},
    {kSentinelMagic,  8, 0}, {kSentinelMagic,  9, 0}, {kSentinelMagic, 10, 0}, {kSentinelMagic, 11, 0},
    {kSentinelMagic, 12, 0}, {kSentinelMagic, 13, 0}, {kSentinelMagic, 14, 0}, {kSentinelMagic, 15, 0},
    {kSentinelMagic, 16, 0}, {kSentinelMagic, 17, 0}, {kSentinelMagic, 18, 0}, {kSentinelMagic, 19, 0},
};

SRWLOCK g_lutLoaderLock = SRWLOCK_INIT;
std::atomic<bool> g_loadAttempted{false};
std::atomic<int>  g_loadedCount{0};
std::atomic<const uint8_t*> g_lutPixels[kShippedLutCount]{};
uint8_t* g_lutSlab = nullptr;

// ---------------------------------------------------------------------------
// File, Path & Endian Helpers
// ---------------------------------------------------------------------------

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedHandle() noexcept { Reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    ScopedHandle& operator=(ScopedHandle&& o) noexcept {
        if (this != &o) { Reset(); h = o.h; o.h = INVALID_HANDLE_VALUE; }
        return *this;
    }
    void Reset() noexcept {
        if (Valid()) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    }
    bool Valid() const noexcept { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

ScopedHandle OpenReadOnlyFile(const std::wstring& path, DWORD flags = FILE_ATTRIBUTE_NORMAL) noexcept {
    return ScopedHandle(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, flags, nullptr));
}

bool ReadFileSlice(HANDLE h, uint64_t offset, size_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    if (size == 0u) {
        return true;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        out.clear();
        return false;
    }
    size_t gotTotal = 0u;
    while (gotTotal < size) {
        const DWORD chunk = static_cast<DWORD>((std::min)(size - gotTotal, size_t{16u * 1024u * 1024u}));
        DWORD got = 0u;
        if (!ReadFile(h, out.data() + gotTotal, chunk, &got, nullptr) || got == 0u) {
            out.clear();
            return false;
        }
        gotTotal += got;
    }
    return true;
}

bool ReadEntireFile(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    ScopedHandle fh = OpenReadOnlyFile(path, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN);
    LARGE_INTEGER fileSize{};
    if (!fh.Valid() || !GetFileSizeEx(fh.h, &fileSize) ||
        fileSize.QuadPart <= 0 || fileSize.QuadPart > (64LL * 1024 * 1024)) {
        return false;
    }
    return ReadFileSlice(fh.h, 0ULL, static_cast<size_t>(fileSize.QuadPart), out);
}

bool DirectoryExistsW(const std::wstring& path) noexcept {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u);
}

bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) noexcept {
               return std::towlower(static_cast<wint_t>(x)) == std::towlower(static_cast<wint_t>(y));
           });
}

std::wstring ResolveCustomDataPathArg(const std::wstring& gameRoot) {
    const wchar_t* p = GetCommandLineW();
    if (!p || *p == L'\0') return {};

    auto nextTok = [&p](std::wstring& out) -> bool {
        out.clear();
        while (*p == L' ' || *p == L'\t') ++p;
        if (*p == L'\0') return false;
        bool inQuotes = false;
        while (*p != L'\0') {
            const wchar_t ch = *p++;
            if (ch == L'"') inQuotes = !inQuotes;
            else if (!inQuotes && (ch == L' ' || ch == L'\t')) break;
            else out.push_back(ch);
        }
        return true;
    };

    std::wstring tok;
    std::wstring found;
    (void)nextTok(tok); // skip executable token
    while (nextTok(tok)) {
        if (EqualsIgnoreCaseWide(tok, L"-dataPath")) {
            std::wstring val;
            if (nextTok(val) && !val.empty()) found = std::move(val);
        } else if (tok.size() > 10u && EqualsIgnoreCaseWide(std::wstring_view(tok.data(), 10u), L"-dataPath=")) {
            found.assign(tok.substr(10u));
        }
    }
    while (!found.empty() && (found.back() == L'\\' || found.back() == L'/')) found.pop_back();
    if (found.empty()) return {};

    const bool isAbs = found.size() >= 2u && (found[1] == L':' || found[0] == L'\\' || found[0] == L'/');
    std::wstring resolved = isAbs ? std::move(found) : (gameRoot + L"\\" + found);
    while (!resolved.empty() && (resolved.back() == L'\\' || resolved.back() == L'/')) resolved.pop_back();
    return DirectoryExistsW(resolved) ? resolved : std::wstring{};
}

template <typename T>
inline T ReadLE(const uint8_t* p) noexcept {
    T v{};
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t ReadBE32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  | static_cast<uint32_t>(p[3]);
}

inline uint16_t ReadBE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

// ---------------------------------------------------------------------------
// Minimal Frostbite 3 DbObject Binary Cursor
// ---------------------------------------------------------------------------

struct ByteCursor {
    const uint8_t* data = nullptr;
    size_t size = 0u;
    size_t pos  = 0u;

    bool Has(size_t n) const noexcept { return n <= size && pos <= size - n; }

    bool ReadU8(uint8_t& out) noexcept {
        if (!Has(1u)) return false;
        out = data[pos++];
        return true;
    }

    bool ReadULEB128(uint64_t& out) noexcept {
        out = 0u;
        for (unsigned shift = 0u; shift < 63u; shift += 7u) {
            uint8_t b = 0u;
            if (!ReadU8(b)) return false;
            out |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0u) return true;
        }
        return false;
    }

    bool ReadCString(std::string_view& out) noexcept {
        const size_t start = pos;
        while (pos < size && data[pos] != 0u) ++pos;
        if (pos >= size) return false;
        out = std::string_view(reinterpret_cast<const char*>(data + start), pos - start);
        ++pos;
        return true;
    }

    bool Skip(size_t n) noexcept {
        if (!Has(n)) return false;
        pos += n;
        return true;
    }

    bool ReadBytes(void* dst, size_t n) noexcept {
        if (!Has(n)) return false;
        std::memcpy(dst, data + pos, n);
        pos += n;
        return true;
    }
};

struct DbFieldHeader {
    uint8_t tag = 0u;
    std::string_view name;
};

bool ReadDbFieldHeader(ByteCursor& c, DbFieldHeader& hdr) noexcept {
    uint8_t b = 0u;
    if (!c.ReadU8(b)) return false;
    hdr.tag  = static_cast<uint8_t>(b & 0x1Fu);
    hdr.name = {};
    if (hdr.tag == 0u) return true;
    return ((b & 0x80u) != 0u) || c.ReadCString(hdr.name);
}

bool SkipDbValue(ByteCursor& c, uint8_t tag) noexcept {
    switch (tag) {
        case 0: return true;
        case 1: case 2: case 7: case 19: {
            uint64_t len = 0u;
            return c.ReadULEB128(len) && len <= c.size && c.Skip(static_cast<size_t>(len));
        }
        case 6:  return c.Skip(1u);
        case 8:  return c.Skip(4u);
        case 9:  return c.Skip(8u);
        case 10: return c.Skip(4u);
        case 11: return c.Skip(8u);
        case 15: return c.Skip(16u);
        case 16: return c.Skip(20u);
        default: return false;
    }
}

bool ReadDbStringValue(ByteCursor& c, std::string_view& out) noexcept {
    uint64_t len = 0u;
    if (!c.ReadULEB128(len) || !c.Has(static_cast<size_t>(len))) return false;
    const size_t n = static_cast<size_t>(len);
    size_t strLen = n;
    while (strLen > 0u && c.data[c.pos + strLen - 1u] == 0u) --strLen;
    out = std::string_view(reinterpret_cast<const char*>(c.data + c.pos), strLen);
    c.pos += n;
    return true;
}

bool ReadDbIntValue(ByteCursor& c, uint8_t tag, uint64_t& out) noexcept {
    if (tag == 8u && c.Has(4u)) { out = ReadLE<uint32_t>(c.data + c.pos); c.pos += 4u; return true; }
    if (tag == 9u && c.Has(8u)) { out = ReadLE<uint64_t>(c.data + c.pos); c.pos += 8u; return true; }
    return false;
}

// Walks every field inside a length-prefixed DbObject (tag == 2); invokes fn(hdr, cursor) -> bool.
// If fn returns false without consuming the field value, SkipDbValue advances past it.
template <typename Fn>
bool ForEachDbObjectField(ByteCursor& c, Fn&& fn) {
    uint64_t objLen = 0u;
    if (!c.ReadULEB128(objLen) || !c.Has(static_cast<size_t>(objLen))) return false;
    const size_t objEnd = c.pos + static_cast<size_t>(objLen);
    while (c.pos < objEnd) {
        DbFieldHeader fld{};
        if (!ReadDbFieldHeader(c, fld)) return false;
        if (fld.tag == 0u) break;
        const size_t before = c.pos;
        if (!fn(fld, c)) {
            if (c.pos != before || !SkipDbValue(c, fld.tag)) return false;
        }
    }
    c.pos = objEnd;
    return true;
}

// Walks every DbObject element (tag == 2) inside a length-prefixed DbList (tag == 1).
template <typename Fn>
bool ForEachDbListObject(ByteCursor& c, Fn&& onObj) {
    uint64_t listLen = 0u;
    if (!c.ReadULEB128(listLen) || !c.Has(static_cast<size_t>(listLen))) return false;
    const size_t listEnd = c.pos + static_cast<size_t>(listLen);
    while (c.pos < listEnd) {
        DbFieldHeader item{};
        if (!ReadDbFieldHeader(c, item)) return false;
        if (item.tag == 0u) break;
        if (item.tag != 2u) {
            if (!SkipDbValue(c, item.tag)) return false;
            continue;
        }
        if (!onObj(c)) return false;
    }
    c.pos = listEnd;
    return true;
}

// ---------------------------------------------------------------------------
// Bounds-Checked LZ4 + Frostbite CAS Block Reader
// ---------------------------------------------------------------------------

bool DecompressLz4Block(const uint8_t* src, size_t srcSize, std::vector<uint8_t>& dst, size_t expectedOut) {
    if (expectedOut == 0u || expectedOut > (16u * 1024u * 1024u)) return false;
    const size_t dstStart = dst.size();
    dst.reserve(dstStart + expectedOut);
    size_t i = 0u;
    auto readExt = [&](size_t& len, size_t limit) noexcept -> bool {
        while (true) {
            if (i >= srcSize) return false;
            const uint8_t b = src[i++];
            if (b > limit - len) return false;
            len += b;
            if (b != 255u) return true;
        }
    };
    while (i < srcSize) {
        const uint8_t token = src[i++];
        const size_t remLit = expectedOut - (dst.size() - dstStart);
        size_t litLen = static_cast<size_t>(token >> 4);
        if (litLen > remLit || (litLen == 15u && !readExt(litLen, remLit))) return false;
        if (litLen > srcSize - i || litLen > remLit) return false;
        dst.insert(dst.end(), src + i, src + i + litLen);
        i += litLen;
        if (i >= srcSize) break;
        if (srcSize - i < 2u) return false;
        const size_t offset = static_cast<size_t>(src[i]) | (static_cast<size_t>(src[i + 1u]) << 8);
        i += 2u;
        const size_t produced = dst.size() - dstStart;
        if (offset == 0u || offset > produced) return false;
        const size_t remMatch = expectedOut - produced;
        size_t matchLen = static_cast<size_t>(token & 0x0Fu) + 4u;
        if (matchLen > remMatch || ((token & 0x0Fu) == 15u && !readExt(matchLen, remMatch))) return false;
        const size_t matchPos = dst.size() - offset;
        for (size_t j = 0u; j < matchLen; ++j) dst.push_back(dst[matchPos + j]);
    }
    return (dst.size() - dstStart) == expectedOut;
}

bool DecompressCasBlocks(const uint8_t* raw, size_t rawSize, std::vector<uint8_t>& out, size_t maxAllowed) {
    out.clear();
    size_t pos = 0u;
    while (pos < rawSize) {
        if (rawSize - pos < 8u) return false;
        const uint32_t uncompSize = ReadBE32(raw + pos);
        const uint16_t compType   = ReadBE16(raw + pos + 4u);
        const uint16_t compSize   = ReadBE16(raw + pos + 6u);
        pos += 8u;
        if (uncompSize > maxAllowed || out.size() > maxAllowed - uncompSize) return false;

        const uint8_t codec = static_cast<uint8_t>((compType >> 8) & 0x7Fu);
        if (codec == 0x00u) {
            if (uncompSize > rawSize - pos) return false;
            out.insert(out.end(), raw + pos, raw + pos + uncompSize);
            pos += uncompSize;
        } else if (codec == 0x09u) {
            if (compSize > rawSize - pos || !DecompressLz4Block(raw + pos, compSize, out, uncompSize)) return false;
            pos += compSize;
        } else {
            ru::log::Warn("PhotoModeLutLoader: unsupported CAS codec 0x%02X (compType=0x%04X).",
                          static_cast<unsigned>(codec), static_cast<unsigned>(compType));
            return false;
        }
    }
    return !out.empty();
}

// ---------------------------------------------------------------------------
// HP2.toc / HP2.sb / cas.cat Resolution
// ---------------------------------------------------------------------------

using Sha1 = std::array<uint8_t, 20>;
using Guid = std::array<uint8_t, 16>;

struct TocBundleEntry {
    std::string id;
    uint64_t offset = 0u;
    uint64_t size   = 0u;
};

struct BundleChunkEntry {
    Guid id{};
    Sha1 sha1{};
};

struct CasLoc {
    bool     valid  = false;
    uint32_t tier   = 0u;
    uint32_t offset = 0u;
    uint32_t size   = 0u;
    uint32_t casIdx = 0u;
};

struct PendingLutRecord {
    bool foundInBundle = false;
    Sha1 resSha1{};
    std::vector<BundleChunkEntry> bundleChunks;
    CasLoc resLoc{};

    bool hasChunkSha1 = false;
    Sha1 chunkSha1{};
    CasLoc chunkLoc{};
};

bool ParseHp2TocBundles(const std::wstring& tocPath, std::vector<TocBundleEntry>& outBundles) {
    outBundles.clear();
    std::vector<uint8_t> raw;
    if (!ReadEntireFile(tocPath, raw) || raw.size() <= 0x22Cu || ReadLE<uint32_t>(raw.data()) != 0x03CED100u) {
        return false;
    }
    const uint8_t* key = raw.data() + 0x128u;
    std::vector<uint8_t> dec(raw.size() - 0x22Cu);
    for (size_t i = 0u; i < dec.size(); ++i) {
        dec[i] = static_cast<uint8_t>(raw[0x22Cu + i] ^ key[i % 257u]);
    }

    ByteCursor c{dec.data(), dec.size(), 0u};
    DbFieldHeader rootHdr{};
    if (!ReadDbFieldHeader(c, rootHdr) || rootHdr.tag != 2u) return false;

    const bool ok = ForEachDbObjectField(c, [&](const DbFieldHeader& fld, ByteCursor& cur) -> bool {
        if (fld.tag != 1u || fld.name != "bundles") return false;
        return ForEachDbListObject(cur, [&](ByteCursor& itemCur) -> bool {
            TocBundleEntry entry{};
            if (!ForEachDbObjectField(itemCur, [&](const DbFieldHeader& bf, ByteCursor& bc) -> bool {
                    if (bf.tag == 7u && bf.name == "id") {
                        std::string_view sv;
                        if (!ReadDbStringValue(bc, sv)) return false;
                        entry.id.assign(sv.data(), sv.size());
                        return true;
                    }
                    if ((bf.tag == 8u || bf.tag == 9u) && bf.name == "offset") return ReadDbIntValue(bc, bf.tag, entry.offset);
                    if ((bf.tag == 8u || bf.tag == 9u) && bf.name == "size")   return ReadDbIntValue(bc, bf.tag, entry.size);
                    return false;
                })) {
                return false;
            }
            if (!entry.id.empty() && entry.size > 0u) outBundles.push_back(std::move(entry));
            return true;
        });
    });
    return ok && !outBundles.empty();
}

int MatchShippedLutIndex(std::string_view assetName) noexcept {
    std::string key(assetName);
    for (int i = 0; i < kShippedLutCount; ++i) {
        if (ru::mem::AsciiEqualsIgnoreCase(key.c_str(), kShippedLuts[static_cast<size_t>(i)].assetPath)) {
            return i;
        }
    }
    return -1;
}

void InspectBundleDbObject(
    const uint8_t* buf,
    size_t len,
    std::array<PendingLutRecord, kShippedLutCount>& records) {
    ByteCursor c{buf, len, 0u};
    DbFieldHeader rootHdr{};
    if (!ReadDbFieldHeader(c, rootHdr) || rootHdr.tag != 2u) return;

    struct MatchedRes { int lutIdx; Sha1 sha1; };
    std::vector<MatchedRes> matchedRes;
    std::vector<BundleChunkEntry> chunks;

    if (!ForEachDbObjectField(c, [&](const DbFieldHeader& fld, ByteCursor& cur) -> bool {
        if (fld.tag == 1u && fld.name == "res") {
            return ForEachDbListObject(cur, [&](ByteCursor& ic) -> bool {
                std::string_view resName;
                Sha1 sha1{};
                bool hasSha1 = false;
                if (!ForEachDbObjectField(ic, [&](const DbFieldHeader& rf, ByteCursor& rc) -> bool {
                        if (rf.tag == 7u && rf.name == "name") return ReadDbStringValue(rc, resName);
                        if (rf.tag == 16u && rf.name == "sha1") { hasSha1 = rc.ReadBytes(sha1.data(), 20u); return hasSha1; }
                        return false;
                    })) {
                    return false;
                }
                if (hasSha1 && !resName.empty()) {
                    const int idx = MatchShippedLutIndex(resName);
                    if (idx >= 0 && !records[static_cast<size_t>(idx)].foundInBundle) {
                        matchedRes.push_back({idx, sha1});
                    }
                }
                return true;
            });
        }
        if (fld.tag == 1u && fld.name == "chunks") {
            return ForEachDbListObject(cur, [&](ByteCursor& ic) -> bool {
                BundleChunkEntry ce{};
                bool hasId = false;
                bool hasSha = false;
                if (!ForEachDbObjectField(ic, [&](const DbFieldHeader& cf, ByteCursor& cc) -> bool {
                        if (cf.tag == 15u && cf.name == "id")   { hasId  = cc.ReadBytes(ce.id.data(), 16u);   return hasId; }
                        if (cf.tag == 16u && cf.name == "sha1") { hasSha = cc.ReadBytes(ce.sha1.data(), 20u); return hasSha; }
                        return false;
                    })) {
                    return false;
                }
                if (hasId && hasSha) chunks.push_back(ce);
                return true;
            });
        }
        return false;
    })) {
        return;
    }

    for (const MatchedRes& m : matchedRes) {
        auto& rec = records[static_cast<size_t>(m.lutIdx)];
        if (!rec.foundInBundle) {
            rec.foundInBundle = true;
            rec.resSha1       = m.sha1;
            rec.bundleChunks  = chunks;
        }
    }
}

void ResolveSha1sInCatalog(
    const std::vector<uint8_t>& catBytes,
    uint32_t tierIdx,
    bool matchChunks,
    std::array<PendingLutRecord, kShippedLutCount>& records) noexcept {
    constexpr char kCatMagic[16] = {'N','y','a','n','N','y','a','n','N','y','a','n','N','y','a','n'};
    if (catBytes.size() < 48u || std::memcmp(catBytes.data(), kCatMagic, 16u) != 0) return;

    int unresolved[kShippedLutCount]{};
    int unresolvedCount = 0;
    for (int i = 0; i < kShippedLutCount; ++i) {
        const auto& r = records[static_cast<size_t>(i)];
        const bool want = matchChunks ? (r.hasChunkSha1 && !r.chunkLoc.valid) : (r.foundInBundle && !r.resLoc.valid);
        if (want) unresolved[unresolvedCount++] = i;
    }
    if (unresolvedCount == 0) return;

    const size_t entryCount = (catBytes.size() - 16u) / 32u;
    const uint8_t* ptr = catBytes.data() + 16u;
    for (size_t e = 0u; e < entryCount && unresolvedCount > 0; ++e, ptr += 32u) {
        for (int u = 0; u < unresolvedCount; ) {
            auto& r = records[static_cast<size_t>(unresolved[u])];
            const Sha1& target = matchChunks ? r.chunkSha1 : r.resSha1;
            if (ptr[0] == target[0] && std::memcmp(ptr, target.data(), 20u) == 0) {
                CasLoc& loc = matchChunks ? r.chunkLoc : r.resLoc;
                loc = {true, tierIdx, ReadLE<uint32_t>(ptr + 20u), ReadLE<uint32_t>(ptr + 24u), ReadLE<uint32_t>(ptr + 28u)};
                unresolved[u] = unresolved[--unresolvedCount];
            } else {
                ++u;
            }
        }
    }
}

struct DataTier {
    std::wstring dataRoot;
    std::vector<uint8_t> catBytes;
    bool hasCat = false;
};

struct CasFilePool {
    struct Entry { uint32_t tierIdx; uint32_t casIdx; ScopedHandle handle; };
    const std::vector<DataTier>* tiers = nullptr;
    std::vector<Entry> openFiles;

    HANDLE Get(uint32_t tierIdx, uint32_t casIdx) {
        if (!tiers || tierIdx >= tiers->size()) return INVALID_HANDLE_VALUE;
        for (auto& e : openFiles) {
            if (e.tierIdx == tierIdx && e.casIdx == casIdx) return e.handle.h;
        }
        wchar_t rel[32]{};
        std::swprintf(rel, std::size(rel), L"\\cas_%02u.cas", casIdx);
        ScopedHandle fh = OpenReadOnlyFile((*tiers)[tierIdx].dataRoot + rel);
        if (!fh.Valid()) return INVALID_HANDLE_VALUE;
        HANDLE rawH = fh.h;
        openFiles.push_back({tierIdx, casIdx, std::move(fh)});
        return rawH;
    }
};

int LoadShippedLutsInternal() noexcept {
    try {
        const ULONGLONG tStart = GetTickCount64();
        const std::wstring gameRoot = ru::mem::GetModuleDirectoryW(nullptr);
        if (gameRoot.empty()) {
            ru::log::Error("PhotoModeLutLoader: failed to determine game root directory.");
            return 0;
        }

        std::vector<DataTier> tiers;
        auto pushTier = [&](const std::wstring& dir) {
            if (!DirectoryExistsW(dir)) return;
            for (const auto& t : tiers) {
                if (EqualsIgnoreCaseWide(t.dataRoot, dir)) return;
            }
            tiers.push_back({dir, {}, false});
        };

        const std::wstring customDataPath = ResolveCustomDataPathArg(gameRoot);
        if (!customDataPath.empty()) {
            pushTier(customDataPath + L"\\Update\\Patch\\Data");
            pushTier(customDataPath + L"\\Data");
            pushTier(customDataPath);
        }
        pushTier(gameRoot + L"\\Update\\Patch\\Data");
        pushTier(gameRoot + L"\\Data");
        if (tiers.empty()) {
            ru::log::Error("PhotoModeLutLoader: no Data directories found under game root.");
            return 0;
        }

        std::array<PendingLutRecord, kShippedLutCount> records{};
        std::vector<TocBundleEntry> bundles;
        std::vector<uint8_t> bundleBuf;
        int bundlesFound = 0;

        for (const DataTier& tier : tiers) {
            if (!ParseHp2TocBundles(tier.dataRoot + L"\\Win32\\Levels\\HP2\\HP2.toc", bundles)) continue;
            ScopedHandle sbFile = OpenReadOnlyFile(tier.dataRoot + L"\\Win32\\Levels\\HP2\\HP2.sb");
            if (!sbFile.Valid()) continue;

            for (const TocBundleEntry& b : bundles) {
                if (!ru::mem::AsciiContainsIgnoreCase(b.id.c_str(), "ves_") &&
                    !ru::mem::AsciiContainsIgnoreCase(b.id.c_str(), "costal_")) {
                    continue;
                }
                if (b.size == 0u || b.size > (4u * 1024u * 1024u) ||
                    !ReadFileSlice(sbFile.h, b.offset, static_cast<size_t>(b.size), bundleBuf)) {
                    continue;
                }
                InspectBundleDbObject(bundleBuf.data(), bundleBuf.size(), records);
                bundlesFound = 0;
                for (const auto& r : records) if (r.foundInBundle) ++bundlesFound;
                if (bundlesFound == kShippedLutCount) break;
            }
            if (bundlesFound == kShippedLutCount) break;
        }
        if (bundlesFound == 0) {
            ru::log::Error("PhotoModeLutLoader: no shipped ves_* LUT entries found in HP2.sb.");
            return 0;
        }

        bool anyCat = false;
        for (DataTier& tier : tiers) {
            tier.hasCat = ReadEntireFile(tier.dataRoot + L"\\cas.cat", tier.catBytes);
            anyCat = anyCat || tier.hasCat;
        }
        if (!anyCat) {
            ru::log::Error("PhotoModeLutLoader: failed to read cas.cat from any Data tier.");
            return 0;
        }

        for (uint32_t ti = 0u; ti < static_cast<uint32_t>(tiers.size()); ++ti) {
            if (tiers[ti].hasCat) ResolveSha1sInCatalog(tiers[ti].catBytes, ti, false, records);
        }

        CasFilePool casPool{&tiers, {}};
        std::vector<uint8_t> casRaw;
        std::vector<uint8_t> texHeader;
        for (int i = 0; i < kShippedLutCount; ++i) {
            auto& r = records[static_cast<size_t>(i)];
            if (!r.resLoc.valid || r.resLoc.size == 0u || r.resLoc.size > (64u * 1024u)) continue;
            HANDLE casH = casPool.Get(r.resLoc.tier, r.resLoc.casIdx);
            if (casH == INVALID_HANDLE_VALUE ||
                !ReadFileSlice(casH, r.resLoc.offset, r.resLoc.size, casRaw) ||
                !DecompressCasBlocks(casRaw.data(), casRaw.size(), texHeader, 4096u) ||
                texHeader.size() < 0x30u) {
                continue;
            }
            const uint32_t texType  = ReadLE<uint32_t>(texHeader.data() + 0x04u);
            const uint32_t pixelFmt = ReadLE<uint32_t>(texHeader.data() + 0x08u);
            const uint16_t width    = ReadLE<uint16_t>(texHeader.data() + 0x10u);
            const uint16_t height   = ReadLE<uint16_t>(texHeader.data() + 0x12u);
            const uint16_t depth    = ReadLE<uint16_t>(texHeader.data() + 0x14u);
            const uint32_t mip0Size = ReadLE<uint32_t>(texHeader.data() + 0x2Cu);
            if (texType != 2u || pixelFmt != 11u ||
                width != kLutDimension || height != kLutDimension || depth != kLutDimension ||
                mip0Size != kLutByteSize) {
                ru::log::Warn("PhotoModeLutLoader: unexpected TextureResource header for '%s' (type=%u fmt=%u %ux%ux%u mip0=%u).",
                              kShippedLuts[static_cast<size_t>(i)].displayName, texType, pixelFmt, width, height, depth, mip0Size);
                continue;
            }
            Guid chunkId{};
            std::memcpy(chunkId.data(), texHeader.data() + 0x1Cu, 16u);
            for (const BundleChunkEntry& ce : r.bundleChunks) {
                if (ce.id == chunkId) {
                    r.chunkSha1    = ce.sha1;
                    r.hasChunkSha1 = true;
                    break;
                }
            }
        }

        for (uint32_t ti = 0u; ti < static_cast<uint32_t>(tiers.size()); ++ti) {
            if (tiers[ti].hasCat) ResolveSha1sInCatalog(tiers[ti].catBytes, ti, true, records);
        }

        if (!g_lutSlab) {
            g_lutSlab = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, static_cast<size_t>(kShippedLutCount) * kLutByteSize,
                             MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!g_lutSlab) {
                ru::log::Error("PhotoModeLutLoader: VirtualAlloc failed for 2.5 MB LUT slab.");
                return 0;
            }
        }

        int loadedCount = 0;
        std::vector<uint8_t> cubePixels;
        for (int i = 0; i < kShippedLutCount; ++i) {
            auto& r = records[static_cast<size_t>(i)];
            if (!r.chunkLoc.valid || r.chunkLoc.size == 0u || r.chunkLoc.size > (512u * 1024u)) continue;
            HANDLE casH = casPool.Get(r.chunkLoc.tier, r.chunkLoc.casIdx);
            if (casH == INVALID_HANDLE_VALUE || !ReadFileSlice(casH, r.chunkLoc.offset, r.chunkLoc.size, casRaw)) continue;
            if (!DecompressCasBlocks(casRaw.data(), casRaw.size(), cubePixels, kLutByteSize) ||
                cubePixels.size() != kLutByteSize) {
                ru::log::Warn("PhotoModeLutLoader: failed to decompress 128 KB LUT chunk for '%s' (got %zu bytes).",
                              kShippedLuts[static_cast<size_t>(i)].displayName, cubePixels.size());
                continue;
            }
            uint8_t* dst = g_lutSlab + static_cast<size_t>(i) * kLutByteSize;
            std::memcpy(dst, cubePixels.data(), kLutByteSize);
            g_lutPixels[i].store(dst, std::memory_order_release);
            ++loadedCount;
        }

        ru::log::Debug("PhotoModeLutLoader: loaded %d/%d 3D LUTs in %llu ms.",
                       loadedCount, kShippedLutCount, static_cast<unsigned long long>(GetTickCount64() - tStart));
        return loadedCount;
    } catch (const std::exception& e) {
        ru::log::Error("PhotoModeLutLoader: exception while loading shipped LUTs: %s.", e.what());
        return 0;
    } catch (...) {
        ru::log::Error("PhotoModeLutLoader: unknown exception while loading shipped LUTs.");
        return 0;
    }
}

} // namespace

int EnsureShippedLutsLoaded() noexcept {
    if (g_loadAttempted.load(std::memory_order_acquire)) {
        return g_loadedCount.load(std::memory_order_acquire);
    }
    ru::SrwExclusiveLock lock(g_lutLoaderLock);
    int count = 0;
    if (!g_loadAttempted.load(std::memory_order_relaxed)) {
        count = LoadShippedLutsInternal();
        g_loadedCount.store(count, std::memory_order_release);
        g_loadAttempted.store(true, std::memory_order_release);
    } else {
        count = g_loadedCount.load(std::memory_order_relaxed);
    }
    return count;
}

const char* GetLutDisplayName(int lutIndex) noexcept {
    return (lutIndex > 0 && lutIndex <= kShippedLutCount)
        ? kShippedLuts[static_cast<size_t>(lutIndex - 1)].displayName
        : "None (Scene Default)";
}

void* GetShippedLutSentinelTexture(int lutIndex) noexcept {
    if (lutIndex < 1 || lutIndex > kShippedLutCount) return nullptr;
    const int slot = lutIndex - 1;
    return g_lutPixels[slot].load(std::memory_order_acquire) ? static_cast<void*>(&g_sentinelKeys[slot]) : nullptr;
}

bool IsShippedLutSentinelTexture(const void* textureKey) noexcept {
    if (!textureKey) return false;
    const auto addr  = reinterpret_cast<uintptr_t>(textureKey);
    const auto begin = reinterpret_cast<uintptr_t>(&g_sentinelKeys[0]);
    const auto end   = reinterpret_cast<uintptr_t>(&g_sentinelKeys[kShippedLutCount]);
    return addr >= begin && addr < end && ((addr - begin) % sizeof(SentinelLutKey)) == 0u;
}

const uint8_t* LookupShippedLutPixels(const void* textureKey) noexcept {
    if (!IsShippedLutSentinelTexture(textureKey)) return nullptr;
    const auto* key = static_cast<const SentinelLutKey*>(textureKey);
    if (key->magic != kSentinelMagic || key->slotIndex >= static_cast<uint32_t>(kShippedLutCount)) return nullptr;
    return g_lutPixels[key->slotIndex].load(std::memory_order_acquire);
}

} // namespace ru::photomode
