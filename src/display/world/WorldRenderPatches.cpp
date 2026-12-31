// SPDX-License-Identifier: MIT
#include "display/world/WorldRenderPatches.h"
#include "display/rhi/D3d11Helpers.h"
#include "display/temporal/RenderPipeline.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"

#include <d3d11_1.h>
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 ReadOnlyDepthEnable (+0x115) & DecalVolumeRenderer DSV fix:
// - WorldRenderer::WorldRenderer (.pdata 0x1406BC3A0..0x1406BCB89) hardcodes ReadOnlyDepthEnable=0
//   at 0x1406BC5AB right above DecalVolumeEnable=1 (0x1406BC5B9), forcing Frostbite to allocate a
//   duplicate 4K D24S8 depth texture (view+0x508) and CopyResource the full depth buffer after GBuffer
//   (~0.54 ms GPU at native 4K).
// - Root cause: WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418) creates view+0x198
//   (DecalVolumeRenderer's sole RenderTargetSet, bound at drawView 0x1406DF51A) with readOnlyDepth=0
//   at 0x1406CBF55 even though DecalVolumeRenderer::render hardcodes DepthWriteMask=0 and binds the
//   depth buffer as a PS SRV. Every other post-GBuffer RTS (+0x1B0, +0x30, +0x38, +0x70, +0x1C8)
//   already honors ReadOnlyDepthEnable, and WorldRenderer::validateSettings (0x1406F5850) still
//   clamps ReadOnlyDepthEnable=0 automatically on <DX11 feature levels.
constexpr uintptr_t kAddrWorldRendererCtor             = 0x1406BC3A0ULL;
constexpr uintptr_t kAddrWorldRendererCtorEnd          = 0x1406BCB89ULL;
constexpr uintptr_t kAddrWorldRendererCtorRoDepth      = 0x1406BC5ABULL;
constexpr uint8_t kSigWorldRendererCtor[16]            = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
};
constexpr uint8_t kExpectedWorldRendererRoDepth0[7]    = { 0xC6, 0x80, 0x15, 0x01, 0x00, 0x00, 0x00 };
constexpr uint8_t kPatchedWorldRendererRoDepth1[7]     = { 0xC6, 0x80, 0x15, 0x01, 0x00, 0x00, 0x01 };

constexpr uintptr_t kAddrWorldRendererPrepareView      = ru::frostbite::render::kAddrPrepareViewBegin;
constexpr uintptr_t kAddrWorldRendererPrepareViewEnd   = ru::frostbite::render::kAddrPrepareViewEnd;
constexpr uintptr_t kAddrPrepareViewDecalVolRoDepth    = 0x1406CBF55ULL;
constexpr uint8_t kBytesPrepareViewDecalVolRoDepth[16] = {
    0x88, 0x85, 0x70, 0x02, 0x00, 0x00, // mov byte ptr [rbp + 0x270], al (readOnlyDepth)
    0x0F, 0xB6, 0x45, 0x21,             // movzx eax, byte ptr [rbp + 0x21]
    0x88, 0x85, 0x71, 0x02, 0x00, 0x00, // mov byte ptr [rbp + 0x271], al (readOnlyStencil)
};
constexpr size_t kOffWorldRendererSettings             = ru::frostbite::render::kOffWorldRendererSettings;
constexpr size_t kOffWrsReadOnlyDepthEnable            = ru::frostbite::render::kOffWrsReadOnlyDepthEnable;

// Verified NFS14.exe v1.4.0.0 x64 WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418)
// legacy SSAO half-res ping-pong allocation (0x1406CC055..0x1406CC336):
//   Unconditionally allocates two (W/2 x H/2) ARGB8888 textures (view+0x1E0, view+0x1E8) and
//   two matching Dx11RenderTarget views (view+0x1D0, view+0x1D8) on every prepareView even when
//   DynamicAOMethod != SSAO or DynamicAOEnable == 0 (3.96 MiB @ 1080p / 15.82 MiB @ 4K per view).
//   WorldRenderer::drawView only consumes these four slots when DynamicAOEnable != 0 and
//   DynamicAOMethod == 0 (SSAO, reachable via the Medium preset or menu selection), and
//   PostProcessSystem::checkSettingsChanged (0x1405DB6D0) already triggers prepareView whenever
//   GlobalPostProcessSettings.DynamicAOEnable (+0x201) or DynamicAOMethod (+0x16C) changes.
constexpr uintptr_t kAddrPrepareViewSsaoStart          = 0x1406CC055ULL;
constexpr uintptr_t kAddrPrepareViewSsaoResume         = 0x1406CC337ULL;
constexpr uint8_t kBytesPrepareViewSsaoStart[11]       = {
    0x48, 0xC7, 0x85, 0x04, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, // mov qword ptr [rbp + 0x304], 1
};
constexpr uint8_t kBytesPrepareViewSsaoResume[20]      = {
    0x48, 0x8B, 0x86, 0xC8, 0x00, 0x00, 0x00, // mov rax, qword ptr [rsi + 0xc8]
    0x41, 0xBD, 0x17, 0x00, 0x00, 0x00,       // mov r13d, 0x17
    0x44, 0x38, 0xB0, 0x06, 0x01, 0x00, 0x00, // cmp byte ptr [rax + 0x106], r14b
};
constexpr size_t kOffWorldRendererPostProcess          = 0xA8ULL;
constexpr size_t kOffPostProcessLiveGpps               = 0x08ULL;
constexpr size_t kOffPostProcessPendingGpps            = 0x10ULL;
constexpr size_t kOffGppsDynamicAoMethod               = 0x16CULL;
constexpr size_t kOffGppsDynamicAoEnable               = 0x201ULL;
constexpr size_t kOffGppsHbaoHalfResEnable             = 0x208ULL;
constexpr size_t kOffGppsHbaoHalfResDepthEnable        = 0x209ULL;
constexpr size_t kOffViewSsaoRts0                      = 0x1D0ULL;
constexpr size_t kOffViewSsaoRts1                      = 0x1D8ULL;
constexpr size_t kOffViewSsaoTex0                      = 0x1E0ULL;
constexpr size_t kOffViewSsaoTex1                      = 0x1E8ULL;
constexpr size_t kOffViewHbaoHalfLinZTex               = 0x538ULL;
constexpr size_t kOffViewHbaoHalfLinZRts               = 0x540ULL;

// Verified NFS14.exe v1.4.0.0 x64 WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418)
// HBAO half-res linear depth allocation (0x1406CB35C..0x1406CB451) and
// PostProcessSystem::checkSettingsChanged (.pdata 0x1405DB6D0..0x1405DB827):
//   WorldRenderer::drawView (0x1406E049F..0x1406E0518) already skips downsampleLinearDepth when
//   HbaoHalfResEnable (+0x208) == 0 or HbaoHalfResDepthEnable (+0x209) == 0 and falls back to
//   full-res linear depth (view+0x518), yet prepareView unconditionally allocates view+0x538 and
//   view+0x540 (1.98 MiB @ 1080p / 7.91 MiB @ 4K per view at R32F).
//   Because checkSettingsChanged does not watch +0x208/+0x209, hook it alongside the skip so
//   toggling between half-res HBAO and HBAO Full / GTAO allocates or releases both slots live.
constexpr uintptr_t kAddrPrepareViewHbaoHalfLinZStart  = 0x1406CB35CULL;
constexpr uintptr_t kAddrPrepareViewHbaoHalfLinZResume = 0x1406CB452ULL;
constexpr uint8_t kBytesPrepareViewHbaoHalfLinZStart[11] = {
    0x8B, 0x83, 0xB0, 0x29, 0x03, 0x00, // mov eax, dword ptr [rbx + 0x329b0]
    0xD1, 0xE8,                         // shr eax, 1
    0x89, 0x45, 0x40,                   // mov dword ptr [rbp + 0x40], eax
};
constexpr uint8_t kBytesPrepareViewHbaoHalfLinZResume[19] = {
    0x45, 0x85, 0xFF,                         // test r15d, r15d
    0x0F, 0x84, 0x82, 0x03, 0x00, 0x00,       // je   0x1406cb7dd
    0x48, 0x8D, 0x7B, 0x18,                   // lea  rdi, [rbx + 0x18]
    0x41, 0xBC, 0x0F, 0x00, 0x00, 0x00,       // mov  r12d, 0x0f
};
constexpr uintptr_t kAddrCheckPpSettingsChanged        = 0x1405DB6D0ULL;
constexpr uintptr_t kAddrCheckPpSettingsChangedEnd     = 0x1405DB827ULL;
constexpr uint8_t kSigCheckPpSettingsChanged[16]       = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0x51, 0x10, 0x48, 0x8B,
};

using FnFbRelease = void(__fastcall*)(void* obj);

// Verified NFS14.exe v1.4.0.0 x64 Screen-Space Subsurface Scattering (SSSS) drop:
//   WorldRenderSettings.SubSurfaceScatteringEnable (+0x2AE) defaults to false in
//   WorldRenderSettings::ctor (0x1413272E0) and is only enabled by Graphics.lua wiring
//   LightScatteringEnabled to it on High/Ultra (it drives no volumetric light scattering).
//   All four patches apply atomically in one transaction:
//     1) 0x1406CA464 (prepareView): keep HDR ABGR16F count at 1 or 2 instead of bumping to 3,
//        dropping view+0x118 (15.82 MiB @ 1080p / 63.28 MiB @ 4K per view).
//     2) 0x1406CB67E (prepareView): skip per-HDR-target SSSS RTV wrappers (view+0x18/+0x20/+0x28).
//     3) 0x1406CB942 (prepareView): skip 2-MRT SSSS RTV wrappers (view+0x68/+0x70).
//     4) 0x1406D0705 (setupView): force view+0x327AA = 0 so LightTileCs stays 1-UAV,
//        DeferredOutdoorLightTile stays 1-MRT, and drawSubSurfaceScattering is never entered.
constexpr uintptr_t kAddrPrepareViewSsssHdrCount       = 0x1406CA464ULL;
constexpr uintptr_t kAddrPrepareViewSsssHdrRtvBranch   = 0x1406CB67EULL;
constexpr uintptr_t kAddrPrepareViewSsssMrtRtvStart    = 0x1406CB942ULL;
constexpr uintptr_t kAddrSetupViewChunkBegin           = 0x1406D0529ULL;
constexpr uintptr_t kAddrSetupViewChunkEnd             = 0x1406D0ECDULL;
constexpr uintptr_t kAddrSetupViewSsssBranch           = 0x1406D0705ULL;

constexpr uint8_t kExpectedSsssHdrCount[4]             = { 0x44, 0x0F, 0x45, 0xFF };                   // cmovne r15d, edi
constexpr uint8_t kPatchedSsssHdrCount[4]              = { 0x90, 0x90, 0x90, 0x90 };                   // nop x4
constexpr uint8_t kExpectedSsssHdrRtvBranch[6]         = { 0x0F, 0x84, 0xCB, 0x00, 0x00, 0x00 };       // je  0x1406cb74f
constexpr uint8_t kPatchedSsssHdrRtvBranch[6]          = { 0xE9, 0xCC, 0x00, 0x00, 0x00, 0x90 };       // jmp 0x1406cb74f; nop
constexpr uint8_t kExpectedSsssMrtRtvStart[5]          = { 0x4C, 0x89, 0x6C, 0x24, 0x34 };             // mov [rsp+0x34], r13
constexpr uint8_t kPatchedSsssMrtRtvSkip[5]            = { 0xE9, 0xFB, 0x00, 0x00, 0x00 };             // jmp 0x1406cba42
constexpr uint8_t kExpectedSetupViewSsssBranch[2]      = { 0x74, 0x0D };                               // je  0x1406d0714
constexpr uint8_t kPatchedSetupViewSsssBranch[2]       = { 0xEB, 0x0D };                               // jmp 0x1406d0714

