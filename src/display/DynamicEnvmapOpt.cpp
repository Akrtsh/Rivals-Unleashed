// SPDX-License-Identifier: MIT
#include "display/DynamicEnvmapOpt.h"
#include "display/D3d11Helpers.h"
#include "display/DynamicEnvmapOptShaders.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/RendererLayout.h"

#include <d3d11.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, .pdata Ranges & Signatures
// ============================================================================

// WorldRenderer::buildDrawPasses (.pdata 0x1406ED890..0x1406F11C6):
// - DynamicEnvmap loop at 0x1406F0C50..0x1406F0DF1:
//     r15          = WorldRendererView*
//     r14d         = face (0..5)
//     [rsp + 0x78] = WorldRenderer*
//     [rsp + 0x70] = WorldDrawLists*
//     [rbp - 0x50] = viewLoopIdx (0 = primary camera view)
//   Jumping to 0x1406F0DE7 skips CPU culling & draw-list building for stale face r14d,
//   leaving drawLists[0x88 + face*8] == nullptr.
// - DynamicEnvmapShadow at 0x1406F0677..0x1406F081C:
//     r15          = WorldRendererView*
//     r14          = WorldDrawLists*
//     [rsp + 0x78] = WorldRenderer*
//     [rbp - 0x50] = viewLoopIdx
//   Jumping to 0x1406F081C skips CPU draw-list building for envmapShadow (drawLists+0xB8).
constexpr uintptr_t kAddrBuildDrawPassesBegin       = ru::frostbite::render::kAddrBuildDrawPassesBegin;
constexpr uintptr_t kAddrBuildDrawPassesEnd         = ru::frostbite::render::kAddrBuildDrawPassesEnd;
constexpr uintptr_t kAddrBuildEnvFaceLoopMid        = 0x1406F0C50ULL;
constexpr uintptr_t kAddrBuildEnvFaceLoopSkip       = 0x1406F0DE7ULL;
constexpr uintptr_t kAddrBuildEnvShadowMid          = 0x1406F0677ULL;
constexpr uintptr_t kAddrBuildEnvShadowSkip         = 0x1406F081CULL;

constexpr uint8_t kSigBuildEnvFaceLoopMid[16]       = {
    0x48, 0xC7, 0x85, 0x48, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // mov qword ptr [rbp+0x248], 0
    0xC6, 0x85, 0x50, 0x02, 0x00,                                     // mov byte ptr [rbp+0x250], ...
};
constexpr uint8_t kSigBuildEnvShadowMid[16]         = {
    0x41, 0x80, 0xBF, 0xB4, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [r15 + 0x327b4], 0
    0x0F, 0x84, 0x97, 0x01, 0x00, 0x00,             // je 0x1406F081C
    0xC7, 0x85,                                     // mov dword ptr [rbp + ...], ...
};

// WorldRenderer::drawDynamicEnvmap:
//   loop body .pdata 0x1406D94D6..0x1406D9622 (edi = face 0..5, rbx = view, rbp = wr, r14 = renderCtx, r15 = drawLists)
//   post-loop .pdata 0x1406D9622..0x1406D963A (rax = WorldRenderSettings*, rdi restored, right before mipgen check)
constexpr uintptr_t kAddrDrawEnvLoopChunkBeg        = 0x1406D94D6ULL;
constexpr uintptr_t kAddrDrawEnvLoopChunkEnd        = 0x1406D9622ULL;
constexpr uintptr_t kAddrDrawEnvLoopHead            = 0x1406D94F0ULL;
constexpr uintptr_t kAddrDrawEnvLoopSkip            = 0x1406D95FCULL;

constexpr uintptr_t kAddrDrawEnvPostChunkBeg        = 0x1406D9622ULL;
constexpr uintptr_t kAddrDrawEnvPostChunkEnd        = 0x1406D963AULL;
constexpr uintptr_t kAddrDrawEnvPostLoop            = 0x1406D9631ULL;
constexpr uintptr_t kAddrDrawEnvMipsDone            = 0x1406D96A8ULL;

constexpr uint8_t kSigDrawEnvLoopHead[16]           = {
    0x49, 0x8B, 0x06,                               // mov rax, [r14]
    0x8B, 0xF7,                                     // mov esi, edi
    0x49, 0x8B, 0xCE,                               // mov rcx, r14
    0x48, 0x8B, 0x94, 0xF3, 0x50, 0x02, 0x00, 0x00, // mov rdx, [rbx + rsi*8 + 0x250]
};
constexpr uint8_t kSigDrawEnvPostLoop[9]            = {
    0x44, 0x38, 0xA0, 0x54, 0x01, 0x00, 0x00,       // cmp byte ptr [rax + 0x154], r12b
    0x74, 0x6E,                                     // je 0x1406D96A8
};

// WorldRenderer::drawDynamicEnvmapShadow (.pdata 0x1406D96D0..0x1406D9753):
//   void __fastcall drawDynamicEnvmapShadow(WorldRenderer* wr, WorldRendererView* view, WorldDrawLists* drawLists);
constexpr uintptr_t kAddrDrawEnvShadowEntry         = 0x1406D96D0ULL;
constexpr uintptr_t kAddrDrawEnvShadowEnd           = 0x1406D9753ULL;
constexpr uint8_t kSigDrawEnvShadowEntry[16]        = {
    0x48, 0x89, 0x5C, 0x24, 0x08,       // mov [rsp+8], rbx
    0x57,                               // push rdi
    0x48, 0x83, 0xEC, 0x30,             // sub rsp, 0x30
    0x48, 0x8B, 0x8A, 0xE0, 0x29, 0x03, // mov rcx, [rdx + 0x329e0]
};

// WorldRenderer::createDynamicEnvmapTargets:
//   - Color cubemap (root 0x1406C88C0..0x1406C89C7): add D3D11_BIND_UNORDERED_ACCESS (0x80) at
//     0x1406C8993 so compute mipgen writes mips 1..N directly into liveColorTex without copying.
//   - Depth cubemap (chunk 2 0x1406C89C7..0x1406C8AE7): add D3D11_BIND_SHADER_RESOURCE (0x08) at
//     0x1406C8A8D for zero-copy depth reads directly from the live depth cubemap, and force mipCount = 1 at
//     0x1406C8A96 with the matching DSV slice decoder inside Dx11RenderTarget::initFromTextures.
constexpr uintptr_t kAddrCreateEnvTargetsRootBeg    = 0x1406C88C0ULL;
constexpr uintptr_t kAddrCreateEnvTargetsRootEnd    = 0x1406C89C7ULL;
constexpr uintptr_t kAddrCreateEnvColorBindPatch    = 0x1406C8993ULL;
constexpr uint8_t kExpectedCreateEnvColorBind[8]    = {
    0x48, 0xC7, 0x45, 0xB4, 0x28, 0x00, 0x00, 0x00, // mov qword ptr [rbp-0x4c], 0x28
};
constexpr uint8_t kPatchedCreateEnvColorBind[8]     = {
    0x48, 0xC7, 0x45, 0xB4, 0xA8, 0x00, 0x00, 0x00, // mov qword ptr [rbp-0x4c], 0xA8
};

constexpr uintptr_t kAddrCreateEnvTargetsChunk2Beg  = 0x1406C89C7ULL;
constexpr uintptr_t kAddrCreateEnvTargetsChunk2End  = 0x1406C8AE7ULL;
constexpr uintptr_t kAddrCreateEnvDepthBindPatch    = 0x1406C8A8DULL;
constexpr uint8_t kExpectedCreateEnvDepthBind[9]    = {
    0x48, 0xC7, 0x44, 0x24, 0x54, 0x40, 0x00, 0x00, 0x00, // mov qword ptr [rsp+0x54], 0x40
};
constexpr uint8_t kPatchedCreateEnvDepthBind[9]     = {
    0x48, 0xC7, 0x44, 0x24, 0x54, 0x48, 0x00, 0x00, 0x00, // mov qword ptr [rsp+0x54], 0x48
};

constexpr uintptr_t kAddrCreateEnvDepthMipPatch     = 0x1406C8A96ULL;
constexpr uint8_t kExpectedCreateEnvDepthMip[11]    = {
    0xC7, 0x44, 0x24, 0x44, 0x01, 0x00, 0x00, 0x00, // mov dword ptr [rsp+0x44], 1
    0x44, 0x2B, 0xE1,                               // sub r12d, ecx
};
constexpr uint8_t kPatchedCreateEnvDepthMip[11]     = {
    0x41, 0xBC, 0x01, 0x00, 0x00, 0x00,             // mov r12d, 1
    0x44, 0x89, 0x64, 0x24, 0x44,                   // mov dword ptr [rsp+0x44], r12d
};

constexpr uintptr_t kAddrInitRtChunk3Beg            = 0x1405E8356ULL;
constexpr uintptr_t kAddrInitRtChunk3End            = 0x1405E84F7ULL;
constexpr uintptr_t kAddrInitRtDepthArraySliceMid   = 0x1405E84D2ULL;
constexpr uint8_t kSigInitRtDepthArraySliceMid[16]  = {
    0x89, 0x7D, 0x4C,                   // mov dword ptr [rbp+0x4c], edi (MipSlice)
    0x89, 0x75, 0x50,                   // mov dword ptr [rbp+0x50], esi (FirstArraySlice)
    0x83, 0xF8, 0x01,                   // cmp eax, 1
    0xB8, 0x06, 0x00, 0x00, 0x00,       // mov eax, 6
    0x44, 0x0F,                         // cmova r15d, eax
};

