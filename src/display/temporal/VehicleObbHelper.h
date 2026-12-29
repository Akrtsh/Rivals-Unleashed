// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"
#include "frostbite/Singletons.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {

inline constexpr size_t kOffVehicleEntityComponent   = 0x618ULL;
inline constexpr size_t kOffVehicleTransformCache    = 0x1360ULL;
inline constexpr size_t kOffVehicleInterpolatedValue = 0x13F0ULL;

struct ProjectedVehicleBox {
    bool  hasFocus         = false;
    bool  hasBox           = false;
    bool  anyCornerInFront = false;
    float center[3]{};
    float dist             = 0.0f;
    float planarZ          = 0.0f;
    float uvMin[2]{0.0f, 0.0f};
    float uvMax[2]{1.0f, 1.0f};
    float zMin             = 0.35f;
    float zMax             = 250.0f;
};

// Reads the local player vehicle entity, component pointer, and world transform inside the
// caller's SEH frame (no nested __try). Prefers the interpolated transform when non-zero.
inline bool ReadLocalPlayerVehicleTransformUnchecked(
    uintptr_t& outEntity,
    uintptr_t& outComp,
    float outTransform[16]) noexcept {
    outEntity = 0u;
    outComp   = 0u;
    const uintptr_t entityAddr = *reinterpret_cast<const uintptr_t*>(ru::frostbite::kGlobalLocalPlayerVehicle);
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    outEntity = entityAddr;
    const uintptr_t compAddr = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffVehicleEntityComponent);
    if (!ru::seh::IsPlausibleUserPtr(compAddr)) {
        return false;
    }
    outComp = compAddr;

    float interpXf[16]{};
    std::memcpy(interpXf, reinterpret_cast<const void*>(compAddr + kOffVehicleInterpolatedValue), sizeof(interpXf));
    const float interpSq = interpXf[12] * interpXf[12] + interpXf[13] * interpXf[13] + interpXf[14] * interpXf[14];
    if (std::isfinite(interpXf[12]) && std::isfinite(interpXf[13]) && std::isfinite(interpXf[14]) &&
        interpSq > 1e-6f) {
        std::memcpy(outTransform, interpXf, sizeof(interpXf));
        return true;
    }

    float cacheXf[16]{};
    std::memcpy(cacheXf, reinterpret_cast<const void*>(compAddr + kOffVehicleTransformCache), sizeof(cacheXf));
    const float cacheSq = cacheXf[12] * cacheXf[12] + cacheXf[13] * cacheXf[13] + cacheXf[14] * cacheXf[14];
    if (std::isfinite(cacheXf[12]) && std::isfinite(cacheXf[13]) && std::isfinite(cacheXf[14]) &&
        cacheSq > 1e-6f) {
        std::memcpy(outTransform, cacheXf, sizeof(cacheXf));
        return true;
    }
    return false;
}