// Verified NFS14.exe v1.4.0.0 x64 stock motion-blur teardown and wheel radial-blur decouple:
//   1) 0x1406CA422..0x1406CA42B (prepareView): skip MotionBlurEnable (+0x106) bump of HDR target count
//      from 1 -> 2 so HDR 1 (view+0x110) allocates only when SpriteDofEnable (+0x1FC) != 0 or m_gBufferLayout == 2.
//   2) 0x1406CC344 (prepareView): release any stale view+0x1C8/+0x1C0/+0x1B8 velocity targets and skip to 0x1406CC508.
//   3) 0x1406D0757 (setupView): force view+0x3279F = 0 (motionBlurEnabled = false) so buildDrawPasses skips
//      worldVelocity / worldMotionBlurMask and routes worldMainTransparent and worldFgTransparent to HDR 0.
//   4) 0x1406E24BD (drawRootView): null-guard view+0x1B8 before drawSmaa when SmaaVelocityReprojectionEnable != 0.
//   5) 0x1406E18FC (drawRootView): run PostProcess::drawRadialMotionBlur (0x1406A5110) onto HDR 0 before
//      worldMainTransparent when MotionBlurEnable, vem.MotionBlurEnable, frame time, and wheel vector gates pass.
constexpr uintptr_t kAddrPrepareViewHdr1MotionBlurCmp    = 0x1406CA422ULL;
constexpr uintptr_t kAddrPrepareViewHdr1MotionBlurJne    = 0x1406CA429ULL;
constexpr uintptr_t kAddrPrepareViewVelTargetsStart      = 0x1406CC344ULL;
constexpr uintptr_t kAddrPrepareViewVelTargetsResume     = 0x1406CC508ULL;
constexpr uintptr_t kAddrSetupViewMotionBlurFlagStore    = 0x1406D0757ULL;
constexpr uintptr_t kAddrDrawRootViewStart               = ru::frostbite::render::kAddrDrawRootViewBegin;
constexpr uintptr_t kAddrDrawRootViewEnd                 = ru::frostbite::render::kAddrDrawRootViewEnd;
constexpr uintptr_t kAddrDrawRootViewPreTransparent      = 0x1406E18FCULL;
constexpr uintptr_t kAddrDrawRootViewSmaaVelRead         = 0x1406E24BDULL;
constexpr uintptr_t kAddrDrawRootViewSmaaVelNull         = 0x1406E24E4ULL;
constexpr uintptr_t kAddrDrawRadialMotionBlur            = 0x1406A5110ULL;
constexpr uintptr_t kAddrDrawRadialMotionBlurEnd         = 0x1406A5177ULL;
constexpr uintptr_t kAddrGetPpsRadialBlurTex             = 0x1410A73E0ULL;

constexpr uint8_t kBytesPrepareViewHdr1MbCmp[9] = {
    0x80, 0xB8, 0x06, 0x01, 0x00, 0x00, 0x00, // cmp byte ptr [rax + 0x106], 0
    0x75, 0x25,                               // jne 0x1406ca450
};
constexpr uint8_t kExpectedPrepareViewHdr1MbJne[2] = { 0x75, 0x25 };
constexpr uint8_t kPatchedPrepareViewHdr1MbNop[2]  = { 0x90, 0x90 };

constexpr uint8_t kBytesPrepareViewVelTargetsStart[24] = {
    0x44, 0x38, 0xB0, 0x06, 0x01, 0x00, 0x00,             // cmp byte ptr [rax + 0x106], r14b
    0x0F, 0x84, 0xB7, 0x01, 0x00, 0x00,                   // je  0x1406cc508
    0x48, 0xC7, 0x85, 0x04, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
};
constexpr uint8_t kBytesPrepareViewVelTargetsResume[7] = {
    0x48, 0x8B, 0x8E, 0xC8, 0x00, 0x00, 0x00,             // mov rcx, qword ptr [rsi + 0xc8]
};
constexpr uint8_t kBytesSetupViewMotionBlurFlagStore[19] = {
    0x88, 0x45, 0xAF,             // mov byte ptr [rbp - 0x51], al
    0x8D, 0x41, 0xFF,             // lea eax, [rcx - 1]
    0x83, 0xF8, 0x02,             // cmp eax, 2
    0x8D, 0x41, 0xFC,             // lea eax, [rcx - 4]
    0x0F, 0x96, 0x45, 0xB3,       // setbe byte ptr [rbp - 0x4d]
    0x83, 0xF8, 0x01,             // cmp eax, 1
};
constexpr uint8_t kBytesDrawRootViewPreTransparent[15] = {
    0x49, 0x83, 0x7C, 0x24, 0x50, 0x00,       // cmp qword ptr [r12 + 0x50], 0
    0x74, 0x31,                               // je  0x1406e1935
    0x80, 0xBE, 0x9F, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [rsi + 0x3279f], 0
};
constexpr uint8_t kBytesDrawRootViewSmaaVelRead[16] = {
    0x48, 0x8B, 0x9E, 0xB8, 0x01, 0x00, 0x00, // mov rbx, qword ptr [rsi + 0x1b8]
    0x48, 0x89, 0x5D, 0xA0,                   // mov qword ptr [rbp - 0x60], rbx
    0x48, 0x85, 0xDB,                         // test rbx, rbx
    0x74, 0x09,                               // je  0x1406e24d6
};
constexpr uint8_t kBytesDrawRootViewSmaaVelNull[9] = {
    0x33, 0xC0,                               // xor eax, eax
    0x8B, 0xC8,                               // mov ecx, eax
    0x48, 0x89, 0x45, 0xA0,                   // mov qword ptr [rbp - 0x60], rax
    0x48,
};
constexpr uint8_t kSigDrawRadialMotionBlur[16] = {
    0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x49, 0x8D,
};
constexpr uint8_t kBytesGetPpsRadialBlurTex[5] = {
    0x48, 0x8B, 0x41, 0x38, 0xC3, // mov rax, qword ptr [rcx + 0x38]; ret
};

constexpr size_t kOffWrRacingFeatures              = 0x0168ULL;
constexpr size_t kOffWrDeltaTime                   = ru::frostbite::render::kOffWorldRendererDeltaTime;
constexpr size_t kOffWrsMotionBlurMaxFrameTime     = 0x0094ULL;
constexpr size_t kOffWrsMotionBlurEnable           = ru::frostbite::render::kOffWrsMotionBlurEnable;
constexpr size_t kOffViewHdr0Tex                   = ru::frostbite::render::kOffViewHdr0Tex;
constexpr size_t kOffViewHdr1Tex                   = 0x0110ULL;
constexpr size_t kOffViewVelocityTex               = 0x01B8ULL;
constexpr size_t kOffViewVelocityRts               = 0x01C0ULL;
constexpr size_t kOffViewVelocityRoDepthRts        = 0x01C8ULL;
constexpr size_t kOffViewIndex                     = ru::frostbite::render::kOffViewIndex;
constexpr size_t kOffViewCurrRenderView            = ru::frostbite::render::kOffViewCurrRenderView;
constexpr size_t kOffViewIsCameraCut               = ru::frostbite::render::kOffViewIsCameraCut;
constexpr size_t kOffViewVemMotionBlurEnable       = 0x324F4ULL;
constexpr size_t kOffDx11TextureD3dTex             = ru::frostbite::render::kOffDx11TextureD3dRes;
constexpr size_t kOffDx11TextureSrv                = ru::frostbite::render::kOffDx11TextureSrv;
constexpr size_t kOffRfViewStride                  = 0x37070ULL;
constexpr size_t kOffRfRadialWheelBegin            = 0x23080ULL;
constexpr size_t kOffRfRadialWheelEnd              = 0x23088ULL;
constexpr uint32_t kMaxWorldRendererViews          = 2u;

// VisualEnvironment sky/static-envmap offsets (shared by VemUpdate & SkyEnvmap::draw):
constexpr size_t    kOffVeProceduralSky            = 0x0310ULL;
constexpr size_t    kVeProceduralSkySize           = 0x00B0ULL;
constexpr size_t    kOffVeProceduralSkyEnable      = 0x03B8ULL;
constexpr size_t    kOffVeSkyGradientTex           = 0x0F10ULL;
constexpr size_t    kOffVePanoramicTex             = 0x0F30ULL;
constexpr size_t    kOffVePanoramicAlphaTex        = 0x0F50ULL;
constexpr size_t    kOffVeCloudLayer0Tex           = 0x0F70ULL;
constexpr size_t    kOffVeCloudLayer1Tex           = 0x0F78ULL;
constexpr size_t    kOffVeCloudLayerMaskTex        = 0x0F80ULL;
constexpr size_t    kOffVeStaticEnvmapTex0         = 0x0FF0ULL;
constexpr size_t    kOffVeStaticEnvmapTex1         = 0x0FF8ULL;
constexpr size_t    kOffVeStaticEnvmapTex2         = 0x1000ULL;
constexpr size_t    kOffVeStaticEnvmapTex3         = 0x1008ULL;
constexpr size_t    kOffVeSkyBlendTexCount         = 0x1038ULL;
constexpr size_t    kOffVeSkyBlendVis0             = 0x103CULL;
constexpr size_t    kOffVeSkyBlendVis1             = 0x1040ULL;
constexpr size_t    kOffVeSkyGradBlend             = 0x1074ULL;
constexpr size_t    kOffVeSkyEnvmapDirty           = 0x10F8ULL;
constexpr size_t    kOffVeProceduralSkyDirty       = 0x10F9ULL;

// Verified NFS14.exe v1.4.0.0 x64 VisualEnvironmentManager::update (.pdata 0x1406F3F60..0x1406F5196):
//   Clears both ve->skyEnvmapDirty (+0x10F8) and ve->proceduralSkyGradientDirty (+0x10F9) via a
//   16-bit zero store at 0x1406F3FCD, then only memcmps Sky (+0x200), ProceduralSky (+0x310, 0xB0 B),
//   and Enlighten (+0x0B0) at 0x1406F4FEB..0x1406F5053. It never compares the resolved sky/staticEnvmap
//   texture pointers (+0x0F10..+0x1008), skyBlendTextureCount (+0x1038), or blend weights
//   (+0x103C/+0x1040/+0x1074), and ticks during level load or early returns in
//   GameRenderer::createUpdateJob drop single-frame dirty bits before the render thread consumes them.
//   Because SkyRenderer::createProceduralSkyTexture (0x1406CA0A0) initializes the 1x128 gradient
//   texture (SkyRenderer+0x180) to solid white (0xFFFFFFFF), dropping +0x10F9 during load leaves
//   both sky rendering and SkyEnvmap cubemap bakes sampling solid white until ProceduralSky changes
//   again. Compare the live VisualEnvironment against the last state actually baked by SkyEnvmap::draw
//   and the last ProceduralSky block actually uploaded to SkyRenderer+0x180, keeping both dirty flags
//   armed until the render thread consumes them.
constexpr uintptr_t kAddrVemUpdate                 = 0x1406F3F60ULL;
constexpr uintptr_t kAddrVemUpdateEnd              = 0x1406F5196ULL;
constexpr uint8_t kSigVemUpdate[16]                = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x88,
};
constexpr size_t kOffVemVisualEnvironment          = 0x1150ULL;