// Verified Frostbite struct offsets:
constexpr uintptr_t kOffWrSettings                  = ru::frostbite::render::kOffWorldRendererSettings; // WorldRenderSettings*
constexpr uintptr_t kOffWrsDynEnvRes                = 0x00DCULL; // uint32 DynamicEnvmapResolution
constexpr uintptr_t kOffWrsDynEnvShadowRes          = 0x00E8ULL; // uint32 DynamicEnvmapShadowResolution
constexpr uintptr_t kOffWrsDynEnvMipGenEnable       = 0x0154ULL; // uint8 DynamicEnvmapMipmapGenEnable

constexpr uintptr_t kOffViewEnvColorCube            = 0x0238ULL; // Dx11Texture* 6-slice FP16 cubemap
constexpr uintptr_t kOffViewEnvDepthCube            = 0x0240ULL; // Dx11Texture* 6-slice D24S8_TYPELESS cubemap
constexpr uintptr_t kOffViewEnvFaceRtsBase          = 0x0250ULL; // Dx11RenderTarget* [6] (+0x250..+0x278)
constexpr uintptr_t kOffViewIndex                   = ru::frostbite::render::kOffViewIndex; // uint32 viewIndex (0 = primary view)
constexpr uintptr_t kOffViewEnvFaceCount            = 0x28970ULL; // uint32 (6)
constexpr uintptr_t kOffViewEnvFace0AnchorPos       = 0x28B90ULL; // float3 (view+0x28B60 RenderView[0] + 0x30 trans)
constexpr uintptr_t kOffViewSunDir                  = 0x313F0ULL; // float3 unit sun direction (0x31430 is sun color)
constexpr uintptr_t kOffViewEnvShadowEnabled        = 0x327B4ULL; // uint8

constexpr uintptr_t kOffDrawListsEnvFaceBase        = 0x0088ULL; // void* [6]
constexpr uintptr_t kOffDrawListsEnvShadow          = 0x00B8ULL; // void*

constexpr uintptr_t kOffDx11CtxD3dContext           = ru::frostbite::render::kOffDx11CtxD3dContext; // ID3D11DeviceContext* (verified at 0x1405F64B9)
constexpr uintptr_t kOffDx11TexMipCount             = 0x0040ULL; // uint32 mipmapCount (verified vt+0x70 @ 0x1405EF6A0)
constexpr uintptr_t kOffDx11TexType                 = 0x0044ULL; // uint32 textureType (verified vt+0x50 @ 0x14065CFC0)
constexpr uintptr_t kOffDx11TexD3dResource          = ru::frostbite::render::kOffDx11TextureD3dRes; // ID3D11Texture2D*
constexpr uintptr_t kOffDx11TexSrvPrimary           = ru::frostbite::render::kOffDx11TextureSrv; // ID3D11ShaderResourceView*
constexpr uintptr_t kOffDx11RtsRtv0                 = ru::frostbite::render::kOffDx11RtRtv0; // ID3D11RenderTargetView*
constexpr uintptr_t kOffRtDescSubresource           = 0x0008ULL; // uint32 FbRenderTargetViewDesc::subresourceIndex
constexpr uintptr_t kOffRtDescColorTarget0          = 0x0010ULL; // Dx11Texture* colorTargets[0]

constexpr uint32_t  kCubeFaces                      = 6u;
constexpr uint32_t  kAllFacesMask                   = 0x3Fu;
constexpr uint32_t  kMinEnvRes                      = 64u;
constexpr uint32_t  kMaxEnvRes                      = 2048u;
constexpr uint32_t  kMaxEnvMips                     = 12u;
constexpr uint32_t  kBuildRingSize                  = 16u;
using ru::hooks::kSafetyHookMidRspShift;

// Verified DynamicEnvmap perspective planes (0x141A03E34 / 0x141A03E38):
//   Near = 0.1f, Far = 100.0f -> Kz = 100.0f / 99.9f, -Kw = 10.0f / 99.9f
constexpr float kEnvNearPlane                       = 0.1f;
constexpr float kEnvFarPlane                        = 100.0f;
constexpr float kEnvProjKz                          = kEnvFarPlane / (kEnvFarPlane - kEnvNearPlane);
constexpr float kEnvProjNegKw                       = (kEnvNearPlane * kEnvFarPlane) / (kEnvFarPlane - kEnvNearPlane);

struct alignas(16) EnvOptCB {
    float    projAndRes[4];   // x = Kz, y = -Kw, z = invRes, w = 0
    uint32_t tailParams[4];   // x = srcMipSize, y = numOutMips, z = activeFace, w = 0
    uint32_t faces[2][4];     // packed face indices (up to 6)
    float    faceDelta[6][4]; // xyz = curPos - faceCapPos[k]
};
static_assert(sizeof(EnvOptCB) == 160);

// ============================================================================
// D3D11 State Guards & Resource Cache
// ============================================================================

using ScopedD3D11State = ScopedD3dState<SavedGraphicsState<
    D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, 4u, 2u, 1u, 0u, 0u, 0u, false, true, true, true>>;

// Minimal OM + CS state guard for compute-only mipgen dispatches.
using ScopedEnvComputeState = ScopedD3dState<SavedCsState<1u, 5u, 1u, 1u, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>>;

struct EnvShaderSpec {
    const char* src;
    size_t      srcLen;
    const char* sourceName;
    const char* entryPoint;
    const char* target;
};

constexpr EnvShaderSpec kEnvOptShaders[4] = {
    {kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u, "FullscreenTriangle.hlsl", "VS_FullscreenTriangle", "vs_5_0"},
    {envmap_opt_detail::kHlslEnvOpt, sizeof(envmap_opt_detail::kHlslEnvOpt) - 1u, "DynamicEnvmapOpt.hlsl", "PS_ReprojectEnvFace",   "ps_5_0"},
    {envmap_opt_detail::kHlslEnvOpt, sizeof(envmap_opt_detail::kHlslEnvOpt) - 1u, "DynamicEnvmapOpt.hlsl", "CS_DownsampleMips1To5", "cs_5_0"},
    {envmap_opt_detail::kHlslEnvOpt, sizeof(envmap_opt_detail::kHlslEnvOpt) - 1u, "DynamicEnvmapOpt.hlsl", "CS_DownsampleTail",     "cs_5_0"},
};

struct EnvStaticResources {
    ID3D11VertexShader*      vs          = nullptr;
    ID3D11PixelShader*       ps          = nullptr;
    ID3D11ComputeShader*     csMips1To5  = nullptr;
    ID3D11ComputeShader*     csTail      = nullptr;
    ID3D11Buffer*            cb          = nullptr;
    ID3D11SamplerState*      linearClamp = nullptr;
    ID3D11SamplerState*      pointClamp  = nullptr;
    FullscreenPassStates     passStates{};

    ~EnvStaticResources() noexcept {
        passStates.Release();
        SafeRelease(pointClamp);
        SafeRelease(linearClamp);
        SafeRelease(cb);
        SafeRelease(csTail);
        SafeRelease(csMips1To5);
        SafeRelease(ps);
        SafeRelease(vs);
    }

    EnvStaticResources() = default;
    EnvStaticResources(const EnvStaticResources&) = delete;
    EnvStaticResources& operator=(const EnvStaticResources&) = delete;
};

struct EnvLiveViews {
    ID3D11Texture2D*           cachedLiveColorTex = nullptr;
    ID3D11Texture2D*           cachedLiveDepthTex = nullptr;
    uint32_t                   cachedColorMips    = 0u;
    DXGI_FORMAT                cachedDepthSrvFmt  = DXGI_FORMAT_UNKNOWN;
    ID3D11ShaderResourceView*  liveColorMip0Srv   = nullptr;
    ID3D11ShaderResourceView*  liveColorMip5Srv   = nullptr;
    ID3D11ShaderResourceView*  liveColorMip10Srv  = nullptr;
    ID3D11UnorderedAccessView* liveColorMipUavs[kMaxEnvMips]{};
    ID3D11ShaderResourceView*  liveDepthCubeSrv   = nullptr;
    ID3D11ShaderResourceView*  liveDepthArraySrv  = nullptr;

    ~EnvLiveViews() noexcept {
        SafeRelease(liveDepthArraySrv);
        SafeRelease(liveDepthCubeSrv);
        for (auto*& u : liveColorMipUavs) SafeRelease(u);
        SafeRelease(liveColorMip10Srv);
        SafeRelease(liveColorMip5Srv);
        SafeRelease(liveColorMip0Srv);
    }

    EnvLiveViews() = default;
    EnvLiveViews(const EnvLiveViews&) = delete;
    EnvLiveViews& operator=(const EnvLiveViews&) = delete;
};

struct EnvRawCubeResources {
    uint32_t                  cubeRes          = 0u;
    DXGI_FORMAT               colorFormat      = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT               colorSrvFormat   = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*          rawColorCube     = nullptr;
    ID3D11ShaderResourceView* rawColorCubeSrv  = nullptr;
    ID3D11ShaderResourceView* rawColorArraySrv = nullptr;

