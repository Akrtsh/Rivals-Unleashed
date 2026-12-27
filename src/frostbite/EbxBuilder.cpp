// SPDX-License-Identifier: MIT
#include "frostbite/EbxBuilder.h"

#include "core/SehMemory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace ru::frostbite {

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept {
    if (!str || !suffix) {
        return false;
    }
    const size_t sLen = std::strlen(str);
    const size_t xLen = std::strlen(suffix);
    if (sLen < xLen) {
        return false;
    }
    const char* tail = str + (sLen - xLen);
    for (size_t i = 0; i < xLen; ++i) {
        unsigned char a = static_cast<unsigned char>(tail[i]);
        unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<unsigned char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<unsigned char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool ContainsIgnoreCase(const char* haystack, const char* needle) noexcept {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    const size_t hLen = std::strlen(haystack);
    const size_t nLen = std::strlen(needle);
    if (hLen < nLen) {
        return false;
    }
    for (size_t i = 0; i + nLen <= hLen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nLen; ++j) {
            unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') {
                a = static_cast<unsigned char>(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = static_cast<unsigned char>(b - 'A' + 'a');
            }
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

void* AllocPermanentAligned(size_t size, size_t alignment) noexcept {
    const size_t safeSize = std::max<size_t>(size, 16);
    void* mem = _aligned_malloc(safeSize, alignment);
    if (mem) {
        std::memset(mem, 0, safeSize);
    }
    return mem;
}

void PinDataContainerRefCount(void* obj) noexcept {
    if (!obj) {
        return;
    }
    // DataContainer layout:
    //   +0x08 (uint16_t): m_refCnt (pinned to 0x7FFF so 32-bit xadd never reaches 0 or carries).
    //   +0x0A (uint16_t): m_flags (clear 0x0100 GUID-prefix & 0x0800 destroyed, set 0x2000 in-place).
    const auto base = reinterpret_cast<uintptr_t>(obj);
    *reinterpret_cast<uint16_t*>(base + 0x08) = 0x7FFFU;
    uint16_t& flags = *reinterpret_cast<uint16_t*>(base + 0x0A);
    flags = static_cast<uint16_t>((flags & ~0x0900U) | 0x2000U);
}

// fb::CString::~CString (0x14011D710) skips freeing only when pointing to 0x141A720A0.
const char* GetEmptyFbCString() noexcept {
    constexpr uintptr_t kEngineEmptyCStringAddr = 0x141A720A0ULL;
    uint8_t firstByte = 0xFF;
    if (ru::seh::SafeReadU8(kEngineEmptyCStringAddr, firstByte) && firstByte == 0) {
        return reinterpret_cast<const char*>(kEngineEmptyCStringAddr);
    }
    return "";
}

void* CloneDataContainer(const void* src, size_t byteSize) noexcept {
    if (!src || byteSize < 0x10) {
        return nullptr;
    }
    void* dst = AllocPermanentAligned(byteSize, 16);
    if (!dst) {
        return nullptr;
    }
    std::memcpy(dst, src, byteSize);
    PinDataContainerRefCount(dst);
    return dst;
}

// fb::Array<T> / fb::RefArray<T> must point to a 16-byte aligned buffer with count == 0 at [-1].
void* GetEmptyFbArray() noexcept {
    alignas(16) static uint8_t s_emptyArrayBuf[32]{};
    return s_emptyArrayBuf + 16;
}

void InitUIElementBase(
    uintptr_t addr,
    uintptr_t vft,
    const char* instName,
    float x,
    float y,
    float w,
    float h,
    bool visible,
    float anchorX,
    float anchorY,
    float rotZDeg) noexcept {
    const char* const emptyStr = GetEmptyFbCString();
    *reinterpret_cast<uintptr_t*>(addr + 0x00)   = vft;
    PinDataContainerRefCount(reinterpret_cast<void*>(addr));
    *reinterpret_cast<uint32_t*>(addr + 0x10)    = 0x02000000U; // EntityData::Flags
    *reinterpret_cast<const char**>(addr + 0x18) = (instName && instName[0] != '\0') ? instName : emptyStr;
    // UIElementTransform (+0x20): Rotation (+0x20), RotationPivot (+0x30 = {0.5, 0.5, 0.0}), Z (+0x40), PropertyName (+0x48)
    *reinterpret_cast<float*>(addr + 0x28)       = rotZDeg;
    *reinterpret_cast<float*>(addr + 0x30)       = 0.5f;
    *reinterpret_cast<float*>(addr + 0x34)       = 0.5f;
    *reinterpret_cast<float*>(addr + 0x38)       = 0.0f;
    *reinterpret_cast<const char**>(addr + 0x48) = emptyStr;
    // UIElementColor (+0x50): white (1,1,1,1), PropertyName=""
    *reinterpret_cast<float*>(addr + 0x50)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x54)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x58)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x60)       = 1.0f;
    *reinterpret_cast<const char**>(addr + 0x68) = emptyStr;
    // InstanceNameHash, Size, LayoutMode (AnchorOffset=0), Offset, Anchor
    *reinterpret_cast<uint32_t*>(addr + 0x90)    = HashString32(instName);
    *reinterpret_cast<float*>(addr + 0x94)       = w;
    *reinterpret_cast<float*>(addr + 0x98)       = h;
    *reinterpret_cast<int32_t*>(addr + 0x9C)     = 0;
    *reinterpret_cast<float*>(addr + 0xA0)       = x;
    *reinterpret_cast<float*>(addr + 0xA4)       = y;
    *reinterpret_cast<float*>(addr + 0xA8)       = anchorX;
    *reinterpret_cast<float*>(addr + 0xAC)       = anchorY;
    *reinterpret_cast<uint8_t*>(addr + 0xC8)     = visible ? 1u : 0u;
}

void InitRaceUIElementPart(
    uintptr_t addr,
    float tintR,
    float tintG,
    float tintB,
    float alpha,
    int32_t blendMode) noexcept {
    // Tint (+0xD0), Scale (+0xE0 = {1,1,1}), Alpha (+0xF0), BlendMode (+0xF4)
    *reinterpret_cast<float*>(addr + 0xD0)   = tintR;
    *reinterpret_cast<float*>(addr + 0xD4)   = tintG;
    *reinterpret_cast<float*>(addr + 0xD8)   = tintB;
    *reinterpret_cast<float*>(addr + 0xE0)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE4)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE8)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xF0)   = alpha;
    *reinterpret_cast<int32_t*>(addr + 0xF4) = blendMode;
}

} // namespace ru::frostbite