// Verified NFS14.exe v1.4.0.0 x64 SkyRenderer::updateProceduralSkyGradient
// (root .pdata 0x1406F5510..0x1406F5549):
//   Locks and uploads the 1x128 procedural sky gradient texture at SkyRenderer+0x180 from
//   VisualEnvironment+0x310 (0xB0 bytes) when VisualEnvironment+0x3B8 (Enable) != 0. Must run on
//   the render thread (calls Dx11RenderDevice::lock). SkyRenderer::drawSkyInternal only calls it
//   when ve+0x10F9 != 0, and SkyRenderer::drawCubemap (called earlier by SkyEnvmap::draw) never
//   calls it at all. Track the last uploaded ProceduralSky block and pre-upload on the render thread
//   inside SkyEnvmap::draw whenever the active texture or ProceduralSky block is stale.
constexpr uintptr_t kAddrSkyUpdateProcGradient     = 0x1406F5510ULL;
constexpr uintptr_t kAddrSkyUpdateProcGradientEnd  = 0x1406F5549ULL;
constexpr uint8_t kSigSkyUpdateProcGradient[16]    = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x56,
    0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00, 0x48,
};
constexpr size_t kOffSkyEnvmapSkyRenderer          = 0x00B8ULL;
constexpr size_t kOffSkyRendererProcSkyTex         = 0x0180ULL;

// Verified NFS14.exe v1.4.0.0 x64 SkyEnvmap::draw (root .pdata 0x1406E3F00..0x1406E3F88):
//   On single-GPU systems, when m_dirtyFlag (+0xD0) == 1 and (++m_frameParityCounter) is even,
//   SkyEnvmap::draw renders all 6 faces of m_skyEnvmapCube (radiosity=0), convolves the stale
//   m_radiositySkyCube, and clears m_dirtyFlag = 0 without ever updating m_radiositySkyCube
//   (radiosity=1). Track whether radiosity=1 already ran for the current dirty cycle; if an
//   even-parity dirty flush clears m_dirtyFlag without a preceding radiosity=1 pass, run one
//   odd-parity follow-up pass via m_forceUpdateGpuCount (+0xCC) = 1 so both cubemaps stay synced.
constexpr uintptr_t kAddrSkyEnvmapDraw             = 0x1406E3F00ULL;
constexpr uintptr_t kAddrSkyEnvmapDrawEnd          = 0x1406E3F88ULL;
constexpr uint8_t kSigSkyEnvmapDraw[16]            = {
    0x40, 0x53, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
    0xEC, 0x40, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x0D,
};
constexpr size_t kOffSkyEnvmapRadiositySkyCube     = 0x0078ULL;
constexpr size_t kOffSkyEnvmapRenderSettings       = 0x00C0ULL;
constexpr size_t kOffSkyEnvmapNextFaceIndex        = 0x00C8ULL;
constexpr size_t kOffSkyEnvmapForceUpdateGpuCount  = 0x00CCULL;
constexpr size_t kOffSkyEnvmapDirtyFlag            = 0x00D0ULL;
constexpr size_t kOffSkyEnvmapFrameParityCounter   = 0x00D4ULL;
constexpr size_t kOffWrsSkyRadiosityConvolveEnable = 0x02BFULL;
constexpr size_t kDx11DeviceGetCapsSlot            = 8u; // Dx11RenderDevice::getCaps (+0x40, returns DxDeviceCaps* at +0x338)
constexpr size_t kOffDx11DeviceCapsGpuCount        = 0x000CULL;

// Verified NFS14.exe v1.4.0.0 x64 camera-space emitter foreground routing:
//   Lens-stuck camera emitters (water droplets, lens splatter, screen grunge/scratches,
//   shockwave lens dirt) have EmitterTemplateData::LocalSpace (+0x110) == 1 and
//   CameraSpace (+0x111) == 1 with default draw order and ForceFullRes == 0, so
//   EmitterQuadWPR places them into emitterQuadHalf or emitterQuadMain (Stage 13/21/22),
//   which run before post-AA Motion Blur and Diaphragm DoF. Loose near-camera dust/debris
//   emitters have LocalSpace == 0 and stay in half-res untouched.
//   1) Tag non-opaque LocalSpace + CameraSpace quad emitters with flags 0x0280 (ForceFullRes | 0x200)
//      in EmitterQuadRenderer::computeRenderFlags (0x1401FEB50). Because addVisibleInstances clears
//      0x200 whenever 0x80 is set and compares both bits before merging batches, tagged batches
//      never merge with world-space emitters and enter the full-res path in drawBatch.
//   2) In EmitterQuadWPR::drawBatch (0x140202190), redirect tagged main-view batches (viewType == 0)
//      into shaderContextForeground (Stage 24 worldFgTransparent), which runs after Motion Blur
//      and DoF in both FSR (deferred) and non-FSR paths.
//   3) In WorldRenderer::prepareDispatchLists (0x1406EDBB2), also append foreground draw lists
//      (category 1) to ViewDrawData::m_distortionLists (+0x420) so distortion-capable camera-lens
//      droplets keep their Stage 6 worldDistortion refraction pass in drawTonemap.
constexpr uintptr_t kAddrEmitterQuadComputeFlags    = 0x1401FEB50ULL;
constexpr uintptr_t kAddrEmitterQuadComputeFlagsEnd = 0x1401FEB5EULL;
constexpr uint8_t   kSigEmitterQuadComputeFlags[14] = {
    0x48, 0x83, 0xEC, 0x08,                         // sub rsp, 8
    0x4C, 0x8B, 0x8A, 0x98, 0x01, 0x00, 0x00,       // mov r9, qword ptr [rdx + 0x198]
    0x45, 0x33, 0xD2,                               // xor r10d, r10d
};
constexpr uintptr_t kAddrEmitterQuadDrawBatch       = 0x140202190ULL;
constexpr uintptr_t kAddrEmitterQuadDrawBatchEnd    = 0x1402034CCULL;
constexpr uint8_t   kSigEmitterQuadDrawBatch[15]    = {
    0x48, 0x8B, 0xC4,                               // mov rax, rsp
    0x55, 0x53, 0x56, 0x57,                         // push rbp; push rbx; push rsi; push rdi
    0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, // push r12..r15
};
constexpr uintptr_t kAddrBuildDrawPassesBegin       = ru::frostbite::render::kAddrBuildDrawPassesBegin;
constexpr uintptr_t kAddrBuildDrawPassesEnd         = ru::frostbite::render::kAddrBuildDrawPassesEnd;
constexpr uintptr_t kAddrBuildDrawPassesFgDistort   = 0x1406EDBB2ULL;
constexpr uint8_t   kBytesBuildDrawPassesFgDistort[18] = {
    0x48, 0x8B, 0x8F, 0x48, 0x08, 0x00, 0x00,       // mov rcx, qword ptr [rdi + 0x848]
    0x48, 0x8D, 0x41, 0x08,                         // lea rax, [rcx + 8]
    0x48, 0x89, 0x87, 0x48, 0x08, 0x00, 0x00,       // mov qword ptr [rdi + 0x848], rax
};
constexpr size_t   kOffEmitterInstanceTemplate      = 0x0198ULL;
constexpr size_t   kOffEmitterTemplateData          = 0x0008ULL;
constexpr size_t   kOffEmitterTemplateLocalSpace    = 0x0110ULL;
constexpr size_t   kOffEmitterTemplateCameraSpace   = 0x0111ULL;
constexpr size_t   kOffEmitterBatchRenderFlags      = 0x0014ULL;
constexpr size_t   kOffWorldViewDescType            = 0x0010ULL;
constexpr size_t   kOffViewDrawDataDistortEnd       = 0x0428ULL;
constexpr size_t   kOffViewDrawDataDistortCap       = 0x0430ULL;
constexpr uint16_t kEmitterFlagOpaque               = 0x0010u;
constexpr uint16_t kEmitterFlagCameraSpaceFgTag     = 0x0280u;

using FnGetPpsRadialBlurTex = void*(__fastcall*)(void* pps);
using FnDrawRadialMotionBlur = void(__fastcall*)(
    void* racingFeatures,
    void* renderContext,
    uint32_t viewIndex,
    void* renderView,
    void* hdrCopyDx11Tex,
    void* ppsRadialTex);

ru::seh::FaultSite g_patchMemFault{"WorldRenderPatches::MemoryAccess"};

ru::NoDestruct<SafetyHookMid>    g_prepareViewDecalVolRoDepthHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewSsaoPingPongHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewHbaoHalfLinZHook{};
ru::NoDestruct<SafetyHookInline> g_checkPpSettingsChangedHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewVelTargetsHook{};
ru::NoDestruct<SafetyHookMid>    g_setupViewMbFlagHook{};
ru::NoDestruct<SafetyHookMid>    g_drawRootViewPreTranspHook{};
ru::NoDestruct<SafetyHookMid>    g_drawRootViewSmaaVelHook{};
ru::NoDestruct<SafetyHookInline> g_skyEnvmapDrawHook{};
ru::NoDestruct<SafetyHookInline> g_vemUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_skyUpdateProcGradientHook{};
ru::NoDestruct<SafetyHookInline> g_emitterQuadComputeFlagsHook{};
ru::NoDestruct<SafetyHookInline> g_emitterQuadDrawBatchHook{};
ru::NoDestruct<SafetyHookMid>    g_buildDrawPassesFgDistortHook{};

struct SkyEnvmapTrackedState {
    uintptr_t skyTex[6]{};          // +0x0F10, +0x0F30, +0x0F50, +0x0F70, +0x0F78, +0x0F80
    uintptr_t staticEnvmapTex[4]{}; // +0x0FF0, +0x0FF8, +0x1000, +0x1008
    uint32_t  blendCount = 0u;      // +0x1038
    float     weights[3]{};         // +0x1074 (w0), +0x103C (w1), +0x1040 (w2)
    bool      valid      = false;
};

struct ProceduralSkyTrackedState {
    uintptr_t skyRenderer = 0ULL;
    uintptr_t procSkyTex  = 0ULL;
    uint8_t   data[kVeProceduralSkySize]{};
    bool      valid       = false;
};

struct SkyEnvmapTrackedPool {
    SRWLOCK                   lock = SRWLOCK_INIT;
    SkyEnvmapTrackedState     lastBaked{};
    uintptr_t                 lastRadiositySelf    = 0ULL;
    uintptr_t                 lastRadiosityCubeTex = 0ULL;
    SkyEnvmapTrackedState     lastRadiosityBaked{};
    ProceduralSkyTrackedState lastProcSky{};
    bool                      isMultiGpu           = false;
};

ru::NoDestruct<SkyEnvmapTrackedPool> g_skyEnvmapTracked{};

struct RadialBlurViewScratch {
    ID3D11Device*             dev    = nullptr;
    ID3D11Texture2D*          tex    = nullptr;
    ID3D11ShaderResourceView* srv    = nullptr;
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
    DXGI_FORMAT               format = DXGI_FORMAT_UNKNOWN;
    uint32_t                  parity = 0u;
    uint64_t                  shadowHeader[2][32]{};
};

struct RadialBlurScratchPool {
    SRWLOCK               lock = SRWLOCK_INIT;
    RadialBlurViewScratch views[kMaxWorldRendererViews]{};
};

ru::NoDestruct<RadialBlurScratchPool> g_radialBlurScratch{};

std::atomic<bool>      g_ssaoPingPongSkipLogged{false};
std::atomic<bool>      g_hbaoHalfLinZSkipLogged{false};
std::atomic<bool>      g_velTargetsSkipLogged{false};
std::atomic<uint32_t>  g_activePatchCalls{0};
std::atomic<bool>      g_vemSkyDirtyFixLogged{false};
std::atomic<bool>      g_vemProcSkyDirtyFixLogged{false};
std::atomic<bool>      g_skyEnvmapProcSkyUploadLogged{false};

uint8_t ReadWorldRendererRoDepthFlagSeh(uintptr_t worldRendererAddr) noexcept {
    uintptr_t wrsAddr = 0u;
    uint8_t flag = 0u;
    return (ru::seh::IsPlausibleUserPtr(worldRendererAddr) &&
            ru::seh::SafeRead(worldRendererAddr + kOffWorldRendererSettings, wrsAddr, &g_patchMemFault) &&
            ru::seh::SafeRead(wrsAddr + kOffWrsReadOnlyDepthEnable, flag, &g_patchMemFault))
        ? flag
        : 0u;
}

void OnPrepareViewDecalVolRoDepthMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ReadWorldRendererRoDepthFlagSeh(static_cast<uintptr_t>(ctx.rsi)) != 0u) {
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool ReadLiveGppsAddrSeh(uintptr_t worldRendererAddr, uintptr_t& outGppsAddr) noexcept {
    outGppsAddr = 0u;
    uintptr_t ppsAddr = 0u;
    return ru::seh::IsPlausibleUserPtr(worldRendererAddr) &&
           ru::seh::SafeRead(worldRendererAddr + kOffWorldRendererPostProcess, ppsAddr, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(ppsAddr) &&
           ru::seh::SafeRead(ppsAddr + kOffPostProcessLiveGpps, outGppsAddr, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(outGppsAddr);
}

bool ShouldKeepLegacySsaoTargetsSeh(uintptr_t worldRendererAddr) noexcept {
    uintptr_t gppsAddr = 0u;
    if (!ReadLiveGppsAddrSeh(worldRendererAddr, gppsAddr)) {
        return true;
    }
    uint8_t aoEnable = 1u;
    int32_t aoMethod = 0;
    if (!ru::seh::SafeRead(gppsAddr + kOffGppsDynamicAoEnable, aoEnable, &g_patchMemFault) ||
        !ru::seh::SafeRead(gppsAddr + kOffGppsDynamicAoMethod, aoMethod, &g_patchMemFault)) {
        return true;
    }
    return (aoEnable != 0u && aoMethod == 0);
}

bool ReleaseViewTargetSlotSeh(uintptr_t viewAddr, size_t offset) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        auto* slot = reinterpret_cast<uintptr_t*>(viewAddr + offset);
        const uintptr_t objAddr = *slot;
        if (objAddr == 0u) {
            return false;
        }
        *slot = 0u;
        if (!ru::seh::IsPlausibleUserPtr(objAddr)) {
            return false;
        }
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(objAddr);
        if (!ru::seh::IsPlausibleUserPtr(vtbl)) {
            return false;
        }
        const uintptr_t releaseFn = *reinterpret_cast<const uintptr_t*>(vtbl + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(releaseFn)) {
            return false;
        }
        reinterpret_cast<FnFbRelease>(releaseFn)(reinterpret_cast<void*>(objAddr));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

void OnPrepareViewSsaoPingPongMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ShouldKeepLegacySsaoTargetsSeh(static_cast<uintptr_t>(ctx.rsi))) {
        return;
    }

    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrappers before the textures they reference.
    const bool r0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoRts0);
    const bool r1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoRts1);
    const bool t0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoTex0);
    const bool t1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoTex1);
    const bool releasedAny = (r0 || r1 || t0 || t1);

    if (!g_ssaoPingPongSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Debug("WorldRenderPatches: skipping unused legacy SSAO half-res ping-pong allocation (view+0x1D0..+0x1E8).");
    } else if (releasedAny) {
        log::Debug("WorldRenderPatches: released legacy SSAO half-res ping-pong targets after AO mode change.");
    }

    ctx.rip = kAddrPrepareViewSsaoResume;
}

bool ShouldKeepHbaoHalfLinZTargetsSeh(uintptr_t worldRendererAddr) noexcept {
    uintptr_t gppsAddr = 0u;
    if (!ReadLiveGppsAddrSeh(worldRendererAddr, gppsAddr)) {
        return true;
    }
    uint8_t aoEnable = 1u;
    int32_t aoMethod = 1;
    uint8_t halfRes = 1u;
    uint8_t halfResDepth = 1u;
    if (!ru::seh::SafeRead(gppsAddr + kOffGppsDynamicAoEnable, aoEnable, &g_patchMemFault) ||
        !ru::seh::SafeRead(gppsAddr + kOffGppsDynamicAoMethod, aoMethod, &g_patchMemFault) ||
        !ru::seh::SafeRead(gppsAddr + kOffGppsHbaoHalfResEnable, halfRes, &g_patchMemFault) ||
        !ru::seh::SafeRead(gppsAddr + kOffGppsHbaoHalfResDepthEnable, halfResDepth, &g_patchMemFault)) {
        return true;
    }
    return (aoEnable != 0u && aoMethod == 1 && halfRes != 0u && halfResDepth != 0u);
}

void OnPrepareViewHbaoHalfLinZMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ShouldKeepHbaoHalfLinZTargetsSeh(static_cast<uintptr_t>(ctx.rsi))) {
        return;
    }

    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrapper before the underlying linear-depth texture.
    const bool r = ReleaseViewTargetSlotSeh(viewAddr, kOffViewHbaoHalfLinZRts);
    const bool t = ReleaseViewTargetSlotSeh(viewAddr, kOffViewHbaoHalfLinZTex);
    const bool releasedAny = (r || t);

    if (!g_hbaoHalfLinZSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Debug("WorldRenderPatches: skipping unused HBAO half-res linear depth allocation (view+0x538/+0x540).");
    } else if (releasedAny) {
        log::Debug("WorldRenderPatches: released HBAO half-res linear depth targets after AO mode change.");
    }

    ctx.rip = kAddrPrepareViewHbaoHalfLinZResume;
}

bool DidHbaoHalfResDepthFlagsChangeSeh(uintptr_t ppsAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
        return false;
    }
    __try {
        const uintptr_t prevGpps = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessLiveGpps);
        const uintptr_t nextGpps = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessPendingGpps);
        if (!ru::seh::IsPlausibleUserPtr(prevGpps) || !ru::seh::IsPlausibleUserPtr(nextGpps)) {
            return false;
        }
        return (*reinterpret_cast<const uint8_t*>(prevGpps + kOffGppsHbaoHalfResEnable) !=
                *reinterpret_cast<const uint8_t*>(nextGpps + kOffGppsHbaoHalfResEnable)) ||
               (*reinterpret_cast<const uint8_t*>(prevGpps + kOffGppsHbaoHalfResDepthEnable) !=
                *reinterpret_cast<const uint8_t*>(nextGpps + kOffGppsHbaoHalfResDepthEnable));
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

bool __fastcall Hooked_CheckPostProcessSettingsChanged(void* pps) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const bool halfResChanged = DidHbaoHalfResDepthFlagsChangeSeh(reinterpret_cast<uintptr_t>(pps));
    const bool changed = (*g_checkPpSettingsChangedHook)
                             ? g_checkPpSettingsChangedHook->call<bool>(pps)
                             : false;
    return changed || halfResChanged;
}

void ReleaseRadialBlurViewScratch(RadialBlurViewScratch& s) noexcept {
    if (s.srv != nullptr) {
        s.srv->Release();
        s.srv = nullptr;
    }
    if (s.tex != nullptr) {
        s.tex->Release();
        s.tex = nullptr;
    }
    if (s.dev != nullptr) {
        s.dev->Release();
        s.dev = nullptr;
    }
    s.width = 0u;
    s.height = 0u;
    s.format = DXGI_FORMAT_UNKNOWN;
}

std::atomic<bool> g_radialBlurShuttingDown{false};

void ReleaseAllRadialBlurScratch() noexcept {
    g_radialBlurShuttingDown.store(true, std::memory_order_release);
    if (!ru::hooks::DrainActiveCalls(g_activePatchCalls, 200u)) {
        log::Warn("WorldRenderPatches: active hook calls did not drain within 200 ms; skipping radial blur scratch release.");
        return;
    }
    ru::SrwExclusiveLock lock(g_radialBlurScratch->lock);
    for (uint32_t i = 0u; i < kMaxWorldRendererViews; ++i) {
        ReleaseRadialBlurViewScratch(g_radialBlurScratch->views[i]);
    }
}

void OnPrepareViewVelocityTargetsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrappers before the texture they reference.
    const bool r1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityRoDepthRts);
    const bool r0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityRts);
    const bool t0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityTex);
    if (!g_velTargetsSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Debug("WorldRenderPatches: skipping stock velocity target allocation (view+0x1B8/+0x1C0/+0x1C8).");
    } else if (r1 || r0 || t0) {
        log::Debug("WorldRenderPatches: released stale stock velocity targets.");
    }
    ctx.rip = kAddrPrepareViewVelTargetsResume;
}

void OnSetupViewMotionBlurFlagMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    // Force view+0x3279F = 0 (motionBlurEnabled = false) while [rbp-0x20] retains the original value.
    ctx.rax = 0ULL;
}

void OnDrawRootViewSmaaVelGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    uintptr_t velTex = 0u;
    if (!ru::seh::SafeReadPtr(static_cast<uintptr_t>(ctx.rsi) + kOffViewVelocityTex, velTex) ||
        velTex == 0u) {
        ctx.rip = kAddrDrawRootViewSmaaVelNull;
    }
}

struct RadialBlurInvokeParams {
    bool      shouldRun = false;
    uintptr_t rfAddr = 0u;
    uintptr_t renderCtxAddr = 0u;
    uint32_t  viewIdx = 0u;
    void*     renderView = nullptr;
    uintptr_t hdr0TexAddr = 0u;
    uintptr_t hdr1TexAddr = 0u;
    void*     ppsTex = nullptr;
};

bool ReadRadialBlurInvokeParamsSeh(
    uintptr_t wrAddr,
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr,
    RadialBlurInvokeParams& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
        !ru::seh::IsPlausibleUserPtr(viewAddr) ||
        !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
        return false;
    }
    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurEnable) == 0u) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut) != 0u ||
            *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurEnable) == 0u) {
            return false;
        }

        const float dt = *reinterpret_cast<const float*>(wrAddr + kOffWrDeltaTime);
        const float maxDt = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMaxFrameTime);
        if (!std::isfinite(dt) || !std::isfinite(maxDt) || dt < 0.0f || dt > maxDt) {
            return false;
        }

        const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (viewIdx >= kMaxWorldRendererViews) {
            return false;
        }

        const uintptr_t rfAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrRacingFeatures);
        if (!ru::seh::IsPlausibleUserPtr(rfAddr)) {
            return false;
        }
        const uintptr_t viewRf = rfAddr + static_cast<uintptr_t>(viewIdx) * kOffRfViewStride;
        const uintptr_t wheelBeg = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelBegin);
        const uintptr_t wheelEnd = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelEnd);
        if (wheelBeg == wheelEnd) {
            return false;
        }

        const uintptr_t ppsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererPostProcess);
        if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
            return false;
        }
        void* const ppsTex = reinterpret_cast<FnGetPpsRadialBlurTex>(kAddrGetPpsRadialBlurTex)(
            reinterpret_cast<void*>(ppsAddr));
        if (ppsTex == nullptr) {
            return false;
        }

        const uintptr_t hdr0TexAddr = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex);
        if (!ru::seh::IsPlausibleUserPtr(hdr0TexAddr)) {
            return false;
        }

        out.shouldRun = true;
        out.rfAddr = rfAddr;
        out.renderCtxAddr = renderCtxAddr;
        out.viewIdx = viewIdx;
        out.renderView = reinterpret_cast<void*>(viewAddr + kOffViewCurrRenderView);
        out.hdr0TexAddr = hdr0TexAddr;
        out.hdr1TexAddr = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr1Tex);
        out.ppsTex = ppsTex;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

struct PreparedRadialBlurHdr {
    void*                     dx11Tex  = nullptr;
    ID3D11Texture2D*          heldTex  = nullptr;
    ID3D11ShaderResourceView* heldSrv  = nullptr;
};