    ~EnvRawCubeResources() noexcept {
        SafeRelease(rawColorArraySrv);
        SafeRelease(rawColorCubeSrv);
        SafeRelease(rawColorCube);
    }

    EnvRawCubeResources() = default;
    EnvRawCubeResources(const EnvRawCubeResources&) = delete;
    EnvRawCubeResources& operator=(const EnvRawCubeResources&) = delete;
};

struct EnvD3dSnapshot {
    std::shared_ptr<const EnvStaticResources>  stat;
    std::shared_ptr<const EnvRawCubeResources> raw;
    std::shared_ptr<const EnvLiveViews>        live;
};

struct EnvBuildEntry {
    uintptr_t drawListsAddr = 0u;
    uint32_t  freshMask     = kAllFacesMask;
    uint32_t  envRes        = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
};

struct EnvShadowBuildEntry {
    uintptr_t drawListsAddr = 0u;
    bool      skipShadow    = false;
};

struct ActiveEnvDrawState {
    bool      active    = false;
    uint32_t  freshMask = kAllFacesMask;
    float     curPos[3] = {0.0f, 0.0f, 0.0f};
};

SRWLOCK                                           g_lock = SRWLOCK_INIT;
bool                                              g_compileFailed  = false;
const ID3D11Device*                               g_failedDevice   = nullptr;
ID3D11Device*                                     g_d3dDevice      = nullptr;
ru::NoDestruct<EnvD3dSnapshot>                    g_d3d{};

// Cubemap temporal cache state (protected by g_lock):
uint32_t                                          g_cachedFaceMask  = 0u;
uint32_t                                          g_rawColorDirtyMask = 0u;
bool                                              g_allFacesCached  = false;
uint32_t                                          g_cachedRes       = 0u;
uint32_t                                          g_faceStepCursor  = 0u;
float                                             g_faceCapPos[kCubeFaces][3]{};
float                                             g_facePresentedPos[kCubeFaces][3]{};
ID3D11Texture2D*                                  g_lastLiveColorTex = nullptr;
float                                             g_lastSchedulePos[3] = {0.0f, 0.0f, 0.0f};
bool                                              g_haveLastSchedulePos = false;
uintptr_t                                         g_currentBuildDrawLists = 0u;
uint32_t                                          g_currentBuildFreshMask = kAllFacesMask;
std::array<EnvBuildEntry, kBuildRingSize>         g_envBuildRing{};
uint32_t                                          g_envBuildRingCursor = 0u;

// Stationary-only envmapShadow cache state (protected by g_lock):
bool                                              g_envShadowValid = false;
uint32_t                                          g_envShadowRes   = 0u;
float                                             g_envShadowPos[3]    = {0.0f, 0.0f, 0.0f};
float                                             g_envShadowSunDir[3] = {0.0f, 0.0f, 0.0f};
std::array<EnvShadowBuildEntry, kBuildRingSize>   g_envShadowRing{};
uint32_t                                          g_envShadowRingCursor = 0u;

// Render-thread active drawDynamicEnvmap state (single-threaded DX11 immediate context):
ActiveEnvDrawState                                g_activeEnv{};

std::atomic<bool>                                 g_installed{false};
std::atomic<bool>                                 g_shuttingDown{false};
std::atomic<bool>                                 g_forceFlush{false};
std::atomic<int>                                  g_lastLoggedRes{0};
std::atomic<bool>                                 g_loggedPostFail{false};
std::atomic<bool>                                 g_loggedInitFail{false};
std::atomic<uint32_t>                             g_activeCalls{0u};
std::atomic<EnvmapGpuPassHook>                    g_envmapGpuPassHook{nullptr};

void NotifyEnvmapGpuPass(ID3D11DeviceContext* d3dCtx, uint32_t passKind, bool begin) noexcept {
    const auto fn = g_envmapGpuPassHook.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(d3dCtx, passKind, begin);
    }
}

ru::NoDestruct<SafetyHookMid>                     g_buildEnvFaceHook{};
ru::NoDestruct<SafetyHookMid>                     g_buildEnvShadowHook{};
ru::NoDestruct<SafetyHookMid>                     g_drawEnvLoopHook{};
ru::NoDestruct<SafetyHookMid>                     g_drawEnvPostHook{};
ru::NoDestruct<SafetyHookInline>                  g_drawEnvShadowHook{};
ru::NoDestruct<SafetyHookMid>                     g_initRtDepthSliceHook{};

ru::seh::FaultSite g_faultBuild{"DynamicEnvmapOpt::BuildDrawPasses"};
ru::seh::FaultSite g_faultDraw{"DynamicEnvmapOpt::DrawDynamicEnvmap"};
ru::seh::FaultSite g_faultShadow{"DynamicEnvmapOpt::DrawEnvmapShadow"};
ru::seh::FaultSite g_faultInitRt{"DynamicEnvmapOpt::InitRtDepthSlice"};

void ResetCubeCacheStateLocked() noexcept {
    g_cachedFaceMask    = 0u;
    g_rawColorDirtyMask = 0u;
    g_allFacesCached    = false;
    g_cachedRes         = 0u;
    g_lastLiveColorTex  = nullptr;
}

void ReleaseAllD3dResourcesLocked(EnvD3dSnapshot& outStale) noexcept {
    outStale.live = std::move(g_d3d->live);
    outStale.raw  = std::move(g_d3d->raw);
    outStale.stat = std::move(g_d3d->stat);
    SafeRelease(g_d3dDevice);
    ResetCubeCacheStateLocked();
}