inline ProjectedVehicleBox ProjectVehicleObb(
    const float carXf[16],
    const float camXf[16],
    const float camProj[16],
    bool camProjValid) noexcept {
    ProjectedVehicleBox res{};
    const float rSq = carXf[0] * carXf[0] + carXf[1] * carXf[1] + carXf[2] * carXf[2];
    const float uSq = carXf[4] * carXf[4] + carXf[5] * carXf[5] + carXf[6] * carXf[6];
    const float fSq = carXf[8] * carXf[8] + carXf[9] * carXf[9] + carXf[10] * carXf[10];
    const bool carBasisOk =
        std::isfinite(rSq) && std::isfinite(uSq) && std::isfinite(fSq) &&
        rSq > 0.5f && rSq < 2.0f && uSq > 0.5f && uSq < 2.0f && fSq > 0.5f && fSq < 2.0f;

    const float cx = carXf[12] + (carBasisOk ? (0.65f * carXf[4]) : 0.0f);
    const float cy = carXf[13] + (carBasisOk ? (0.65f * carXf[5]) : 0.65f);
    const float cz = carXf[14] + (carBasisOk ? (0.65f * carXf[6]) : 0.0f);
    const float dx = cx - camXf[12];
    const float dy = cy - camXf[13];
    const float dz = cz - camXf[14];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist) || dist >= 500.0f) {
        return res;
    }

    const float centerPlanarZ = -(dx * camXf[8] + dy * camXf[9] + dz * camXf[10]);

    res.hasFocus  = true;
    res.center[0] = cx;
    res.center[1] = cy;
    res.center[2] = cz;
    res.dist      = dist;
    res.planarZ   = (std::isfinite(centerPlanarZ) && centerPlanarZ > 0.25f) ? centerPlanarZ : dist;

    if (!camProjValid || !carBasisOk) {
        return res;
    }

    constexpr float kClipNearW = 0.25f;
    static constexpr float kLx[2] = {-1.05f, 1.05f};
    static constexpr float kLy[2] = { 0.12f, 1.48f};
    static constexpr float kLz[2] = {-2.45f, 2.45f};

    float cX[8]{}, cY[8]{}, cW[8]{};
    bool  cValid[8]{};
    int cornerIdx = 0;
    for (int ix = 0; ix < 2; ++ix) {
        for (int iy = 0; iy < 2; ++iy) {
            for (int iz = 0; iz < 2; ++iz) {
                const float wx = carXf[12] + carXf[0] * kLx[ix] + carXf[4] * kLy[iy] + carXf[8]  * kLz[iz];
                const float wy = carXf[13] + carXf[1] * kLx[ix] + carXf[5] * kLy[iy] + carXf[9]  * kLz[iz];
                const float wz = carXf[14] + carXf[2] * kLx[ix] + carXf[6] * kLy[iy] + carXf[10] * kLz[iz];
                const float px = wx - camXf[12];
                const float py = wy - camXf[13];
                const float pz = wz - camXf[14];
                const float vx = px * camXf[0] + py * camXf[1] + pz * camXf[2];
                const float vy = px * camXf[4] + py * camXf[5] + pz * camXf[6];
                const float vz = px * camXf[8] + py * camXf[9] + pz * camXf[10];
                const float clipX = vx * camProj[0] + vy * camProj[4] + vz * camProj[8]  + camProj[12];
                const float clipY = vx * camProj[1] + vy * camProj[5] + vz * camProj[9]  + camProj[13];
                const float clipW = vx * camProj[3] + vy * camProj[7] + vz * camProj[11] + camProj[15];
                cX[cornerIdx] = clipX;
                cY[cornerIdx] = clipY;
                cW[cornerIdx] = clipW;
                cValid[cornerIdx] = std::isfinite(clipX) && std::isfinite(clipY) && std::isfinite(clipW);
                if (cValid[cornerIdx] && clipW > kClipNearW) {
                    res.anyCornerInFront = true;
                }
                ++cornerIdx;
            }
        }
    }

    float uMin = 1.0f, vMin = 1.0f, uMax = 0.0f, vMax = 0.0f;
    float zMin = 1e6f, zMax = 0.0f;
    int projectedPoints = 0;
    auto acceptClipPoint = [&](float clipX, float clipY, float clipW) noexcept {
        if (!std::isfinite(clipW) || clipW < kClipNearW * 0.99f) {
            return;
        }
        const float invW = 1.0f / clipW;
        const float u = 0.5f + 0.5f * (clipX * invW);
        const float v = 0.5f - 0.5f * (clipY * invW);
        if (std::isfinite(u) && std::isfinite(v)) {
            uMin = (std::min)(uMin, u);
            vMin = (std::min)(vMin, v);
            uMax = (std::max)(uMax, u);
            vMax = (std::max)(vMax, v);
            zMin = (std::min)(zMin, clipW);
            zMax = (std::max)(zMax, clipW);
            ++projectedPoints;
        }
    };

    for (int i = 0; i < 8; ++i) {
        if (cValid[i] && cW[i] > kClipNearW) {
            acceptClipPoint(cX[i], cY[i], cW[i]);
        }
    }

    static constexpr int kObbEdges[12][2] = {
        {0, 1}, {2, 3}, {4, 5}, {6, 7},
        {0, 2}, {1, 3}, {4, 6}, {5, 7},
        {0, 4}, {1, 5}, {2, 6}, {3, 7},
    };
    for (const auto& e : kObbEdges) {
        const int a = e[0];
        const int b = e[1];
        if (!cValid[a] || !cValid[b]) {
            continue;
        }
        const bool aIn = (cW[a] > kClipNearW);
        const bool bIn = (cW[b] > kClipNearW);
        if (aIn != bIn) {
            const float denom = cW[b] - cW[a];
            if (std::fabs(denom) > 1e-6f) {
                const float t = (kClipNearW - cW[a]) / denom;
                acceptClipPoint(
                    cX[a] + t * (cX[b] - cX[a]),
                    cY[a] + t * (cY[b] - cY[a]),
                    kClipNearW);
            }
        }
    }

    if (projectedPoints >= 2) {
        const float cuMin = (std::clamp)(uMin, 0.02f, 0.98f);
        const float cvMin = (std::clamp)(vMin, 0.02f, 0.98f);
        const float cuMax = (std::clamp)(uMax, 0.02f, 0.98f);
        const float cvMax = (std::clamp)(vMax, 0.02f, 0.98f);
        if ((cuMax - cuMin) >= 0.012f && (cvMax - cvMin) >= 0.012f &&
            std::isfinite(zMin) && std::isfinite(zMax) && zMax >= zMin) {
            res.hasBox   = true;
            res.uvMin[0] = cuMin;
            res.uvMin[1] = cvMin;
            res.uvMax[0] = cuMax;
            res.uvMax[1] = cvMax;
            res.zMin     = zMin;
            res.zMax     = zMax;
        }
    }
    return res;
}

} // namespace ru::display