PreparedRadialBlurHdr PrepareHdr0CopyForRadialBlurSeh(const RadialBlurInvokeParams& p) noexcept {
    PreparedRadialBlurHdr result{};
    if (g_radialBlurShuttingDown.load(std::memory_order_acquire)) {
        return result;
    }
    ID3D11Texture2D* srcD3dTex = nullptr;
    ID3D11ShaderResourceView* srcSrv = nullptr;
    ID3D11Texture2D* hdr1D3dTex = nullptr;
    ID3D11ShaderResourceView* hdr1Srv = nullptr;

    __try {
        srcD3dTex = *reinterpret_cast<ID3D11Texture2D* const*>(p.hdr0TexAddr + kOffDx11TextureD3dTex);
        srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(p.hdr0TexAddr + kOffDx11TextureSrv);
        if (ru::seh::IsPlausibleUserPtr(p.hdr1TexAddr)) {
            hdr1D3dTex = *reinterpret_cast<ID3D11Texture2D* const*>(p.hdr1TexAddr + kOffDx11TextureD3dTex);
            hdr1Srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(p.hdr1TexAddr + kOffDx11TextureSrv);
        }
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return result;
    }

    if (srcD3dTex == nullptr || srcSrv == nullptr) {
        return result;
    }

    ID3D11Device* dev = nullptr;
    srcSrv->GetDevice(&dev);
    if (dev == nullptr) {
        return result;
    }
    ID3D11DeviceContext* d3dCtx = nullptr;
    dev->GetImmediateContext(&d3dCtx);
    if (d3dCtx == nullptr) {
        dev->Release();
        return result;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcD3dTex->GetDesc(&srcDesc);

    ID3D11Texture2D* dstD3dTex = nullptr;
    void* outDx11Tex = nullptr;

    // Reuse idle HDR 1 when allocated (SpriteDofEnable != 0 or GBufferLayout == 2) with matching descriptor.
    if (hdr1D3dTex != nullptr && hdr1Srv != nullptr) {
        D3D11_TEXTURE2D_DESC hdr1Desc{};
        hdr1D3dTex->GetDesc(&hdr1Desc);
        if (hdr1Desc.Width == srcDesc.Width &&
            hdr1Desc.Height == srcDesc.Height &&
            hdr1Desc.Format == srcDesc.Format &&
            hdr1Desc.MipLevels == srcDesc.MipLevels &&
            hdr1Desc.ArraySize == srcDesc.ArraySize &&
            hdr1Desc.SampleDesc.Count == srcDesc.SampleDesc.Count) {
            dstD3dTex = hdr1D3dTex;
            outDx11Tex = reinterpret_cast<void*>(p.hdr1TexAddr);
        }
    }

    if (outDx11Tex == nullptr) {
        AcquireSRWLockExclusive(&g_radialBlurScratch->lock);
        if (!g_radialBlurShuttingDown.load(std::memory_order_acquire)) {
            RadialBlurViewScratch& s = g_radialBlurScratch->views[p.viewIdx];
            if (s.dev != dev ||
                s.width != srcDesc.Width ||
                s.height != srcDesc.Height ||
                s.format != srcDesc.Format ||
                s.tex == nullptr ||
                s.srv == nullptr) {
                ReleaseRadialBlurViewScratch(s);

                D3D11_TEXTURE2D_DESC scratchDesc = srcDesc;
                scratchDesc.Usage = D3D11_USAGE_DEFAULT;
                scratchDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                scratchDesc.CPUAccessFlags = 0u;
                scratchDesc.MiscFlags = 0u;

                ID3D11Texture2D* newTex = nullptr;
                ID3D11ShaderResourceView* newSrv = nullptr;
                if (SUCCEEDED(dev->CreateTexture2D(&scratchDesc, nullptr, &newTex)) && newTex != nullptr) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                    srcSrv->GetDesc(&srvDesc);
                    if (SUCCEEDED(dev->CreateShaderResourceView(newTex, &srvDesc, &newSrv)) && newSrv != nullptr) {
                        dev->AddRef();
                        s.dev = dev;
                        s.tex = newTex;
                        s.srv = newSrv;
                        s.width = srcDesc.Width;
                        s.height = srcDesc.Height;
                        s.format = srcDesc.Format;
                        s.parity ^= 1u;
                    } else {
                        if (newSrv != nullptr) {
                            newSrv->Release();
                        }
                        newTex->Release();
                    }
                }
            }

            if (s.tex != nullptr && s.srv != nullptr) {
                auto* hdr = reinterpret_cast<uint8_t*>(s.shadowHeader[s.parity]);
                bool copiedHdr = false;
                __try {
                    std::memcpy(hdr, reinterpret_cast<const void*>(p.hdr0TexAddr), sizeof(s.shadowHeader[0]));
                    copiedHdr = true;
                } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
                    copiedHdr = false;
                }
                if (copiedHdr) {
                    *reinterpret_cast<ID3D11Texture2D**>(hdr + kOffDx11TextureD3dTex) = s.tex;
                    *reinterpret_cast<ID3D11ShaderResourceView**>(hdr + kOffDx11TextureSrv) = s.srv;
                    s.tex->AddRef();
                    s.srv->AddRef();
                    result.heldTex = s.tex;
                    result.heldSrv = s.srv;
                    dstD3dTex = s.tex;
                    outDx11Tex = hdr;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_radialBlurScratch->lock);
    }

    if (dstD3dTex != nullptr && outDx11Tex != nullptr) {
        // Unbind OM target briefly around CopyResource from active HDR 0 RTV.
        CopyResourceWithOmUnbind<1u>(d3dCtx, dstD3dTex, srcD3dTex);
        result.dx11Tex = outDx11Tex;
    } else {
        if (result.heldSrv != nullptr) {
            result.heldSrv->Release();
            result.heldSrv = nullptr;
        }
        if (result.heldTex != nullptr) {
            result.heldTex->Release();
            result.heldTex = nullptr;
        }
    }

    d3dCtx->Release();
    dev->Release();
    return result;
}

void OnDrawRootViewPreTransparentMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    DispatchPreTransparentBeforeRadial(
        reinterpret_cast<void*>(ctx.r15),
        reinterpret_cast<void*>(ctx.rsi),
        reinterpret_cast<void*>(ctx.r14),
        reinterpret_cast<void*>(ctx.r12));

    RadialBlurInvokeParams params{};
    if (!g_radialBlurShuttingDown.load(std::memory_order_acquire) &&
        ReadRadialBlurInvokeParamsSeh(
            static_cast<uintptr_t>(ctx.r15),
            static_cast<uintptr_t>(ctx.rsi),
            static_cast<uintptr_t>(ctx.r14),
            params) &&
        params.shouldRun) {
        PreparedRadialBlurHdr prepared = PrepareHdr0CopyForRadialBlurSeh(params);
        if (prepared.dx11Tex != nullptr) {
            reinterpret_cast<FnDrawRadialMotionBlur>(kAddrDrawRadialMotionBlur)(
                reinterpret_cast<void*>(params.rfAddr),
                reinterpret_cast<void*>(params.renderCtxAddr),
                params.viewIdx,
                params.renderView,
                prepared.dx11Tex,
                params.ppsTex);
        }
        if (prepared.heldSrv != nullptr) {
            prepared.heldSrv->Release();
        }
        if (prepared.heldTex != nullptr) {
            prepared.heldTex->Release();
        }
    }

    DispatchPreTransparentAfterRadial(
        reinterpret_cast<void*>(ctx.r15),
        reinterpret_cast<void*>(ctx.rsi),
        reinterpret_cast<void*>(ctx.r14),
        reinterpret_cast<void*>(ctx.r12));
}

struct SkyEnvmapDrawSnapshot {
    uintptr_t radiosityCubeTex     = 0ULL;
    uint32_t  nextFaceIndex        = 0u;
    uint32_t  forceUpdateGpuCount  = 0u;
    uint32_t  frameParityCounter   = 0u;
    uint8_t   dirtyFlag            = 0u;
    uint8_t   radiosityConvolveEn  = 0u;
    uint32_t  gpuCount             = 1u;
    bool      valid                = false;
};

void ReadSkyEnvmapStateSeh(uintptr_t selfAddr, bool queryGpuCount, SkyEnvmapDrawSnapshot& out) noexcept {
    out = SkyEnvmapDrawSnapshot{};
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }
    __try {
        out.radiosityCubeTex    = *reinterpret_cast<const uintptr_t*>(selfAddr + kOffSkyEnvmapRadiositySkyCube);
        out.nextFaceIndex       = *reinterpret_cast<const uint32_t*>(selfAddr + kOffSkyEnvmapNextFaceIndex);
        out.forceUpdateGpuCount = *reinterpret_cast<const uint32_t*>(selfAddr + kOffSkyEnvmapForceUpdateGpuCount);
        out.dirtyFlag           = *reinterpret_cast<const uint8_t*>(selfAddr + kOffSkyEnvmapDirtyFlag);
        out.frameParityCounter  = *reinterpret_cast<const uint32_t*>(selfAddr + kOffSkyEnvmapFrameParityCounter);

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(selfAddr + kOffSkyEnvmapRenderSettings);
        if (ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            out.radiosityConvolveEn = *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsSkyRadiosityConvolveEnable);
        }
        if (queryGpuCount) {
            void* dev = *reinterpret_cast<void* const*>(ru::frostbite::kGlobalDx11RenderDevice);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dev))) {
                auto** vtbl = *reinterpret_cast<void***>(dev);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vtbl))) {
                    using FnGetCaps = void*(__fastcall*)(void* device);
                    auto fnGetCaps = reinterpret_cast<FnGetCaps>(vtbl[kDx11DeviceGetCapsSlot]);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(fnGetCaps))) {
                        void* caps = fnGetCaps(dev);
                        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(caps))) {
                            out.gpuCount = *reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<uintptr_t>(caps) + kOffDx11DeviceCapsGpuCount);
                        }
                    }
                }
            }
        }
        out.valid = true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        out = SkyEnvmapDrawSnapshot{};
    }
}

bool WriteSkyEnvmapForceUpdateCountSeh(uintptr_t selfAddr, uint32_t value) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint32_t*>(selfAddr + kOffSkyEnvmapForceUpdateGpuCount) = value;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

void ReadSkyEnvmapTrackedStateSeh(uintptr_t veAddr, SkyEnvmapTrackedState& out) noexcept {
    out = SkyEnvmapTrackedState{};
    if (!ru::seh::IsPlausibleUserPtr(veAddr)) {
        return;
    }
    __try {
        const auto* ve = reinterpret_cast<const uint8_t*>(veAddr);
        out.skyTex[0]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVeSkyGradientTex);
        out.skyTex[1]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVePanoramicTex);
        out.skyTex[2]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVePanoramicAlphaTex);
        out.skyTex[3]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVeCloudLayer0Tex);
        out.skyTex[4]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVeCloudLayer1Tex);
        out.skyTex[5]          = *reinterpret_cast<const uintptr_t*>(ve + kOffVeCloudLayerMaskTex);
        out.staticEnvmapTex[0] = *reinterpret_cast<const uintptr_t*>(ve + kOffVeStaticEnvmapTex0);
        out.staticEnvmapTex[1] = *reinterpret_cast<const uintptr_t*>(ve + kOffVeStaticEnvmapTex1);
        out.staticEnvmapTex[2] = *reinterpret_cast<const uintptr_t*>(ve + kOffVeStaticEnvmapTex2);
        out.staticEnvmapTex[3] = *reinterpret_cast<const uintptr_t*>(ve + kOffVeStaticEnvmapTex3);
        out.blendCount         = *reinterpret_cast<const uint32_t*>(ve + kOffVeSkyBlendTexCount);
        std::memcpy(&out.weights[0], ve + kOffVeSkyGradBlend, sizeof(float));
        std::memcpy(&out.weights[1], ve + kOffVeSkyBlendVis0, sizeof(float));
        std::memcpy(&out.weights[2], ve + kOffVeSkyBlendVis1, sizeof(float));
        out.valid = true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        out = SkyEnvmapTrackedState{};
    }
}