std::shared_ptr<EnvStaticResources> CreateStaticResources(ID3D11Device* dev) noexcept {
    auto s = std::make_shared<EnvStaticResources>();
    const bool ok =
        CompileAndCreateVertexShader(
            dev, "DynamicEnvmapOpt",
            kEnvOptShaders[0].src, kEnvOptShaders[0].srcLen,
            kEnvOptShaders[0].sourceName, kEnvOptShaders[0].entryPoint,
            s->vs) &&
        CompileAndCreatePixelShader(
            dev, "DynamicEnvmapOpt",
            kEnvOptShaders[1].src, kEnvOptShaders[1].srcLen,
            kEnvOptShaders[1].sourceName, kEnvOptShaders[1].entryPoint,
            s->ps) &&
        CompileAndCreateComputeShader(
            dev, "DynamicEnvmapOpt",
            kEnvOptShaders[2].src, kEnvOptShaders[2].srcLen,
            kEnvOptShaders[2].sourceName, kEnvOptShaders[2].entryPoint,
            s->csMips1To5) &&
        CompileAndCreateComputeShader(
            dev, "DynamicEnvmapOpt",
            kEnvOptShaders[3].src, kEnvOptShaders[3].srcLen,
            kEnvOptShaders[3].sourceName, kEnvOptShaders[3].entryPoint,
            s->csTail) &&
        CreateDynamicConstantBuffer(dev, sizeof(EnvOptCB), s->cb) &&
        CreateClampSampler(dev, true, s->linearClamp) &&
        CreateClampSampler(dev, false, s->pointClamp) &&
        s->passStates.Create(dev, false);
    return ok ? s : nullptr;
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT texFmt) noexcept {
    switch (texFmt) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool EnsureCubeTexturesLocked(
    ID3D11Device* dev,
    uint32_t res,
    DXGI_FORMAT colorFmt,
    DXGI_FORMAT colorSrvFmtIn,
    uint32_t colorMips,
    ID3D11Texture2D* liveColorTex,
    ID3D11Texture2D* liveDepthTex,
    DXGI_FORMAT depthFmt,
    DXGI_FORMAT depthSrvFmtIn,
    EnvD3dSnapshot& outStale) noexcept {
    if (res < kMinEnvRes || res > kMaxEnvRes || (res & (res - 1u)) != 0u ||
        colorMips < 7u || colorMips > kMaxEnvMips || !liveColorTex || !liveDepthTex) {
        return false;
    }
    const DXGI_FORMAT colorSrvFmt = (colorSrvFmtIn != DXGI_FORMAT_UNKNOWN) ? colorSrvFmtIn : colorFmt;
    const DXGI_FORMAT depthSrvFmt = (depthSrvFmtIn != DXGI_FORMAT_UNKNOWN)
        ? depthSrvFmtIn
        : ResolveDepthSrvFormat(depthFmt);
    if (depthSrvFmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }

    if (!g_d3d->raw ||
        g_d3d->raw->cubeRes != res ||
        g_d3d->raw->colorFormat != colorFmt || g_d3d->raw->colorSrvFormat != colorSrvFmt) {
        outStale.raw  = std::move(g_d3d->raw);
        outStale.live = std::move(g_d3d->live);
        ResetCubeCacheStateLocked();

        auto raw = std::make_shared<EnvRawCubeResources>();
        D3D11_TEXTURE2D_DESC ctd{};
        ctd.Width            = res;
        ctd.Height           = res;
        ctd.MipLevels        = 1u;
        ctd.ArraySize        = kCubeFaces;
        ctd.Format           = colorFmt;
        ctd.SampleDesc.Count = 1u;
        ctd.Usage            = D3D11_USAGE_DEFAULT;
        ctd.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        ctd.MiscFlags        = D3D11_RESOURCE_MISC_TEXTURECUBE;
        if (FAILED(dev->CreateTexture2D(&ctd, nullptr, &raw->rawColorCube)) || !raw->rawColorCube) {
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC csd{};
        csd.Format                      = colorSrvFmt;
        csd.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
        csd.TextureCube.MostDetailedMip = 0u;
        csd.TextureCube.MipLevels       = 1u;
        if (FAILED(dev->CreateShaderResourceView(raw->rawColorCube, &csd, &raw->rawColorCubeSrv)) || !raw->rawColorCubeSrv) {
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC asd{};
        asd.Format                         = colorSrvFmt;
        asd.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        asd.Texture2DArray.MostDetailedMip = 0u;
        asd.Texture2DArray.MipLevels       = 1u;
        asd.Texture2DArray.FirstArraySlice = 0u;
        asd.Texture2DArray.ArraySize       = kCubeFaces;
        if (FAILED(dev->CreateShaderResourceView(raw->rawColorCube, &asd, &raw->rawColorArraySrv)) || !raw->rawColorArraySrv) {
            return false;
        }

        raw->cubeRes        = res;
        raw->colorFormat    = colorFmt;
        raw->colorSrvFormat = colorSrvFmt;
        g_d3d->raw          = std::move(raw);
    }

    if (!g_d3d->live ||
        g_d3d->live->cachedLiveColorTex != liveColorTex ||
        g_d3d->live->cachedLiveDepthTex != liveDepthTex ||
        g_d3d->live->cachedColorMips != colorMips ||
        g_d3d->live->cachedDepthSrvFmt != depthSrvFmt) {
        if (!outStale.live) {
            outStale.live = std::move(g_d3d->live);
        } else {
            g_d3d->live.reset();
        }

        auto live = std::make_shared<EnvLiveViews>();
        auto makeArrSrv = [&](ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT mip, ID3D11ShaderResourceView** outSrv) noexcept {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format                         = fmt;
            sd.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.MostDetailedMip = mip;
            sd.Texture2DArray.MipLevels       = 1u;
            sd.Texture2DArray.FirstArraySlice = 0u;
            sd.Texture2DArray.ArraySize       = kCubeFaces;
            return SUCCEEDED(dev->CreateShaderResourceView(tex, &sd, outSrv)) && (*outSrv != nullptr);
        };

        if (!makeArrSrv(liveColorTex, colorSrvFmt, 0u, &live->liveColorMip0Srv) ||
            !makeArrSrv(liveColorTex, colorSrvFmt, 5u, &live->liveColorMip5Srv)) {
            return false;
        }
        if (colorMips > 11u && !makeArrSrv(liveColorTex, colorSrvFmt, 10u, &live->liveColorMip10Srv)) {
            return false;
        }
        for (uint32_t m = 1u; m < colorMips; ++m) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format                         = colorSrvFmt;
            ud.ViewDimension                  = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            ud.Texture2DArray.MipSlice        = m;
            ud.Texture2DArray.FirstArraySlice = 0u;
            ud.Texture2DArray.ArraySize       = kCubeFaces;
            if (FAILED(dev->CreateUnorderedAccessView(liveColorTex, &ud, &live->liveColorMipUavs[m])) ||
                !live->liveColorMipUavs[m]) {
                return false;
            }
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC dcd{};
        dcd.Format                      = depthSrvFmt;
        dcd.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
        dcd.TextureCube.MostDetailedMip = 0u;
        dcd.TextureCube.MipLevels       = 1u;
        if (FAILED(dev->CreateShaderResourceView(liveDepthTex, &dcd, &live->liveDepthCubeSrv)) ||
            !live->liveDepthCubeSrv ||
            !makeArrSrv(liveDepthTex, depthSrvFmt, 0u, &live->liveDepthArraySrv)) {
            return false;
        }

        live->cachedLiveColorTex = liveColorTex;
        live->cachedLiveDepthTex = liveDepthTex;
        live->cachedColorMips    = colorMips;
        live->cachedDepthSrvFmt  = depthSrvFmt;
        g_d3d->live              = std::move(live);
    }

    return true;
}

bool AcquireEnvD3dSnapshot(
    ID3D11Device* dev,
    uint32_t res,
    DXGI_FORMAT colorFmt,
    DXGI_FORMAT colorSrvFmt,
    uint32_t colorMips,
    ID3D11Texture2D* liveColorTex,
    ID3D11Texture2D* liveDepthTex,
    DXGI_FORMAT depthFmt,
    DXGI_FORMAT depthSrvFmt,
    EnvD3dSnapshot& out) noexcept {
    out = {};
    if (!dev || g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    EnvD3dSnapshot stale{};
    bool ready = false;
    {
        ru::SrwExclusiveLock lock(g_lock);
        if (g_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        ready = (g_d3dDevice == dev && g_d3d->stat != nullptr);
        if (!ready) {
            if ((g_d3dDevice != nullptr && g_d3dDevice != dev) ||
                (g_failedDevice != nullptr && g_failedDevice != dev)) {
                ReleaseAllD3dResourcesLocked(stale);
                g_compileFailed = false;
                g_failedDevice  = nullptr;
            }
            if (!g_compileFailed) {
                auto stat = CreateStaticResources(dev);
                if (stat) {
                    dev->AddRef();
                    g_d3dDevice    = dev;
                    g_d3d->stat    = std::move(stat);
                    g_failedDevice = nullptr;
                    ready          = true;
                } else {
                    ReleaseAllD3dResourcesLocked(stale);
                    g_compileFailed = true;
                    g_failedDevice  = dev;
                }
            }
        }
        if (ready) {
            ready = EnsureCubeTexturesLocked(
                dev, res, colorFmt, colorSrvFmt, colorMips, liveColorTex, liveDepthTex, depthFmt, depthSrvFmt, stale);
        }
        if (ready) {
            out = *g_d3d;
        }
    }
    return ready;
}

// ============================================================================
// Phase 1: WorldRenderer::buildDrawPasses Face & Shadow Scheduling
// ============================================================================

struct BuildEnvFaceContext {
    uint32_t  face          = 0u;
    uint32_t  faceCount     = 0u;
    uint32_t  viewIdx       = 0u;
    uint32_t  envRes        = 0u;
    uintptr_t drawListsAddr = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractBuildEnvFaceContextSeh(const SafetyHookContext& ctx, BuildEnvFaceContext& out) noexcept {
    __try {
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r15);
        const uintptr_t origRsp  = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(origRsp)) {
            return false;
        }
        const uintptr_t wrAddr        = *reinterpret_cast<const uintptr_t*>(origRsp + 0x78ULL);
        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(origRsp + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.face          = static_cast<uint32_t>(ctx.r14 & 0xFFFFFFFFULL);
        out.faceCount     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewEnvFaceCount);
        out.viewIdx       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.envRes        = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsDynEnvRes);
        out.drawListsAddr = drawListsAddr;

        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultBuild, GetExceptionCode())) {
        return false;
    }
}

void OnBuildEnvFaceLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    BuildEnvFaceContext bc{};
    if (!ExtractBuildEnvFaceContextSeh(ctx, bc)) {
        return;
    }
    if (bc.viewIdx != 0u || bc.faceCount != kCubeFaces || bc.face >= kCubeFaces) {
        return;
    }

    uint32_t freshMask = kAllFacesMask;
    AcquireSRWLockExclusive(&g_lock);
    if (g_forceFlush.exchange(false, std::memory_order_acq_rel)) {
        ResetCubeCacheStateLocked();
        g_envShadowValid = false;
    }

    if (bc.face == 0u || g_currentBuildDrawLists != bc.drawListsAddr) {
        const bool photoMode = ru::state::IsPhotoModeActive();
        bool needFullFlush = photoMode || !g_allFacesCached || (g_cachedRes != bc.envRes);

        if (!needFullFlush && g_haveLastSchedulePos) {
            const float dx = bc.curPos[0] - g_lastSchedulePos[0];
            const float dy = bc.curPos[1] - g_lastSchedulePos[1];
            const float dz = bc.curPos[2] - g_lastSchedulePos[2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(distSq) || distSq > (20.0f * 20.0f)) {
                needFullFlush = true;
            }
        }

        if (needFullFlush) {
            freshMask = kAllFacesMask;
        } else {
            // Render 3 faces/frame ({+X,-X,+Y} then {+Z,-Z,-Y}) for a 2-frame full cubemap cycle
            // across all resolutions (50% draw reduction vs stock 6 faces/frame; half-FPS refresh
            // per face = 30 Hz @ 60 FPS, 60 Hz @ 120 FPS, max 1-frame staleness for parallax
            // reprojection, and balanced 2-horizontal + 1-vertical cost every frame).
            static constexpr uint32_t kFaceTriplets[2] = {
                (1u << 0u) | (1u << 1u) | (1u << 2u), // +X, -X, +Y
                (1u << 4u) | (1u << 5u) | (1u << 3u), // +Z, -Z, -Y
            };
            freshMask = kFaceTriplets[g_faceStepCursor & 1u];
            ++g_faceStepCursor;
        }

        g_lastSchedulePos[0]    = bc.curPos[0];
        g_lastSchedulePos[1]    = bc.curPos[1];
        g_lastSchedulePos[2]    = bc.curPos[2];
        g_haveLastSchedulePos   = true;
        g_currentBuildDrawLists = bc.drawListsAddr;
        g_currentBuildFreshMask = freshMask;
        g_envBuildRing[g_envBuildRingCursor % kBuildRingSize] = EnvBuildEntry{
            bc.drawListsAddr,
            freshMask,
            bc.envRes,
            {bc.curPos[0], bc.curPos[1], bc.curPos[2]},
        };
        ++g_envBuildRingCursor;
    } else {
        freshMask = g_currentBuildFreshMask;
    }
    ReleaseSRWLockExclusive(&g_lock);

    if ((freshMask & (1u << bc.face)) == 0u) {
        ctx.rip = kAddrBuildEnvFaceLoopSkip;
    }
}

struct BuildEnvShadowContext {
    uint32_t  viewIdx       = 0u;
    uint32_t  shadowRes     = 0u;
    uintptr_t drawListsAddr = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
    float     sunDir[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractBuildEnvShadowContextSeh(const SafetyHookContext& ctx, BuildEnvShadowContext& out) noexcept {
    __try {
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r15);
        const uintptr_t origRsp  = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(origRsp)) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewEnvShadowEnabled) == 0u) {
            return false;
        }
        const uintptr_t wrAddr        = *reinterpret_cast<const uintptr_t*>(origRsp + 0x78ULL);
        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(origRsp + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.viewIdx       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.shadowRes     = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsDynEnvShadowRes);
        out.drawListsAddr = drawListsAddr;

        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        const auto* sunPtr = reinterpret_cast<const float*>(viewAddr + kOffViewSunDir);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];
        out.sunDir[0] = sunPtr[0];
        out.sunDir[1] = sunPtr[1];
        out.sunDir[2] = sunPtr[2];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultShadow, GetExceptionCode())) {
        return false;
    }
}

void OnBuildEnvShadowMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    BuildEnvShadowContext sc{};
    if (!ExtractBuildEnvShadowContextSeh(ctx, sc) || sc.viewIdx != 0u) {
        return;
    }

    const bool photoMode = ru::state::IsPhotoModeActive();
    bool skipShadow = false;

    AcquireSRWLockExclusive(&g_lock);
    if (!photoMode && g_envShadowValid && g_envShadowRes == sc.shadowRes) {
        const float dx = sc.curPos[0] - g_envShadowPos[0];
        const float dy = sc.curPos[1] - g_envShadowPos[1];
        const float dz = sc.curPos[2] - g_envShadowPos[2];
        const float distSq = dx * dx + dy * dy + dz * dz;

        const float lenA = std::sqrt(sc.sunDir[0] * sc.sunDir[0] + sc.sunDir[1] * sc.sunDir[1] + sc.sunDir[2] * sc.sunDir[2]);
        const float lenB = std::sqrt(g_envShadowSunDir[0] * g_envShadowSunDir[0] + g_envShadowSunDir[1] * g_envShadowSunDir[1] + g_envShadowSunDir[2] * g_envShadowSunDir[2]);
        float cosAng = 0.0f;
        if (lenA > 1e-4f && lenB > 1e-4f) {
            cosAng = (sc.sunDir[0] * g_envShadowSunDir[0] +
                      sc.sunDir[1] * g_envShadowSunDir[1] +
                      sc.sunDir[2] * g_envShadowSunDir[2]) / (lenA * lenB);
        } else if (lenA <= 1e-4f && lenB <= 1e-4f) {
            // Indoors / Garage where outdoor sun direction is zero on both frames.
            cosAng = 1.0f;
        }

        // Only skip envmapShadow when completely stationary (< 0.15m) & sun fixed so moving
        // reflections never suffer misaligned shadow matrices.
        if (std::isfinite(distSq) && distSq < (0.15f * 0.15f) && cosAng >= 0.99998f) {
            skipShadow = true;
        }
    }
    if (!skipShadow) {
        g_envShadowRes       = sc.shadowRes;
        g_envShadowPos[0]    = sc.curPos[0];
        g_envShadowPos[1]    = sc.curPos[1];
        g_envShadowPos[2]    = sc.curPos[2];
        g_envShadowSunDir[0] = sc.sunDir[0];
        g_envShadowSunDir[1] = sc.sunDir[1];
        g_envShadowSunDir[2] = sc.sunDir[2];
    }
    g_envShadowRing[g_envShadowRingCursor % kBuildRingSize] = EnvShadowBuildEntry{
        sc.drawListsAddr,
        skipShadow,
    };
    ++g_envShadowRingCursor;
    ReleaseSRWLockExclusive(&g_lock);

    if (skipShadow) {
        ctx.rip = kAddrBuildEnvShadowSkip;
    }
}

bool IsEnvShadowDrawListNullSeh(void* drawListsPtr) noexcept {
    __try {
        const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawListsPtr);
        if (!ru::seh::IsPlausibleUserPtr(dlAddr)) {
            return false;
        }
        return *reinterpret_cast<const uintptr_t*>(dlAddr + kOffDrawListsEnvShadow) == 0u;
    } __except (ru::seh::RecordFaultFilter(g_faultShadow, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_DrawDynamicEnvmapShadow(void* wr, void* view, void* drawLists) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        g_drawEnvShadowHook->call<void>(wr, view, drawLists);
        return;
    }

    const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawLists);
    bool scheduledSkip = false;
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 0u; i < kBuildRingSize; ++i) {
        const uint32_t idx = (g_envShadowRingCursor - 1u - i) % kBuildRingSize;
        if (g_envShadowRing[idx].drawListsAddr == dlAddr) {
            scheduledSkip = g_envShadowRing[idx].skipShadow;
            break;
        }
    }
    const bool valid = g_envShadowValid;
    ReleaseSRWLockShared(&g_lock);

    if (scheduledSkip && valid && IsEnvShadowDrawListNullSeh(drawLists)) {
        return;
    }

    g_drawEnvShadowHook->call<void>(wr, view, drawLists);

    AcquireSRWLockExclusive(&g_lock);
    g_envShadowValid = true;
    ReleaseSRWLockExclusive(&g_lock);
}

// ============================================================================
// Phase 2: WorldRenderer::drawDynamicEnvmap Skip + Cache + Parallax Reproject
// ============================================================================

struct DrawEnvLoopHeader {
    uint32_t faceCount     = 0u;
    uintptr_t drawListsAddr = 0u;
    uint32_t nonNullDlMask = 0u;
    float    curPos[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractDrawEnvLoopHeaderSeh(uintptr_t viewAddr, uintptr_t drawListsAddr, DrawEnvLoopHeader& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        out.faceCount     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewEnvFaceCount);
        out.drawListsAddr = drawListsAddr;
        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            const uintptr_t dl = *reinterpret_cast<const uintptr_t*>(
                drawListsAddr + kOffDrawListsEnvFaceBase + static_cast<uintptr_t>(f) * 8ULL);
            if (dl != 0u) {
                out.nonNullDlMask |= (1u << f);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

void OnDrawEnvLoopHeadMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const uint32_t face = static_cast<uint32_t>(ctx.rdi & 0xFFFFFFFFULL);
    if (face >= kCubeFaces) {
        return;
    }

    if (face == 0u) {
        g_activeEnv.active    = false;
        g_activeEnv.freshMask = kAllFacesMask;

        DrawEnvLoopHeader hdr{};
        if (ExtractDrawEnvLoopHeaderSeh(static_cast<uintptr_t>(ctx.rbx), static_cast<uintptr_t>(ctx.r15), hdr) &&
            hdr.faceCount == kCubeFaces) {
            uint32_t scheduledMask = kAllFacesMask;
            AcquireSRWLockShared(&g_lock);
            for (uint32_t i = 0u; i < kBuildRingSize; ++i) {
                const uint32_t idx = (g_envBuildRingCursor - 1u - i) % kBuildRingSize;
                if (g_envBuildRing[idx].drawListsAddr == hdr.drawListsAddr) {
                    scheduledMask = g_envBuildRing[idx].freshMask;
                    break;
                }
            }
            const bool canSkipStale = g_allFacesCached;
            ReleaseSRWLockShared(&g_lock);

            // Never skip a face whose draw list was actually populated by buildDrawPasses,
            // and never skip until all 6 faces have been cached at least once.
            uint32_t effFresh = scheduledMask | hdr.nonNullDlMask;
            if (!canSkipStale) {
                effFresh = kAllFacesMask;
            }

            g_activeEnv.freshMask = effFresh & kAllFacesMask;
            g_activeEnv.curPos[0] = hdr.curPos[0];
            g_activeEnv.curPos[1] = hdr.curPos[1];
            g_activeEnv.curPos[2] = hdr.curPos[2];
            g_activeEnv.active    = true;
        }
    }

    if (g_activeEnv.active && ((g_activeEnv.freshMask & (1u << face)) == 0u)) {
        ctx.rip = kAddrDrawEnvLoopSkip;
    }
}

struct PostEnvResources {
    ID3D11DeviceContext*    d3dCtx         = nullptr;
    ID3D11Texture2D*        liveColorTex   = nullptr;
    ID3D11Texture2D*        liveDepthTex   = nullptr;
    ID3D11RenderTargetView* faceRtvs[kCubeFaces]{};
    D3D11_TEXTURE2D_DESC    colorDesc{};
    D3D11_TEXTURE2D_DESC    depthDesc{};
    DXGI_FORMAT             colorSrvFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT             depthSrvFormat = DXGI_FORMAT_UNKNOWN;
};

bool ExtractPostEnvResourcesSeh(uintptr_t viewAddr, uintptr_t renderCtxAddr, PostEnvResources& out, const char** outFailTag = nullptr) noexcept {
    auto fail = [&](const char* tag) noexcept -> bool {
        if (outFailTag) *outFailTag = tag;
        return false;
    };
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return fail("bad_view_or_rc");
        }
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return fail("null_d3dctx");
        }