bool SkyEnvmapTrackedStateDiffers(
    const SkyEnvmapTrackedState& a,
    const SkyEnvmapTrackedState& b) noexcept {
    if (!a.valid || !b.valid || a.blendCount != b.blendCount) {
        return true;
    }
    for (size_t i = 0u; i < 6u; ++i) {
        if (a.skyTex[i] != b.skyTex[i]) {
            return true;
        }
    }
    for (size_t i = 0u; i < 4u; ++i) {
        if (a.staticEnvmapTex[i] != b.staticEnvmapTex[i]) {
            return true;
        }
    }
    constexpr float kWeightEps = 1e-4f;
    for (size_t i = 0u; i < 3u; ++i) {
        const bool fa = std::isfinite(a.weights[i]);
        const bool fb = std::isfinite(b.weights[i]);
        if (fa != fb || (fa && std::fabs(a.weights[i] - b.weights[i]) > kWeightEps)) {
            return true;
        }
    }
    return false;
}

bool SetVeDirtyFlagIfClearSeh(uintptr_t veAddr, size_t offset, bool& outWasClear) noexcept {
    outWasClear = false;
    if (!ru::seh::IsPlausibleUserPtr(veAddr)) {
        return false;
    }
    __try {
        auto* flag = reinterpret_cast<uint8_t*>(veAddr + offset);
        outWasClear = (*flag == 0u);
        *flag = 1u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        outWasClear = false;
        return false;
    }
}

bool ClearVeProcSkyDirtySeh(uintptr_t veAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(veAddr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint8_t*>(veAddr + kOffVeProceduralSkyDirty) = 0u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

bool WriteSkyEnvmapDirtyFlagSeh(uintptr_t selfAddr, uint8_t value) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint8_t*>(selfAddr + kOffSkyEnvmapDirtyFlag) = value;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadProceduralSkyStateSeh(
    uintptr_t veAddr,
    uint8_t (&outData)[kVeProceduralSkySize],
    uint8_t& outEnable) noexcept {
    outEnable = 0u;
    if (!ru::seh::IsPlausibleUserPtr(veAddr)) {
        return false;
    }
    __try {
        const auto* ve = reinterpret_cast<const uint8_t*>(veAddr);
        outEnable = *(ve + kOffVeProceduralSkyEnable);
        std::memcpy(outData, ve + kOffVeProceduralSky, kVeProceduralSkySize);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        outEnable = 0u;
        return false;
    }
}

bool ReadSkyEnvmapSkyRendererSeh(uintptr_t skyEnvmapAddr, uintptr_t& outSkyRenderer) noexcept {
    outSkyRenderer = 0ULL;
    return ru::seh::IsPlausibleUserPtr(skyEnvmapAddr) &&
           ru::seh::SafeRead(skyEnvmapAddr + kOffSkyEnvmapSkyRenderer, outSkyRenderer, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(outSkyRenderer);
}

bool ReadSkyRendererProcSkyTexSeh(uintptr_t skyRendererAddr, uintptr_t& outTex) noexcept {
    outTex = 0ULL;
    return ru::seh::IsPlausibleUserPtr(skyRendererAddr) &&
           ru::seh::SafeRead(skyRendererAddr + kOffSkyRendererProcSkyTex, outTex, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(outTex);
}

void RunSkyUpdateProcGradient(void* skyRenderer, void* visualEnvironment) {
    if (*g_skyUpdateProcGradientHook) {
        g_skyUpdateProcGradientHook->fastcall<void>(skyRenderer, visualEnvironment);
    }

    const uintptr_t srAddr = reinterpret_cast<uintptr_t>(skyRenderer);
    const uintptr_t veAddr = reinterpret_cast<uintptr_t>(visualEnvironment);
    uintptr_t procSkyTex = 0ULL;
    uint8_t procData[kVeProceduralSkySize]{};
    uint8_t procEnable = 0u;
    if (ReadSkyRendererProcSkyTexSeh(srAddr, procSkyTex) &&
        ReadProceduralSkyStateSeh(veAddr, procData, procEnable) &&
        procEnable != 0u) {
        AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
        g_skyEnvmapTracked->lastProcSky.skyRenderer = srAddr;
        g_skyEnvmapTracked->lastProcSky.procSkyTex  = procSkyTex;
        std::memcpy(g_skyEnvmapTracked->lastProcSky.data, procData, kVeProceduralSkySize);
        g_skyEnvmapTracked->lastProcSky.valid = true;
        ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);
    }
}

void __fastcall Hooked_SkyUpdateProcGradient(void* self, void* visualEnvironment) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    RunSkyUpdateProcGradient(self, visualEnvironment);
}

void __fastcall Hooked_VemUpdate(void* self, void* renderView) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (*g_vemUpdateHook) {
        g_vemUpdateHook->fastcall<void>(self, renderView);
    }

    ru::events::DispatchVemUpdatePost(self, renderView);

    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }
    const uintptr_t veAddr = selfAddr + kOffVemVisualEnvironment;

    SkyEnvmapTrackedState live{};
    ReadSkyEnvmapTrackedStateSeh(veAddr, live);

    uint8_t liveProcSky[kVeProceduralSkySize]{};
    uint8_t procSkyEnable = 0u;
    const bool procSkyValid = ReadProceduralSkyStateSeh(veAddr, liveProcSky, procSkyEnable);

    bool needsRedirty = false;
    bool needsProcSkyRedirty = false;
    AcquireSRWLockShared(&g_skyEnvmapTracked->lock);
    if (live.valid && !g_skyEnvmapTracked->isMultiGpu && g_skyEnvmapTracked->lastBaked.valid) {
        needsRedirty = SkyEnvmapTrackedStateDiffers(live, g_skyEnvmapTracked->lastBaked);
    }
    if (procSkyValid && procSkyEnable != 0u) {
        needsProcSkyRedirty =
            !g_skyEnvmapTracked->lastProcSky.valid ||
            std::memcmp(liveProcSky, g_skyEnvmapTracked->lastProcSky.data, kVeProceduralSkySize) != 0;
    }
    ReleaseSRWLockShared(&g_skyEnvmapTracked->lock);

    if (needsProcSkyRedirty) {
        bool procWasClear = false;
        const bool setProcOk = SetVeDirtyFlagIfClearSeh(veAddr, kOffVeProceduralSkyDirty, procWasClear);
        bool skyWasClear = false;
        (void)SetVeDirtyFlagIfClearSeh(veAddr, kOffVeSkyEnvmapDirty, skyWasClear);
        if (setProcOk && procWasClear &&
            !g_vemProcSkyDirtyFixLogged.exchange(true, std::memory_order_relaxed)) {
            log::Debug(
                "WorldRenderPatches: VisualEnvironmentManager::update re-armed proceduralSkyGradientDirty (enable=%u).",
                static_cast<unsigned int>(procSkyEnable));
        }
    }

    if (needsRedirty) {
        bool wasClear = false;
        if (SetVeDirtyFlagIfClearSeh(veAddr, kOffVeSkyEnvmapDirty, wasClear) && wasClear &&
            !g_vemSkyDirtyFixLogged.exchange(true, std::memory_order_relaxed)) {
            log::Debug(
                "WorldRenderPatches: VisualEnvironmentManager::update re-armed skyEnvmapDirty after texture/blend change (blendCount=%u, tex=[%u,%u,%u,%u], w=[%.3f,%.3f,%.3f]).",
                live.blendCount,
                live.staticEnvmapTex[0] != 0u ? 1u : 0u,
                live.staticEnvmapTex[1] != 0u ? 1u : 0u,
                live.staticEnvmapTex[2] != 0u ? 1u : 0u,
                live.staticEnvmapTex[3] != 0u ? 1u : 0u,
                static_cast<double>(live.weights[0]),
                static_cast<double>(live.weights[1]),
                static_cast<double>(live.weights[2]));
        }
    }
}

void __fastcall Hooked_SkyEnvmapDraw(void* self, void* renderContext, void* visualEnvironment) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    const uintptr_t veAddr   = reinterpret_cast<uintptr_t>(visualEnvironment);

    SkyEnvmapDrawSnapshot before{};
    ReadSkyEnvmapStateSeh(selfAddr, false, before);

    // Pre-upload the 1x128 procedural sky gradient on the render thread before SkyEnvmap::draw
    // samples SkyRenderer+0x180 into m_skyEnvmapCube / m_radiositySkyCube, so neither sky cubemap
    // reflections nor the initial open-world frame sample the default 0xFFFFFFFF white texture.
    uintptr_t skyRendererAddr = 0ULL;
    uintptr_t procSkyTexAddr  = 0ULL;
    uint8_t   liveProcSky[kVeProceduralSkySize]{};
    uint8_t   procSkyEnable = 0u;
    if (*g_skyUpdateProcGradientHook &&
        ReadSkyEnvmapSkyRendererSeh(selfAddr, skyRendererAddr) &&
        ReadSkyRendererProcSkyTexSeh(skyRendererAddr, procSkyTexAddr) &&
        ReadProceduralSkyStateSeh(veAddr, liveProcSky, procSkyEnable) &&
        procSkyEnable != 0u) {
        bool needProcSkyUpload = false;
        AcquireSRWLockShared(&g_skyEnvmapTracked->lock);
        const auto& lastProc = g_skyEnvmapTracked->lastProcSky;
        if (!lastProc.valid ||
            lastProc.skyRenderer != skyRendererAddr ||
            lastProc.procSkyTex != procSkyTexAddr ||
            std::memcmp(liveProcSky, lastProc.data, kVeProceduralSkySize) != 0) {
            needProcSkyUpload = true;
        }
        ReleaseSRWLockShared(&g_skyEnvmapTracked->lock);

        if (needProcSkyUpload) {
            RunSkyUpdateProcGradient(reinterpret_cast<void*>(skyRendererAddr), visualEnvironment);
            (void)ClearVeProcSkyDirtySeh(veAddr);
            if (before.valid && before.dirtyFlag == 0u && WriteSkyEnvmapDirtyFlagSeh(selfAddr, 1u)) {
                before.dirtyFlag = 1u;
            }
            if (!g_skyEnvmapProcSkyUploadLogged.exchange(true, std::memory_order_relaxed)) {
                log::Debug(
                    "WorldRenderPatches: SkyEnvmap::draw pre-uploaded procedural sky gradient (sr=0x%llX, tex=0x%llX).",
                    static_cast<unsigned long long>(skyRendererAddr),
                    static_cast<unsigned long long>(procSkyTexAddr));
            }
        }
    }

    if (*g_skyEnvmapDrawHook) {
        g_skyEnvmapDrawHook->fastcall<void>(self, renderContext, visualEnvironment);
    }

    if (!before.valid || (before.dirtyFlag == 0u && before.forceUpdateGpuCount == 0u)) {
        return;
    }

    SkyEnvmapDrawSnapshot after{};
    ReadSkyEnvmapStateSeh(selfAddr, true, after);
    if (!after.valid) {
        return;
    }

    SkyEnvmapTrackedState curVe{};
    ReadSkyEnvmapTrackedStateSeh(veAddr, curVe);

    if (after.gpuCount > 1u) {
        AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
        g_skyEnvmapTracked->isMultiGpu = true;
        if (curVe.valid) {
            g_skyEnvmapTracked->lastBaked = curVe;
        }
        g_skyEnvmapTracked->lastRadiositySelf    = 0ULL;
        g_skyEnvmapTracked->lastRadiosityCubeTex = 0ULL;
        g_skyEnvmapTracked->lastRadiosityBaked   = SkyEnvmapTrackedState{};
        ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);
        return;
    }

    const bool bakedSkyCube =
        (after.dirtyFlag == 0u) &&
        (after.nextFaceIndex == 0u) &&
        ((after.frameParityCounter & 1u) == 0u);
    if (bakedSkyCube && curVe.valid) {
        AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
        g_skyEnvmapTracked->isMultiGpu = false;
        g_skyEnvmapTracked->lastBaked  = curVe;
        ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);
    }

    if (before.dirtyFlag == 0u || before.nextFaceIndex != 0u || before.radiosityConvolveEn == 0u) {
        return;
    }

    if ((after.frameParityCounter & 1u) != 0u && after.dirtyFlag != 0u) {
        // Odd-parity pass updated m_radiositySkyCube and left m_dirtyFlag armed for the next frame's
        // even-parity sky cubemap pass. Record instance, backing cube texture, and VE inputs.
        AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
        g_skyEnvmapTracked->lastRadiositySelf    = selfAddr;
        g_skyEnvmapTracked->lastRadiosityCubeTex = after.radiosityCubeTex;
        g_skyEnvmapTracked->lastRadiosityBaked   = curVe;
        ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);
        return;
    }

    if ((after.frameParityCounter & 1u) == 0u &&
        after.dirtyFlag == 0u &&
        after.nextFaceIndex == 0u &&
        after.forceUpdateGpuCount == 0u) {
        bool needRadiosityFollowUp = true;
        AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
        if (g_skyEnvmapTracked->lastRadiositySelf == selfAddr &&
            g_skyEnvmapTracked->lastRadiosityCubeTex != 0ULL &&
            g_skyEnvmapTracked->lastRadiosityCubeTex == after.radiosityCubeTex &&
            curVe.valid &&
            !SkyEnvmapTrackedStateDiffers(curVe, g_skyEnvmapTracked->lastRadiosityBaked)) {
            needRadiosityFollowUp = false;
        }
        if (needRadiosityFollowUp) {
            g_skyEnvmapTracked->lastRadiositySelf    = 0ULL;
            g_skyEnvmapTracked->lastRadiosityCubeTex = 0ULL;
            g_skyEnvmapTracked->lastRadiosityBaked   = SkyEnvmapTrackedState{};
        }
        ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);

        if (needRadiosityFollowUp && *g_skyEnvmapDrawHook &&
            WriteSkyEnvmapForceUpdateCountSeh(selfAddr, 1u)) {
            g_skyEnvmapDrawHook->fastcall<void>(self, renderContext, visualEnvironment);
            AcquireSRWLockExclusive(&g_skyEnvmapTracked->lock);
            g_skyEnvmapTracked->lastRadiositySelf    = selfAddr;
            g_skyEnvmapTracked->lastRadiosityCubeTex = after.radiosityCubeTex;
            g_skyEnvmapTracked->lastRadiosityBaked   = curVe;
            ReleaseSRWLockExclusive(&g_skyEnvmapTracked->lock);
        }
    }
}

bool IsCameraSpaceEmitterInstanceSeh(void* emitterInstance) noexcept {
    const uintptr_t instAddr = reinterpret_cast<uintptr_t>(emitterInstance);
    uintptr_t tmplAddr   = 0ULL;
    uintptr_t dataAddr   = 0ULL;
    uint8_t   localSpace = 0u;
    uint8_t   camSpace   = 0u;
    return ru::seh::IsPlausibleUserPtr(instAddr) &&
           ru::seh::SafeRead(instAddr + kOffEmitterInstanceTemplate, tmplAddr, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(tmplAddr) &&
           ru::seh::SafeRead(tmplAddr + kOffEmitterTemplateData, dataAddr, &g_patchMemFault) &&
           ru::seh::IsPlausibleUserPtr(dataAddr) &&
           ru::seh::SafeRead(dataAddr + kOffEmitterTemplateLocalSpace, localSpace, &g_patchMemFault) &&
           ru::seh::SafeRead(dataAddr + kOffEmitterTemplateCameraSpace, camSpace, &g_patchMemFault) &&
           (localSpace != 0u) &&
           (camSpace != 0u);
}

uint16_t __fastcall Hooked_EmitterQuadComputeRenderFlags(void* self, void* emitterInstance) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    uint16_t flags = 0u;
    if (*g_emitterQuadComputeFlagsHook) {
        flags = g_emitterQuadComputeFlagsHook->fastcall<uint16_t>(self, emitterInstance);
    }
    if ((flags & kEmitterFlagOpaque) == 0u && IsCameraSpaceEmitterInstanceSeh(emitterInstance)) {
        flags |= kEmitterFlagCameraSpaceFgTag;
    }
    return flags;
}

bool ShouldRedirectEmitterBatchToFgSeh(void* batchBlock, void* view) noexcept {
    const uintptr_t batchAddr = reinterpret_cast<uintptr_t>(batchBlock);
    const uintptr_t viewAddr  = reinterpret_cast<uintptr_t>(view);
    uint32_t viewType    = 1u;
    uint16_t renderFlags = 0u;
    return ru::seh::IsPlausibleUserPtr(batchAddr) &&
           ru::seh::IsPlausibleUserPtr(viewAddr) &&
           ru::seh::SafeRead(viewAddr + kOffWorldViewDescType, viewType, &g_patchMemFault) &&
           viewType == 0u &&
           ru::seh::SafeRead(batchAddr + kOffEmitterBatchRenderFlags, renderFlags, &g_patchMemFault) &&
           ((renderFlags & (kEmitterFlagCameraSpaceFgTag | kEmitterFlagOpaque)) == kEmitterFlagCameraSpaceFgTag);
}

void __fastcall Hooked_EmitterQuadDrawBatch(
    void* self,
    void* batchBlock,
    void* viewFrameState,
    void* view,
    void* shaderContextMain,
    void* shaderContextHalfRes,
    void* shaderContextForeground) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (shaderContextForeground != nullptr && ShouldRedirectEmitterBatchToFgSeh(batchBlock, view)) {
        shaderContextMain = shaderContextForeground;
    }
    if (*g_emitterQuadDrawBatchHook) {
        g_emitterQuadDrawBatchHook->fastcall<void>(
            self,
            batchBlock,
            viewFrameState,
            view,
            shaderContextMain,
            shaderContextHalfRes,
            shaderContextForeground);
    }
}

void AppendFgListToDistortionSeh(uintptr_t viewDrawDataAddr, uintptr_t entryAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewDrawDataAddr) || !ru::seh::IsPlausibleUserPtr(entryAddr)) {
        return;
    }
    __try {
        const uintptr_t drawList = *reinterpret_cast<const uintptr_t*>(entryAddr + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(drawList)) {
            return;
        }
        auto* endSlot = reinterpret_cast<uintptr_t*>(viewDrawDataAddr + kOffViewDrawDataDistortEnd);
        const uintptr_t endPtr = *endSlot;
        const uintptr_t capPtr = *reinterpret_cast<const uintptr_t*>(viewDrawDataAddr + kOffViewDrawDataDistortCap);
        if (ru::seh::IsPlausibleUserPtr(endPtr) && endPtr < capPtr) {
            *reinterpret_cast<uintptr_t*>(endPtr) = drawList;
            *endSlot = endPtr + sizeof(uintptr_t);
        }
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
    }
}

void OnBuildDrawPassesFgDistortionMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    AppendFgListToDistortionSeh(static_cast<uintptr_t>(ctx.rdi), static_cast<uintptr_t>(ctx.rdx));
}

} // namespace