        const uintptr_t fbColorObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewEnvColorCube);
        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewEnvDepthCube);
        if (!ru::seh::IsPlausibleUserPtr(fbColorObj) || !ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            return fail("null_fb_cube_obj");
        }

        auto* colorTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbColorObj + kOffDx11TexD3dResource);
        auto* depthTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbDepthObj + kOffDx11TexD3dResource);
        if (!colorTex || !depthTex ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(colorTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return fail("null_d3d_cube_tex");
        }

        colorTex->GetDesc(&out.colorDesc);
        depthTex->GetDesc(&out.depthDesc);
        if (out.colorDesc.ArraySize != kCubeFaces || out.depthDesc.ArraySize != kCubeFaces ||
            out.colorDesc.Width != out.colorDesc.Height ||
            out.depthDesc.Width != out.colorDesc.Width ||
            out.depthDesc.Height != out.colorDesc.Height ||
            out.colorDesc.MipLevels == 0u || out.depthDesc.MipLevels == 0u) {
            return fail("desc_mismatch");
        }

        auto* liveColorSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbColorObj + kOffDx11TexSrvPrimary);
        if (liveColorSrv && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveColorSrv))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC csd{};
            liveColorSrv->GetDesc(&csd);
            out.colorSrvFormat = csd.Format;
        } else {
            out.colorSrvFormat = out.colorDesc.Format;
        }

        auto* liveDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        if (liveDepthSrv && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthSrv))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC dsd{};
            liveDepthSrv->GetDesc(&dsd);
            out.depthSrvFormat = dsd.Format;
        } else {
            out.depthSrvFormat = ResolveDepthSrvFormat(out.depthDesc.Format);
        }

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            const uintptr_t rtsObj = *reinterpret_cast<const uintptr_t*>(
                viewAddr + kOffViewEnvFaceRtsBase + static_cast<uintptr_t>(f) * 8ULL);
            if (!ru::seh::IsPlausibleUserPtr(rtsObj)) {
                return fail("null_face_rts");
            }
            auto* rtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(rtsObj + kOffDx11RtsRtv0);
            if (!rtv || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rtv))) {
                return fail("null_face_rtv");
            }
            out.faceRtvs[f] = rtv;
        }

        out.d3dCtx       = d3dCtx;
        out.liveColorTex = colorTex;
        out.liveDepthTex = depthTex;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return fail("seh_exception");
    }
}

bool ReadWantMipsSeh(uintptr_t wrsAddr) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return true;
        }
        return *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsDynEnvMipGenEnable) != 0u;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return true;
    }
}