void InstallWorldRenderPatches() noexcept {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    auto runTx = [](const auto& fn) noexcept {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
        if (fn(tx)) {
            tx.Commit();
            return true;
        }
        return false;
    };

    const ru::hooks::VerifyTargetSpec kRoDepthVerify[] = {
        {kAddrWorldRendererCtor, 0, kAddrWorldRendererCtorEnd, kSigWorldRendererCtor, sizeof(kSigWorldRendererCtor), "WorldRenderer::WorldRenderer"},
        {kAddrPrepareViewDecalVolRoDepth, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (DecalVolume read-only DSV)"},
    };
    const bool okReadOnlyDepth =
        ru::hooks::VerifyTargetTable(kRoDepthVerify, std::size(kRoDepthVerify)) &&
        runTx([](ru::hooks::HookTransaction& tx) {
            return tx.AddMidVerified(g_prepareViewDecalVolRoDepthHook, kAddrPrepareViewDecalVolRoDepth, kBytesPrepareViewDecalVolRoDepth, sizeof(kBytesPrepareViewDecalVolRoDepth), &OnPrepareViewDecalVolRoDepthMid, "WorldRenderer::prepareView DecalVolume read-only DSV") &&
                   tx.AddBytePatchVerified(kAddrWorldRendererCtorRoDepth, kExpectedWorldRendererRoDepth0, kPatchedWorldRendererRoDepth1, sizeof(kPatchedWorldRendererRoDepth1), "WorldRenderer::WorldRenderer ReadOnlyDepthEnable=1");
        });

    const ru::hooks::VerifyTargetSpec kSsaoVerify[] = {
        {kAddrPrepareViewSsaoStart,  kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (legacy SSAO ping-pong skip)"},
        {kAddrPrepareViewSsaoResume, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, kBytesPrepareViewSsaoResume, sizeof(kBytesPrepareViewSsaoResume), "WorldRenderer::prepareView (legacy SSAO ping-pong resume)"},
    };
    const bool okSsaoPingPongDrop =
        ru::hooks::VerifyTargetTable(kSsaoVerify, std::size(kSsaoVerify)) &&
        runTx([](ru::hooks::HookTransaction& tx) {
            return tx.AddMidVerified(g_prepareViewSsaoPingPongHook, kAddrPrepareViewSsaoStart, kBytesPrepareViewSsaoStart, sizeof(kBytesPrepareViewSsaoStart), &OnPrepareViewSsaoPingPongMid, "WorldRenderer::prepareView legacy SSAO ping-pong skip");
        });

    const ru::hooks::VerifyTargetSpec kHbaoHalfLinZVerify[] = {
        {kAddrPrepareViewHbaoHalfLinZStart,  kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (HBAO half-res linZ skip)"},
        {kAddrPrepareViewHbaoHalfLinZResume, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, kBytesPrepareViewHbaoHalfLinZResume, sizeof(kBytesPrepareViewHbaoHalfLinZResume), "WorldRenderer::prepareView (HBAO half-res linZ resume)"},
    };
    const bool okHbaoHalfLinZDrop =
        ru::hooks::VerifyTargetTable(kHbaoHalfLinZVerify, std::size(kHbaoHalfLinZVerify)) &&
        runTx([](ru::hooks::HookTransaction& tx) {
            return tx.AddMidVerified(g_prepareViewHbaoHalfLinZHook, kAddrPrepareViewHbaoHalfLinZStart, kBytesPrepareViewHbaoHalfLinZStart, sizeof(kBytesPrepareViewHbaoHalfLinZStart), &OnPrepareViewHbaoHalfLinZMid, "WorldRenderer::prepareView HBAO half-res linZ skip") &&
                   tx.AddInlineVerified(g_checkPpSettingsChangedHook, kAddrCheckPpSettingsChanged, kAddrCheckPpSettingsChangedEnd, kSigCheckPpSettingsChanged, sizeof(kSigCheckPpSettingsChanged), reinterpret_cast<void*>(&Hooked_CheckPostProcessSettingsChanged), "PostProcessSystem::checkSettingsChanged", true);
        });

    const ru::hooks::VerifyTargetSpec kSsssVerify[] = {
        {kAddrPrepareViewSsssHdrCount,    kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (SSSS HDR target count)"},
        {kAddrPrepareViewSsssHdrRtvBranch, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (SSSS HDR RTV skip)"},
        {kAddrPrepareViewSsssMrtRtvStart, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (SSSS 2-MRT RTV skip)"},
        {kAddrSetupViewSsssBranch,        kAddrSetupViewChunkBegin,      kAddrSetupViewChunkEnd,           nullptr, 0, "WorldRenderer::setupView (SSSS split-light gate)"},
    };
    const ru::hooks::BytePatchSpec kSsssPatches[] = {
        {kAddrPrepareViewSsssHdrCount,    kExpectedSsssHdrCount,      kPatchedSsssHdrCount,      sizeof(kPatchedSsssHdrCount),      "WorldRenderer::prepareView SSSS 3rd HDR RT skip"},
        {kAddrPrepareViewSsssHdrRtvBranch, kExpectedSsssHdrRtvBranch,  kPatchedSsssHdrRtvBranch,  sizeof(kPatchedSsssHdrRtvBranch),  "WorldRenderer::prepareView SSSS HDR RTV skip"},
        {kAddrPrepareViewSsssMrtRtvStart, kExpectedSsssMrtRtvStart,   kPatchedSsssMrtRtvSkip,    sizeof(kPatchedSsssMrtRtvSkip),    "WorldRenderer::prepareView SSSS 2-MRT RTV skip"},
        {kAddrSetupViewSsssBranch,        kExpectedSetupViewSsssBranch, kPatchedSetupViewSsssBranch, sizeof(kPatchedSetupViewSsssBranch), "WorldRenderer::setupView SSSS split-light disable"},
    };
    const bool okSsssDrop =
        ru::hooks::VerifyTargetTable(kSsssVerify, std::size(kSsssVerify)) &&
        runTx([&](ru::hooks::HookTransaction& tx) {
            return tx.AddBytePatchTable(kSsssPatches, std::size(kSsssPatches));
        });

    log::Debug(
        "WorldRenderPatches: armed render-target patches (ReadOnlyDepth=%d @ 0x%llX, SsaoPingPongDrop=%d @ 0x%llX, HbaoHalfLinZDrop=%d @ 0x%llX, SsssDrop=%d @ 0x%llX).",
        okReadOnlyDepth ? 1 : 0, static_cast<unsigned long long>(kAddrWorldRendererCtorRoDepth),
        okSsaoPingPongDrop ? 1 : 0, static_cast<unsigned long long>(kAddrPrepareViewSsaoStart),
        okHbaoHalfLinZDrop ? 1 : 0, static_cast<unsigned long long>(kAddrPrepareViewHbaoHalfLinZStart),
        okSsssDrop ? 1 : 0, static_cast<unsigned long long>(kAddrPrepareViewSsssHdrCount));

    const ru::hooks::VerifyTargetSpec kStockMbVerify[] = {
        {kAddrPrepareViewHdr1MotionBlurCmp, kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, kBytesPrepareViewHdr1MbCmp, sizeof(kBytesPrepareViewHdr1MbCmp), "WorldRenderer::prepareView (HDR1 MotionBlurEnable cmp)"},
        {kAddrPrepareViewVelTargetsStart,   kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, nullptr, 0, "WorldRenderer::prepareView (velocity target skip)"},
        {kAddrPrepareViewVelTargetsResume,  kAddrWorldRendererPrepareView, kAddrWorldRendererPrepareViewEnd, kBytesPrepareViewVelTargetsResume, sizeof(kBytesPrepareViewVelTargetsResume), "WorldRenderer::prepareView (velocity target resume)"},
        {kAddrSetupViewMotionBlurFlagStore, kAddrSetupViewChunkBegin,      kAddrSetupViewChunkEnd,           nullptr, 0, "WorldRenderer::setupView (view+0x3279F force 0)"},
        {kAddrDrawRootViewPreTransparent,   kAddrDrawRootViewStart,        kAddrDrawRootViewEnd,             nullptr, 0, "WorldRenderer::drawRootView (radial blur decouple)"},
        {kAddrDrawRootViewSmaaVelRead,      kAddrDrawRootViewStart,        kAddrDrawRootViewEnd,             nullptr, 0, "WorldRenderer::drawRootView (SMAA velocity null guard)"},
        {kAddrDrawRootViewSmaaVelNull,      0, 0, kBytesDrawRootViewSmaaVelNull, sizeof(kBytesDrawRootViewSmaaVelNull), "WorldRenderer::drawRootView (SMAA velocity null branch)"},
        {kAddrDrawRadialMotionBlur,         0, kAddrDrawRadialMotionBlurEnd, kSigDrawRadialMotionBlur, sizeof(kSigDrawRadialMotionBlur), "PostProcess::drawRadialMotionBlur"},
        {kAddrGetPpsRadialBlurTex,          0, 0, kBytesGetPpsRadialBlurTex, sizeof(kBytesGetPpsRadialBlurTex), "PostProcessSystem::getRadialBlurTexture"},
    };
    const ru::hooks::MidHookSpec kStockMbMids[] = {
        {&g_prepareViewVelTargetsHook, kAddrPrepareViewVelTargetsStart,   0, 0, kBytesPrepareViewVelTargetsStart,   sizeof(kBytesPrepareViewVelTargetsStart),   &OnPrepareViewVelocityTargetsMid, "WorldRenderer::prepareView velocity target skip"},
        {&g_setupViewMbFlagHook,       kAddrSetupViewMotionBlurFlagStore, 0, 0, kBytesSetupViewMotionBlurFlagStore, sizeof(kBytesSetupViewMotionBlurFlagStore), &OnSetupViewMotionBlurFlagMid,    "WorldRenderer::setupView view+0x3279F force 0"},
        {&g_drawRootViewSmaaVelHook,   kAddrDrawRootViewSmaaVelRead,      0, 0, kBytesDrawRootViewSmaaVelRead,      sizeof(kBytesDrawRootViewSmaaVelRead),      &OnDrawRootViewSmaaVelGuardMid,   "WorldRenderer::drawRootView SMAA velocity null guard"},
        {&g_drawRootViewPreTranspHook, kAddrDrawRootViewPreTransparent,   0, 0, kBytesDrawRootViewPreTransparent,   sizeof(kBytesDrawRootViewPreTransparent),   &OnDrawRootViewPreTransparentMid, "WorldRenderer::drawRootView decoupled wheel radial blur"},
    };
    const bool okStockMbTeardown =
        ru::hooks::VerifyTargetTable(kStockMbVerify, std::size(kStockMbVerify)) &&
        runTx([&](ru::hooks::HookTransaction& tx) {
            return tx.AddBytePatchVerified(kAddrPrepareViewHdr1MotionBlurJne, kExpectedPrepareViewHdr1MbJne, kPatchedPrepareViewHdr1MbNop, sizeof(kPatchedPrepareViewHdr1MbNop), "WorldRenderer::prepareView HDR1 MotionBlurEnable skip") &&
                   tx.AddMidTable(kStockMbMids, std::size(kStockMbMids));
        });
    if (okStockMbTeardown) {
        ru::events::RegisterOnCleanExit(&ReleaseAllRadialBlurScratch);
    }

    log::Debug(
        "WorldRenderPatches: stock motion blur teardown & wheel radial blur decouple=%d (HDR1=0x%llX, VelTargets=0x%llX, SetupViewFlag=0x%llX, SmaaGuard=0x%llX, RadialBlur=0x%llX).",
        okStockMbTeardown ? 1 : 0,
        static_cast<unsigned long long>(kAddrPrepareViewHdr1MotionBlurJne),
        static_cast<unsigned long long>(kAddrPrepareViewVelTargetsStart),
        static_cast<unsigned long long>(kAddrSetupViewMotionBlurFlagStore),
        static_cast<unsigned long long>(kAddrDrawRootViewSmaaVelRead),
        static_cast<unsigned long long>(kAddrDrawRootViewPreTransparent));

    const ru::hooks::InlineHookSpec kSingleInlines[] = {
        {&g_skyEnvmapDrawHook,          kAddrSkyEnvmapDraw,          kAddrSkyEnvmapDrawEnd,          kSigSkyEnvmapDraw,          sizeof(kSigSkyEnvmapDraw),          reinterpret_cast<void*>(&Hooked_SkyEnvmapDraw),          "SkyEnvmap::draw (single-GPU radiosity parity and procedural sky sync)", true},
        {&g_vemUpdateHook,              kAddrVemUpdate,              kAddrVemUpdateEnd,              kSigVemUpdate,              sizeof(kSigVemUpdate),              reinterpret_cast<void*>(&Hooked_VemUpdate),              "VisualEnvironmentManager::update (VEM post-dispatch and sky dirty sync)", true},
        {&g_skyUpdateProcGradientHook,  kAddrSkyUpdateProcGradient,  kAddrSkyUpdateProcGradientEnd,  kSigSkyUpdateProcGradient,  sizeof(kSigSkyUpdateProcGradient),  reinterpret_cast<void*>(&Hooked_SkyUpdateProcGradient),  "SkyRenderer::updateProceduralSkyGradient (procedural sky upload track)", true},
    };
    bool okSingle[3]{};
    for (size_t i = 0u; i < std::size(kSingleInlines); ++i) {
        okSingle[i] = runTx([&](ru::hooks::HookTransaction& tx) {
            return tx.AddInlineTable(&kSingleInlines[i], 1u);
        });
    }
    log::Debug(
        "WorldRenderPatches: SkyEnvmap::draw=%d, VisualEnvironmentManager::update=%d, SkyRenderer::updateProceduralSkyGradient=%d.",
        okSingle[0] ? 1 : 0,
        okSingle[1] ? 1 : 0,
        okSingle[2] ? 1 : 0);

    const ru::hooks::VerifyTargetSpec kCamSpaceEmitterVerify[] = {
        {kAddrBuildDrawPassesFgDistort, kAddrBuildDrawPassesBegin, kAddrBuildDrawPassesEnd, nullptr, 0, "WorldRenderer::prepareDispatchLists (foreground distortion list)"},
    };
    const bool okCamSpaceEmitterFg =
        ru::hooks::VerifyTargetTable(kCamSpaceEmitterVerify, std::size(kCamSpaceEmitterVerify)) &&
        runTx([](ru::hooks::HookTransaction& tx) {
            return tx.AddInlineVerified(
                       g_emitterQuadComputeFlagsHook,
                       kAddrEmitterQuadComputeFlags,
                       kAddrEmitterQuadComputeFlagsEnd,
                       kSigEmitterQuadComputeFlags,
                       sizeof(kSigEmitterQuadComputeFlags),
                       reinterpret_cast<void*>(&Hooked_EmitterQuadComputeRenderFlags),
                       "EmitterQuadRenderer::computeRenderFlags (camera-space tag)",
                       true) &&
                   tx.AddInlineVerified(
                       g_emitterQuadDrawBatchHook,
                       kAddrEmitterQuadDrawBatch,
                       kAddrEmitterQuadDrawBatchEnd,
                       kSigEmitterQuadDrawBatch,
                       sizeof(kSigEmitterQuadDrawBatch),
                       reinterpret_cast<void*>(&Hooked_EmitterQuadDrawBatch),
                       "EmitterQuadWPR::drawBatch (camera-space foreground route)",
                       true) &&
                   tx.AddMidVerified(
                       g_buildDrawPassesFgDistortHook,
                       kAddrBuildDrawPassesFgDistort,
                       kBytesBuildDrawPassesFgDistort,
                       sizeof(kBytesBuildDrawPassesFgDistort),
                       &OnBuildDrawPassesFgDistortionMid,
                       "WorldRenderer::prepareDispatchLists (foreground distortion route)");
        });
    log::Debug(
        "WorldRenderPatches: camera-space emitter foreground routing=%d (ComputeFlags=0x%llX, DrawBatch=0x%llX, FgDistort=0x%llX).",
        okCamSpaceEmitterFg ? 1 : 0,
        static_cast<unsigned long long>(kAddrEmitterQuadComputeFlags),
        static_cast<unsigned long long>(kAddrEmitterQuadDrawBatch),
        static_cast<unsigned long long>(kAddrBuildDrawPassesFgDistort));
}

} // namespace ru::display