bool CopyFreshColorFacesSeh(
    const PostEnvResources& res,
    const EnvD3dSnapshot& snap,
    uint32_t copyMask) noexcept {
    __try {
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((copyMask & (1u << f)) == 0u) {
                continue;
            }
            const UINT srcColorSub = D3D11CalcSubresource(0u, f, res.colorDesc.MipLevels);
            res.d3dCtx->CopySubresourceRegion(snap.raw->rawColorCube, f, 0u, 0u, 0u, res.liveColorTex, srcColorSub, nullptr);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

void FillEnvOptCb(
    EnvOptCB& cb,
    uint32_t resWidth,
    const uint32_t* faceList,
    uint32_t faceCount,
    uint32_t srcMipSize,
    uint32_t numOutMips,
    uint32_t activeFace,
    const float curPos[3],
    const float faceCapPos[kCubeFaces][3]) noexcept {
    cb = EnvOptCB{};
    cb.projAndRes[0] = kEnvProjKz;
    cb.projAndRes[1] = kEnvProjNegKw;
    cb.projAndRes[2] = 1.0f / static_cast<float>(resWidth);
    cb.projAndRes[3] = 0.0f;
    cb.tailParams[0] = srcMipSize;
    cb.tailParams[1] = numOutMips;
    cb.tailParams[2] = activeFace;
    cb.tailParams[3] = 0u;
    for (uint32_t i = 0u; i < faceCount && i < kCubeFaces; ++i) {
        cb.faces[i >> 2u][i & 3u] = faceList[i];
    }
    for (uint32_t k = 0u; k < kCubeFaces; ++k) {
        cb.faceDelta[k][0] = curPos[0] - faceCapPos[k][0];
        cb.faceDelta[k][1] = curPos[1] - faceCapPos[k][1];
        cb.faceDelta[k][2] = curPos[2] - faceCapPos[k][2];
        cb.faceDelta[k][3] = 0.0f;
    }
}

void ReprojectStaleFacesDrawSeh(
    const PostEnvResources& res,
    const EnvD3dSnapshot& snap,
    uint32_t staleMask,
    const float curPos[3],
    const float faceCapPos[kCubeFaces][3]) noexcept {
    __try {
        // Detach Frostbite's depth DSV before binding liveDepthCube/liveDepthArray as PS SRVs.
        res.d3dCtx->OMSetRenderTargets(0u, nullptr, nullptr);

        const D3D11_VIEWPORT vp = MakeViewport(res.colorDesc.Width, res.colorDesc.Width);

        res.d3dCtx->RSSetViewports(1u, &vp);
        res.d3dCtx->RSSetScissorRects(0u, nullptr);
        res.d3dCtx->RSSetState(snap.stat->passStates.rs);
        const FLOAT zeroBlend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        res.d3dCtx->OMSetBlendState(snap.stat->passStates.bs, zeroBlend, 0xFFFFFFFFu);
        res.d3dCtx->OMSetDepthStencilState(snap.stat->passStates.dss, 0u);
        res.d3dCtx->IASetInputLayout(nullptr);
        res.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        res.d3dCtx->VSSetShader(snap.stat->vs, nullptr, 0u);
        res.d3dCtx->PSSetShader(snap.stat->ps, nullptr, 0u);
        res.d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->PSSetConstantBuffers(0u, 1u, &snap.stat->cb);

        ID3D11ShaderResourceView* srvs[4] = {
            snap.raw->rawColorCubeSrv,
            snap.live->liveDepthCubeSrv,
            snap.raw->rawColorArraySrv,
            snap.live->liveDepthArraySrv,
        };
        res.d3dCtx->PSSetShaderResources(0u, 4u, srvs);
        ID3D11SamplerState* samps[2] = {snap.stat->linearClamp, snap.stat->pointClamp};
        res.d3dCtx->PSSetSamplers(0u, 2u, samps);

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((staleMask & (1u << f)) == 0u) {
                continue;
            }
            EnvOptCB cb{};
            FillEnvOptCb(cb, res.colorDesc.Width, nullptr, 0u, 0u, 0u, f, curPos, faceCapPos);
            if (!UpdateDynamicConstantBuffer(res.d3dCtx, snap.stat->cb, cb)) {
                continue;
            }

            ID3D11RenderTargetView* rtv = res.faceRtvs[f];
            res.d3dCtx->OMSetRenderTargets(1u, &rtv, nullptr);
            res.d3dCtx->Draw(3u, 0u);
        }

        ID3D11ShaderResourceView* nullSrvs[4]{};
        res.d3dCtx->PSSetShaderResources(0u, 4u, nullSrvs);
        res.d3dCtx->OMSetRenderTargets(0u, nullptr, nullptr);
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
    }
}

bool RunSpdMipgenSeh(
    const PostEnvResources& res,
    const EnvD3dSnapshot& snap,
    uint32_t dirtyMipMask) noexcept {
    __try {
        uint32_t faceList[kCubeFaces]{};
        uint32_t faceCount = 0u;
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((dirtyMipMask & (1u << f)) != 0u) {
                faceList[faceCount++] = f;
            }
        }
        if (faceCount == 0u) {
            return true;
        }

        const uint32_t width     = res.colorDesc.Width;
        const uint32_t mipLevels = res.colorDesc.MipLevels;
        const float    zeroPos[3] = {0.0f, 0.0f, 0.0f};
        const float    zeroCap[kCubeFaces][3]{};

        res.d3dCtx->CSSetSamplers(0u, 1u, &snap.stat->linearClamp);
        res.d3dCtx->CSSetConstantBuffers(0u, 1u, &snap.stat->cb);

        // Pass 1: mips 1..5 (32x32 tile per threadgroup, 1 bilinear tap per thread into 4 KB LDS).
        {
            EnvOptCB cb{};
            FillEnvOptCb(cb, width, faceList, faceCount, 0u, 0u, 0u, zeroPos, zeroCap);
            if (!UpdateDynamicConstantBuffer(res.d3dCtx, snap.stat->cb, cb)) {
                return false;
            }

            ID3D11UnorderedAccessView* uavs[5] = {
                snap.live->liveColorMipUavs[1],
                snap.live->liveColorMipUavs[2],
                snap.live->liveColorMipUavs[3],
                snap.live->liveColorMipUavs[4],
                snap.live->liveColorMipUavs[5],
            };
            res.d3dCtx->CSSetShader(snap.stat->csMips1To5, nullptr, 0u);
            res.d3dCtx->CSSetShaderResources(0u, 1u, &snap.live->liveColorMip0Srv);
            res.d3dCtx->CSSetUnorderedAccessViews(0u, 5u, uavs, nullptr);
            res.d3dCtx->Dispatch(width / 32u, width / 32u, faceCount);
            UnbindCsResources(res.d3dCtx, 1u, 5u);
        }

        // Pass 2 (and Pass 3 only for 2048x2048 mip 11): remaining tail mips starting from mip 6.
        uint32_t nextMip = 6u;
        while (nextMip < mipLevels) {
            const uint32_t srcMip = nextMip - 1u;
            const uint32_t srcDim = (width >> srcMip);
            const uint32_t rem    = mipLevels - nextMip;
            const uint32_t batch  = (rem > 5u) ? 5u : rem;

            ID3D11ShaderResourceView* srcSrv = (srcMip == 5u) ? snap.live->liveColorMip5Srv : snap.live->liveColorMip10Srv;
            if (!srcSrv) {
                return false;
            }

            EnvOptCB cb{};
            FillEnvOptCb(cb, width, faceList, faceCount, srcDim, batch, 0u, zeroPos, zeroCap);
            if (!UpdateDynamicConstantBuffer(res.d3dCtx, snap.stat->cb, cb)) {
                return false;
            }

            ID3D11UnorderedAccessView* uavs[5]{};
            for (uint32_t i = 0u; i < batch; ++i) {
                uavs[i] = snap.live->liveColorMipUavs[nextMip + i];
            }
            const uint32_t groups = (std::max)(1u, (srcDim >> 1u) / 16u);
            res.d3dCtx->CSSetShader(snap.stat->csTail, nullptr, 0u);
            res.d3dCtx->CSSetShaderResources(0u, 1u, &srcSrv);
            res.d3dCtx->CSSetUnorderedAccessViews(0u, 5u, uavs, nullptr);
            res.d3dCtx->Dispatch(groups, groups, faceCount);
            UnbindCsResources(res.d3dCtx, 1u, 5u);

            nextMip += batch;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

void OnDrawEnvPostLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    if (!g_activeEnv.active) {
        return;
    }

    const ActiveEnvDrawState env = g_activeEnv;
    g_activeEnv.active = false;

    const bool wantMips = ReadWantMipsSeh(static_cast<uintptr_t>(ctx.rax));

    PostEnvResources res{};
    const char* failTag = nullptr;
    if (!ExtractPostEnvResourcesSeh(static_cast<uintptr_t>(ctx.rbx), static_cast<uintptr_t>(ctx.r14), res, &failTag)) {
        if (!g_loggedPostFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn(
                "DynamicEnvmapOpt: ExtractPostEnvResourcesSeh failed (%s, color=%ux%u arr=%u mips=%u fmt=%u, depth=%ux%u arr=%u mips=%u fmt=%u).",
                failTag ? failTag : "unknown",
                res.colorDesc.Width, res.colorDesc.Height, res.colorDesc.ArraySize, res.colorDesc.MipLevels,
                static_cast<unsigned>(res.colorDesc.Format),
                res.depthDesc.Width, res.depthDesc.Height, res.depthDesc.ArraySize, res.depthDesc.MipLevels,
                static_cast<unsigned>(res.depthDesc.Format));
        }
        return;
    }

    if ((res.colorDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0u ||
        (res.depthDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u ||
        (res.colorDesc.Width & (res.colorDesc.Width - 1u)) != 0u ||
        res.colorDesc.MipLevels < 7u || res.colorDesc.MipLevels > kMaxEnvMips) {
        if (!g_loggedInitFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn(
                "DynamicEnvmapOpt: live targets missing required bind flags or mip range (colorBind=0x%X mips=%u, depthBind=0x%X, res=%u); using fallback mipgen.",
                res.colorDesc.BindFlags, res.colorDesc.MipLevels, res.depthDesc.BindFlags, res.colorDesc.Width);
        }
        return;
    }

    ID3D11Device* dev = nullptr;
    res.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    EnvD3dSnapshot snap{};
    const bool ready = AcquireEnvD3dSnapshot(
        dev, res.colorDesc.Width, res.colorDesc.Format, res.colorSrvFormat,
        res.colorDesc.MipLevels, res.liveColorTex, res.liveDepthTex,
        res.depthDesc.Format, res.depthSrvFormat, snap);
    dev->Release();
    if (!ready) {
        if (!g_loggedInitFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn(
                "DynamicEnvmapOpt: AcquireEnvD3dSnapshot failed (res=%u, colorFmt=%u srvFmt=%u mips=%u, depthFmt=%u srvFmt=%u).",
                res.colorDesc.Width,
                static_cast<unsigned>(res.colorDesc.Format),
                static_cast<unsigned>(res.colorSrvFormat),
                res.colorDesc.MipLevels,
                static_cast<unsigned>(res.depthDesc.Format),
                static_cast<unsigned>(res.depthSrvFormat));
        }
        return;
    }

    float    localFaceCapPos[kCubeFaces][3]{};
    uint32_t reprojMask    = 0u;
    uint32_t dirtyCopyMask = 0u;
    bool     allCachedNow  = false;
    AcquireSRWLockExclusive(&g_lock);
    if (g_cachedRes != res.colorDesc.Width || g_lastLiveColorTex != res.liveColorTex) {
        g_cachedRes         = res.colorDesc.Width;
        g_lastLiveColorTex  = res.liveColorTex;
        g_cachedFaceMask    = 0u;
        g_rawColorDirtyMask = 0u;
        g_allFacesCached    = false;
    }
    for (uint32_t f = 0u; f < kCubeFaces; ++f) {
        if ((env.freshMask & (1u << f)) != 0u) {
            g_faceCapPos[f][0]       = env.curPos[0];
            g_faceCapPos[f][1]       = env.curPos[1];
            g_faceCapPos[f][2]       = env.curPos[2];
            g_facePresentedPos[f][0] = env.curPos[0];
            g_facePresentedPos[f][1] = env.curPos[1];
            g_facePresentedPos[f][2] = env.curPos[2];
            g_cachedFaceMask |= (1u << f);
        }
    }
    g_rawColorDirtyMask |= env.freshMask;
    if (g_cachedFaceMask == kAllFacesMask) {
        g_allFacesCached = true;
    }
    allCachedNow = g_allFacesCached;
    std::memcpy(localFaceCapPos, g_faceCapPos, sizeof(localFaceCapPos));

    // Only reproject stale faces whose stored mip-0 anchor differs from env.curPos (> 1 cm).
    // Stationary frames skip both color copies and reprojection draws entirely.
    const uint32_t staleMask = (~env.freshMask) & kAllFacesMask;
    if (staleMask != 0u && allCachedNow) {
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((staleMask & (1u << f)) == 0u) {
                continue;
            }
            const float dx = env.curPos[0] - g_facePresentedPos[f][0];
            const float dy = env.curPos[1] - g_facePresentedPos[f][1];
            const float dz = env.curPos[2] - g_facePresentedPos[f][2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(distSq) || distSq > (0.01f * 0.01f)) {
                reprojMask |= (1u << f);
                g_facePresentedPos[f][0] = env.curPos[0];
                g_facePresentedPos[f][1] = env.curPos[1];
                g_facePresentedPos[f][2] = env.curPos[2];
            }
        }
    }
    if (reprojMask != 0u) {
        dirtyCopyMask = g_rawColorDirtyMask & kAllFacesMask;
    }
    ReleaseSRWLockExclusive(&g_lock);

    // 1. Deferred color-only DMA copy to rawColorCube only when reprojection is needed.
    if (dirtyCopyMask != 0u) {
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvCopy, true);
        const bool copied = CopyFreshColorFacesSeh(res, snap, dirtyCopyMask);
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvCopy, false);
        if (copied) {
            AcquireSRWLockExclusive(&g_lock);
            g_rawColorDirtyMask &= ~dirtyCopyMask;
            ReleaseSRWLockExclusive(&g_lock);
        }
    }

    // 2. Depth-guided parallax reprojection reading live depth directly (no depth copy).
    if (reprojMask != 0u) {
        ScopedD3D11State stateGuard(res.d3dCtx);
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvReproj, true);
        ReprojectStaleFacesDrawSeh(res, snap, reprojMask, env.curPos, localFaceCapPos);
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvReproj, false);
    }

    // 3. Single-pass bilinear-tap compute mipgen on dirty faces only (3 parked, 6 driving).
    bool mipsDone = false;
    if (wantMips) {
        const uint32_t dirtyMipMask = (env.freshMask | reprojMask) & kAllFacesMask;
        ScopedEnvComputeState csGuard(res.d3dCtx);
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvMips, true);
        mipsDone = RunSpdMipgenSeh(res, snap, dirtyMipMask);
        NotifyEnvmapGpuPass(res.d3dCtx, kPassKindEnvMips, false);
    }

    if (wantMips && mipsDone) {
        ctx.rip = kAddrDrawEnvMipsDone;
    }

    const int curResInt = static_cast<int>(res.colorDesc.Width);
    if (allCachedNow && g_lastLoggedRes.exchange(curResInt, std::memory_order_acq_rel) != curResInt) {
        log::Debug(
            "DynamicEnvmapOpt: active zero-copy depth + deferred color copy + SPD mipgen (%ux%u, mips=%u, fmt=%u, depthFmt=%u).",
            res.colorDesc.Width,
            res.colorDesc.Height,
            res.colorDesc.MipLevels,
            static_cast<unsigned>(res.colorDesc.Format),
            static_cast<unsigned>(res.depthDesc.Format));
    }
}

bool ResolveMismatchedDepthArraySliceSeh(
    uintptr_t depthTexAddr,
    uintptr_t rtDescAddr,
    uint32_t& outFirstArraySlice,
    uint32_t& outMipSlice) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(depthTexAddr) || !ru::seh::IsPlausibleUserPtr(rtDescAddr)) {
            return false;
        }
        const uint32_t depthMips = *reinterpret_cast<const uint32_t*>(depthTexAddr + kOffDx11TexMipCount);
        const uint32_t depthType = *reinterpret_cast<const uint32_t*>(depthTexAddr + kOffDx11TexType);
        if (depthMips != 1u || (depthType != 1u && depthType != 3u)) {
            return false;
        }
        const uintptr_t colorTex0Addr = *reinterpret_cast<const uintptr_t*>(rtDescAddr + kOffRtDescColorTarget0);
        if (!ru::seh::IsPlausibleUserPtr(colorTex0Addr)) {
            return false;
        }
        const uint32_t colorType = *reinterpret_cast<const uint32_t*>(colorTex0Addr + kOffDx11TexType);
        const uint32_t colorMips = *reinterpret_cast<const uint32_t*>(colorTex0Addr + kOffDx11TexMipCount);
        if (colorType != depthType || colorMips <= 1u) {
            return false;
        }
        const uint32_t subresource = *reinterpret_cast<const uint32_t*>(rtDescAddr + kOffRtDescSubresource);
        if ((subresource % colorMips) != 0u) {
            return false;
        }
        const uint32_t slice = subresource / colorMips;
        if (depthType == 1u && slice >= kCubeFaces) {
            return false;
        }
        outFirstArraySlice = slice;
        outMipSlice        = 0u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultInitRt, GetExceptionCode())) {
        return false;
    }
}

void OnInitRtDepthArraySliceMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    uint32_t slice = 0u;
    uint32_t mip   = 0u;
    if (ResolveMismatchedDepthArraySliceSeh(
            static_cast<uintptr_t>(ctx.rbx),
            static_cast<uintptr_t>(ctx.r13),
            slice,
            mip)) {
        ctx.rsi = slice;
        ctx.rdi = mip;
    }
}

void ShutdownDynamicEnvmapOpt() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        log::Warn("DynamicEnvmapOpt: active hook calls did not drain within 200 ms; retaining D3D11 resources.");
        return;
    }
    EnvD3dSnapshot stale{};
    {
        ru::SrwExclusiveLock lock(g_lock);
        ReleaseAllD3dResourcesLocked(stale);
        g_compileFailed = false;
        g_failedDevice  = nullptr;
    }
}

void InvalidateDynamicEnvmapCache() noexcept {
    g_forceFlush.store(true, std::memory_order_release);
}

} // namespace

void SetEnvmapGpuPassHook(EnvmapGpuPassHook hook) noexcept {
    g_envmapGpuPassHook.store(hook, std::memory_order_release);
}

void InstallDynamicEnvmapOpt() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        if (evt.envmapTargetsChanged) {
            InvalidateDynamicEnvmapCache();
        }
    });
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool pdataOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrBuildEnvFaceLoopMid,
            kAddrBuildDrawPassesBegin,
            kAddrBuildDrawPassesEnd,
            "WorldRenderer::buildDrawPasses (DynamicEnvmap)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawEnvLoopHead,
            kAddrDrawEnvLoopChunkBeg,
            kAddrDrawEnvLoopChunkEnd,
            "WorldRenderer::drawDynamicEnvmap (loop)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawEnvPostLoop,
            kAddrDrawEnvPostChunkBeg,
            kAddrDrawEnvPostChunkEnd,
            "WorldRenderer::drawDynamicEnvmap (post-loop)",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawEnvShadowEntry,
            kAddrDrawEnvShadowEnd,
            kSigDrawEnvShadowEntry,
            sizeof(kSigDrawEnvShadowEntry),
            "WorldRenderer::drawDynamicEnvmapShadow",
            true);

    if (!pdataOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    g_forceFlush.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200u);
    const bool hooksOk =
        tx.AddMidVerified(
            g_buildEnvFaceHook,
            kAddrBuildEnvFaceLoopMid,
            kSigBuildEnvFaceLoopMid,
            sizeof(kSigBuildEnvFaceLoopMid),
            &OnBuildEnvFaceLoopMid,
            "WorldRenderer::buildDrawPasses DynamicEnvmap face skip") &&
        tx.AddMidVerified(
            g_buildEnvShadowHook,
            kAddrBuildEnvShadowMid,
            kSigBuildEnvShadowMid,
            sizeof(kSigBuildEnvShadowMid),
            &OnBuildEnvShadowMid,
            "WorldRenderer::buildDrawPasses DynamicEnvmapShadow skip") &&
        tx.AddMidVerified(
            g_drawEnvLoopHook,
            kAddrDrawEnvLoopHead,
            kSigDrawEnvLoopHead,
            sizeof(kSigDrawEnvLoopHead),
            &OnDrawEnvLoopHeadMid,
            "WorldRenderer::drawDynamicEnvmap loop skip") &&
        tx.AddMidVerified(
            g_drawEnvPostHook,
            kAddrDrawEnvPostLoop,
            kSigDrawEnvPostLoop,
            sizeof(kSigDrawEnvPostLoop),
            &OnDrawEnvPostLoopMid,
            "WorldRenderer::drawDynamicEnvmap parallax reproject") &&
        tx.AddInline(
            g_drawEnvShadowHook,
            kAddrDrawEnvShadowEntry,
            reinterpret_cast<void*>(&Hooked_DrawDynamicEnvmapShadow),
            "WorldRenderer::drawDynamicEnvmapShadow");

    if (!hooksOk) {
        log::Error("DynamicEnvmapOpt: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();
    ru::events::RegisterOnCleanExit(&ShutdownDynamicEnvmapOpt);

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrCreateEnvTargetsRootBeg,
            kAddrCreateEnvTargetsRootBeg,
            kAddrCreateEnvTargetsRootEnd,
            "WorldRenderer::createDynamicEnvmapTargets (color UAV bind flag)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrCreateEnvDepthMipPatch,
            kAddrCreateEnvTargetsChunk2Beg,
            kAddrCreateEnvTargetsChunk2End,
            "WorldRenderer::createDynamicEnvmapTargets (depth SRV + mipCount=1)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrInitRtDepthArraySliceMid,
            kAddrInitRtChunk3Beg,
            kAddrInitRtChunk3End,
            "Dx11RenderTarget::initFromTextures (depth array slice)",
            true)) {
        ru::hooks::HookTransaction targetPatchTx;
        targetPatchTx.SetDrainCounter(&g_activeCalls, 200u);
        // Install DSV slice decoder before forcing depthCube mipCount = 1 so no concurrent
        // createRenderTarget call can observe mipCount = 1 without the matching array-slice fix.
        const bool targetPatchOk =
            targetPatchTx.AddMidVerified(
                g_initRtDepthSliceHook,
                kAddrInitRtDepthArraySliceMid,
                kSigInitRtDepthArraySliceMid,
                sizeof(kSigInitRtDepthArraySliceMid),
                &OnInitRtDepthArraySliceMid,
                "Dx11RenderTarget::initFromTextures depth array slice") &&
            targetPatchTx.AddBytePatchVerified(
                kAddrCreateEnvColorBindPatch,
                kExpectedCreateEnvColorBind,
                kPatchedCreateEnvColorBind,
                sizeof(kPatchedCreateEnvColorBind),
                "WorldRenderer::createDynamicEnvmapTargets color UAV bind flag") &&
            targetPatchTx.AddBytePatchVerified(
                kAddrCreateEnvDepthBindPatch,
                kExpectedCreateEnvDepthBind,
                kPatchedCreateEnvDepthBind,
                sizeof(kPatchedCreateEnvDepthBind),
                "WorldRenderer::createDynamicEnvmapTargets depth SRV bind flag") &&
            targetPatchTx.AddBytePatchVerified(
                kAddrCreateEnvDepthMipPatch,
                kExpectedCreateEnvDepthMip,
                kPatchedCreateEnvDepthMip,
                sizeof(kPatchedCreateEnvDepthMip),
                "WorldRenderer::createDynamicEnvmapTargets depth mipCount=1");
        if (targetPatchOk) {
            targetPatchTx.Commit();
            log::Debug("DynamicEnvmapOpt: enabled color cubemap UAV, depth cubemap SRV, and depth mipCount = 1.");
        } else {
            targetPatchTx.Rollback();
            log::Warn("DynamicEnvmapOpt: cubemap target bind/mip patch verification failed; rolled back.");
        }
    }

    for (const auto& s : kEnvOptShaders) {
        PrecompileHlslShaderAsync("DynamicEnvmapOpt", s.src, s.srcLen, s.sourceName, s.entryPoint, s.target);
    }

    log::Debug("DynamicEnvmapOpt: armed 3 sides/frame (half-rate) amortization + depth-guided cubemap parallax reprojection.");
}

} // namespace ru::display
