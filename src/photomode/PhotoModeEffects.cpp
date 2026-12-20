// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeEffects.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "display/DiaphragmDof.h"
#include "display/Tonemapper.h"
#include "frostbite/Types.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeLutLoader.h"
#include "photomode/PhotoModeWorld.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::photomode {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Offsets & Prologues
// ============================================================================

constexpr uintptr_t kGlobalSettingsManagerPtr    = 0x141CACD28ULL; // SettingsManager*
constexpr uintptr_t kAddrSettingsGetContainer    = 0x14016FAC0ULL; // SettingsManager::getContainer (acquires +0x40 mutex)
constexpr uintptr_t kClassInfoGlobalPostProc     = 0x141F8D1F0ULL; // GlobalPostProcessSettings TI (size 0x220)
constexpr uintptr_t kGlobalWorldRenderSettings   = 0x141D04600ULL; // WorldRenderSettings*
constexpr uintptr_t kGlobalVemPtr                = 0x141D3BA10ULL; // VisualEnvironmentManager*
constexpr uintptr_t kAddrVemSetDirty             = 0x1406D2DA0ULL; // leaf: mov byte [rcx+0x2750], 1; ret

// Inline hook targets (.pdata verified against unpacked NFS14.exe v1.4.0.0):
constexpr uintptr_t kAddrColorGradingUpdate        = 0x1406F3C10ULL;
constexpr uintptr_t kAddrColorGradingUpdateEnd     = 0x1406F3C91ULL;
constexpr uintptr_t kAddrColorGradingChunk2Beg     = 0x1406F3C91ULL;
constexpr uintptr_t kAddrColorGradingChunk2End     = 0x1406F3E53ULL;
constexpr uintptr_t kAddrColorGradingLutCapMid     = 0x1406F3D58ULL;
constexpr uint8_t   kSigColorGradingLutCap[6]      = {
    0x41, 0x83, 0xFA, 0x04, 0x7C, 0x6F, // cmp r10d, 4; jl 0x1406f3dcd
};
constexpr uintptr_t kAddrColorGradingChunk3Beg     = 0x1406F3E53ULL;
constexpr uintptr_t kAddrColorGradingChunk3End     = 0x1406F3F39ULL;
constexpr uintptr_t kAddrColorGradingLutCopyCapMid = 0x1406F3E90ULL;
constexpr uint8_t   kSigColorGradingLutCopyCap[10] = {
    0x48, 0x89, 0x45, 0x10,             // mov qword ptr [rbp+0x10], rax
    0x49, 0x8B, 0xD6,                   // mov rdx, r14
    0x83, 0xFB, 0x09,                   // cmp ebx, 9
};
constexpr uint8_t   kPrologueColorGradingUpdate[16] = {
    0x40, 0x55, 0x57, 0x41, 0x55, 0x41, 0x56, 0x41,
    0x57, 0x48, 0x8D, 0xAC, 0x24, 0x30, 0xFF, 0xFF
};

// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);

// Targeted LUT lock/unlock mid-hooks scoped strictly to ColorGradingUpdater
// (.pdata verified against unpacked NFS14.exe v1.4.0.0) so generic Dx11RenderDevice::lock/unlock
// calls outside color grading incur zero hook overhead.
//   - ColorGradingUpdater::colorCubeBlend (chunk 3 .pdata 0x1406EBCF8..0x1406EBF6E):
//       0x1406EBDA9: lea rdx, [rsp+0x58] ... 0x1406EBDC2: call qword ptr [rax+0xB8] (Dx11RenderDevice::lock)
//       rbx = Dx11Texture* input LUT, [origRsp+0x58] = MappedTexture outMapped; skip to 0x1406EBDC8.
constexpr uintptr_t kAddrCguLockInputLutChunkBeg = 0x1406EBCF8ULL;
constexpr uintptr_t kAddrCguLockInputLutChunkEnd = 0x1406EBF6EULL;
constexpr uintptr_t kAddrCguLockInputLutMid      = 0x1406EBDA9ULL;
constexpr uintptr_t kAddrCguLockInputLutSkip     = 0x1406EBDC8ULL;
constexpr uint8_t   kSigCguLockInputLutMid[16]   = {
    0x48, 0x8D, 0x54, 0x24, 0x58,       // lea rdx, [rsp+0x58]
    0x41, 0xB9, 0x01, 0x00, 0x00, 0x00, // mov r9d, 1
    0x48, 0x8B, 0x01,                   // mov rax, [rcx]
    0x48, 0x89,                         // mov [rsp+0x20], rdx
};

//   - ColorGradingUpdater::waitAndUnlock (chunk 2 .pdata 0x1406C2D5E..0x1406C2DB8):
//       0x1406C2D87: mov rdx, [rbx+0x18] ... 0x1406C2D91: call qword ptr [rax+0xC0] (Dx11RenderDevice::unlock)
//       [rbx+0x18] = Dx11Texture*; skip to 0x1406C2D97.
constexpr uintptr_t kAddrCguUnlockLutChunkBeg    = 0x1406C2D5EULL;
constexpr uintptr_t kAddrCguUnlockLutChunkEnd    = 0x1406C2DB8ULL;
constexpr uintptr_t kAddrCguUnlockLutMid         = 0x1406C2D87ULL;
constexpr uintptr_t kAddrCguUnlockLutSkip        = 0x1406C2D97ULL;
constexpr uint8_t   kSigCguUnlockLutMid[16]      = {
    0x48, 0x8B, 0x53, 0x18,             // mov rdx, [rbx+0x18]
    0x45, 0x33, 0xC0,                   // xor r8d, r8d
    0x48, 0x8B, 0x01,                   // mov rax, [rcx]
    0xFF, 0x90, 0xC0, 0x00, 0x00, 0x00, // call qword ptr [rax+0xC0]
};

constexpr uintptr_t kAddrVemUpdateStates       = 0x1406F3F60ULL;
constexpr uintptr_t kAddrVemUpdateStatesEnd    = 0x1406F5196ULL;
constexpr uint8_t   kPrologueVemUpdateStates[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x88
};

// VisualEnvironmentManager merged state offsets (vem + 0x1150 + subStateOffset):
constexpr size_t kOffVemTonemapBloomScale  = 0x12A0ULL; // Vec3 (0x1150 + 0x150 + 0x00)
constexpr size_t kOffVemTonemapMiddleGray  = 0x12B8ULL; // float (0x1150 + 0x150 + 0x18)
constexpr size_t kOffVemTonemapMinExposure = 0x12BCULL; // float (0x1150 + 0x150 + 0x1C)
constexpr size_t kOffVemTonemapMaxExposure = 0x12C0ULL; // float (0x1150 + 0x150 + 0x20)
constexpr size_t kOffVemSunFlareEnable     = 0x1844ULL; // bool (0x1150 + 0x4C0 + 0x234)
constexpr size_t kOffVemDofBlurFilter      = 0x18B0ULL; // s32 BlurFilter (0x1150 + 0x750 + 0x10; 0=None,1=3px..6=31px)
constexpr size_t kOffVemDofEnable          = 0x18F8ULL; // bool (0x1150 + 0x750 + 0x58)
constexpr size_t kOffVemFilmGrainEnable    = 0x1978ULL; // bool (0x1150 + 0x800 + 0x28)
constexpr size_t kOffVemLensScopeEnable    = 0x19E0ULL; // bool (0x1150 + 0x840 + 0x50)

// ColorGradingUpdater always-resident identity LUT pointer offset:
constexpr size_t kOffCguIdentityLutTex    = 0x11F0ULL;

// GlobalPostProcessSettings (0x141F8D1F0, size 0x220) verified offsets:
constexpr size_t kOffGppsForceBloomScale              = 0x020ULL; // Vec3 (-1,-1,-1 sentinel)
constexpr size_t kOffGppsForceVignetteColor           = 0x030ULL; // Vec4 (.x == -1 sentinel)
constexpr size_t kOffGppsFilmGrainColorScale          = 0x040ULL; // Vec3
constexpr size_t kOffGppsBrightness                   = 0x050ULL; // Vec3 (1,1,1 neutral)
constexpr size_t kOffGppsContrast                     = 0x060ULL; // Vec3 (1,1,1 neutral)
constexpr size_t kOffGppsSaturation                   = 0x070ULL; // Vec3 (1,1,1 neutral)
constexpr size_t kOffGppsForceMiddleGray              = 0x08CULL; // f32 (<= 0 sentinel)
constexpr size_t kOffGppsForceExposure                = 0x0ACULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceDofEnable               = 0x0B0ULL; // s32 (-1 defer, 0 off, 1 on)
constexpr size_t kOffGppsForceDofBlurFactor           = 0x0B4ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceDofBlurAdd              = 0x0B8ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceDofFocusDistance        = 0x0BCULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceSimpleDofNearStart      = 0x0C0ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceSpriteDofFarStart       = 0x0DCULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceSpriteDofFarEnd         = 0x0E0ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceSpriteDofBlurMax        = 0x0E4ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceVignetteScale           = 0x0E8ULL; // Vec2 (.x == -1 sentinel)
constexpr size_t kOffGppsForceVignetteExponent        = 0x0F0ULL; // f32 (== -1 sentinel)
constexpr size_t kOffGppsForceTonemapMethod           = 0x0F4ULL; // s32 (== -1 sentinel; 0..2)
constexpr size_t kOffGppsForceChromoEnable            = 0x0F8ULL; // s32 (-1 defer, 0 off, 1 on)
constexpr size_t kOffGppsForceChromoOffset            = 0x0FCULL; // s32 (-1 sentinel; radial shift in pixels)
constexpr size_t kOffGppsForceChromoScale             = 0x100ULL; // f32 (-1 sentinel; blend 0..1)
constexpr size_t kOffGppsFilmGrainTextureScale        = 0x104ULL; // Vec2
constexpr size_t kOffGppsLensScopeColorScale          = 0x10CULL; // f32 (default 6.0)
constexpr size_t kOffGppsHue                          = 0x110ULL; // f32 (0.0 neutral)
constexpr size_t kOffGppsDofMethod                    = 0x13CULL; // s32 (0=Gaussian, 1=Sprite)
constexpr size_t kOffGppsSpriteDofMinRadiusLayer1     = 0x144ULL; // f32 (ctor default 33.0f; unlocks L1 W/4 pyramid)
constexpr size_t kOffGppsSpriteDofMinRadiusLayer2     = 0x148ULL; // f32 (ctor default 33.0f; L2 W/8 pyramid threshold)
constexpr size_t kOffGppsExposureClampEnable          = 0x1E5ULL; // u8 (1 = clamp exposure to VE [MinExposure, MaxExposure])
constexpr size_t kOffGppsDirectExposureEnable         = 0x1E6ULL; // u8 (1 = instant 1-frame exposure snap, bypasses ExposureAdjustTime)
constexpr size_t kOffGppsBlurEnable                   = 0x1E8ULL; // u8 (0 kills Vignette-Edge-Blur)
constexpr size_t kOffGppsDownsampleBeforeBlurEnable   = 0x1F0ULL; // u8 (1 = half-res separable Gaussian blur)
constexpr size_t kOffGppsVignetteEnable               = 0x1F2ULL; // u8
constexpr size_t kOffGppsColorGradingEnable           = 0x1F3ULL; // u8
constexpr size_t kOffGppsColorTransformEnable         = 0x1F4ULL; // u8
constexpr size_t kOffGppsFilmGrainEnable              = 0x1F6ULL; // u8
constexpr size_t kOffGppsFilmGrainLinearFilter        = 0x1F7ULL; // u8
constexpr size_t kOffGppsFilmGrainRandomEnable        = 0x1F8ULL; // u8
constexpr size_t kOffGppsLensScopeEnable              = 0x1F9ULL; // u8
constexpr size_t kOffGppsSpriteDofEnable              = 0x1FCULL; // u8
constexpr size_t kOffGppsSpriteDofMergeEnable         = 0x1FDULL; // u8 (ctor default 1; 2x2 TGSM sprite merge)
constexpr size_t kOffGppsSpriteDofDepthFilterEnable   = 0x1FEULL; // u8 (ctor default 1; half-res edge-bleed filter)
constexpr size_t kOffGppsSpriteDofBuffer32bit         = 0x1FFULL; // u8 (ctor default 0; 0=RGBA16F, 1=RGBA32F)
constexpr size_t kOffGppsSpriteDofHalfRes             = 0x200ULL; // u8 (ctor default 1; 1=half-res bokeh layers)
constexpr size_t kOffGppsForceLensScopeActive         = 0x207ULL; // u8

// Verified lossless Frostbite 3 SpriteDof pyramid constants (visual_fx_re.md §7):
constexpr float kSpriteDofMinRadiusLayer1 = 14.0f;                     // Unlocks dead L1 (W/4 x H/4); ctor had 33==33
constexpr float kSpriteDofMinRadiusLayer2 = 28.0f;                     // Smooth L1->L2 (W/8 x H/8) handoff
constexpr float kSpriteDofMaxBlurCap      = (64.0f / 1080.0f) * 100.0f; // 5.925926f (matches Frostbite SpriteDofMaxBlurScale)

// WorldRenderSettings verified offsets:
constexpr size_t kOffWrsLensFlaresEnable = 0x267ULL; // u8

// ============================================================================
// Native Frostbite Interop Structs
// ============================================================================

struct LutBlendEntry {
    float    weight;  // +0x00 (ignored for entry 0)
    uint32_t pad;     // +0x04
    void*    texture; // +0x08 (ITexture*)
};
static_assert(sizeof(LutBlendEntry) == 0x10, "Wrong LutBlendEntry size!");

struct EastlLutVectorView {
    LutBlendEntry* mpBegin;
    LutBlendEntry* mpEnd;
    LutBlendEntry* mpCapacity;
    void*          mAllocator;
};
static_assert(sizeof(EastlLutVectorView) == 0x20, "Wrong EastlLutVectorView size!");

struct MappedTexture {
    void*    pData;      // +0x00
    uint32_t rowPitch;   // +0x08
    uint32_t slicePitch; // +0x0C
};
static_assert(sizeof(MappedTexture) == 0x10, "Wrong MappedTexture size!");

struct GppsSnapshot {
    bool    valid = false;
    float   forceBloomScale[4]{};
    float   forceVignetteColor[4]{};
    float   filmGrainColorScale[4]{};
    float   brightness[4]{};
    float   contrast[4]{};
    float   saturation[4]{};
    float   forceMiddleGray = -1.0f;
    float   forceExposure = -1.0f;
    int32_t forceDofEnable = -1;
    float   forceDofBlurFactor = -1.0f;
    float   forceDofBlurAdd = -1.0f;
    float   forceDofFocusDistance = -1.0f;
    float   forceSimpleDof[5]{};
    float   forceSpriteDofFar[3]{};
    float   forceVignetteScale[2]{};
    float   forceVignetteExponent = -1.0f;
    int32_t forceTonemapMethod = -1;
    int32_t forceChromoEnable = -1;
    int32_t forceChromoOffset = -1;
    float   forceChromoScale = -1.0f;
    float   filmGrainTextureScale[2]{};
    float   lensScopeColorScale = 6.0f;
    float   hue = 0.0f;
    int32_t dofMethod = 0;
    uint8_t exposureClampEnable = 1;
    uint8_t directExposureEnable = 0;
    uint8_t blurEnable = 1;
    uint8_t downsampleBeforeBlurEnable = 1;
    uint8_t vignetteEnable = 1;
    uint8_t colorGradingEnable = 1;
    uint8_t colorTransformEnable = 1;
    uint8_t filmGrainEnable = 1;
    uint8_t filmGrainLinearFilter = 0;
    uint8_t filmGrainRandomEnable = 0;
    uint8_t lensScopeEnable = 1;
    uint8_t spriteDofEnable = 0;
    uint8_t spriteDofMergeEnable = 1;
    uint8_t spriteDofDepthFilterEnable = 1;
    uint8_t spriteDofBuffer32bit = 0;
    uint8_t spriteDofHalfRes = 1;
    uint8_t forceLensScopeActive = 0;
};

struct GlobalSpriteDofSnapshot {
    bool  captured            = false;
    bool  loggedOnce          = false;
    float origMinRadiusLayer1 = 33.0f;
    float origMinRadiusLayer2 = 33.0f;
};

struct WrsSnapshot {
    bool    valid = false;
    uint8_t lensFlaresEnable = 1;
};

// Render-thread visible override snapshot (trivially copyable, synced under SRWLOCK).
struct ActiveVemOverrides {
    bool    forceDofEnable = false;
    bool    dofEnabled = false;
    int32_t dofBlurFilter = 4; // BlurFilter enum: 1=3px, 2=5px, 3=7px, 4=9px, 5=15px, 6=31px
    bool    overrideFilmGrain = true;
    bool    suppressLensScope = true;
    bool    suppressSunFlare = false;
    bool    overrideExposureLimits = false;
    float   targetMinExposure = 0.0f;
    float   targetMaxExposure = 0.0f;
};

struct TonemapBaseline {
    float middleGray    = 0.18f;
    float minExposure   = 0.10f;
    float maxExposure   = 4.0f;
    float bloomScale[3] = {0.35f, 0.35f, 0.35f};
};

// ============================================================================
// Persistent Hook & Synchronization State (Zero thread_local, NoDestruct hooks)
// ============================================================================

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_hookColorGradingUpdate{};
ru::NoDestruct<SafetyHookMid>    g_hookColorGradingLutCap{};
ru::NoDestruct<SafetyHookMid>    g_hookColorGradingLutCopyCap{};
ru::NoDestruct<SafetyHookMid>    g_hookCguLockInputLut{};
ru::NoDestruct<SafetyHookMid>    g_hookCguUnlockLut{};
ru::NoDestruct<SafetyHookInline> g_hookVemUpdateStates{};

SRWLOCK g_effectsLock = SRWLOCK_INIT;
std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_lutHooksReady{false};
std::atomic<bool> g_effectsActive{false};
std::atomic<bool> g_globalSpriteDofLogged{false};
std::atomic<int>  g_activeHookCalls{0};
std::atomic<int>  g_activeCguCalls{0};
std::atomic<int>  g_pendingSentinelUnlocks{0};

// Atomic fast-path fields read by render-thread hooks:
std::atomic<int>   g_activeLutIndex{0};
std::atomic<float> g_activeLutStrength{1.0f};

// Protected by g_effectsLock:
GppsSnapshot            g_gppsSnapshot{};
GlobalSpriteDofSnapshot g_globalSpriteDofSnapshot{};
WrsSnapshot             g_wrsSnapshot{};
ActiveVemOverrides      g_vemOverrides{};
TonemapBaseline         g_tonemapBaseline{};
int                     g_lastAppliedEvIndex = kDefaultExposureEvIndex;
int                     g_exposureSnapFrames = 0;

using ActiveHookCallGuard = ru::hooks::ScopedActiveCall<int>;
using ActiveCguCallGuard  = ru::hooks::ScopedActiveCall<int>;
ru::seh::FaultSite g_postProcessFault{"PhotoModeEffects::PostProcess"};

bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedMinEnd,
    const uint8_t expectedPrologue[16],
    const char* name) noexcept {
    return ru::hooks::VerifyFunctionPdataAndPrologue(fnStart, expectedMinEnd, expectedPrologue, 16, name, false);
}

// ============================================================================
// SEH-Guarded Leaf Engine Accessors (Trivially Destructible Locals Only)
// ============================================================================

using FnSettingsGetContainer = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* ti);
using FnVemSetDirty          = void(__fastcall*)(void* vem);

std::atomic<uintptr_t> g_cachedGppsPtr{0};
std::atomic<uintptr_t> g_cachedGppsVft{0};

uint8_t* TryGetGlobalPostProcessSettingsSeh() noexcept {
    // Fast path: reuse validated GlobalPostProcessSettings* without taking SettingsManager+0x40 CS.
    const uintptr_t cachedPtr = g_cachedGppsPtr.load(std::memory_order_acquire);
    const uintptr_t cachedVft = g_cachedGppsVft.load(std::memory_order_relaxed);
    if (cachedPtr != 0ULL && cachedVft != 0ULL) {
        uintptr_t liveVft = 0ULL;
        if (ru::seh::SafeReadPtr(cachedPtr, liveVft) && liveVft == cachedVft) {
            return reinterpret_cast<uint8_t*>(cachedPtr);
        }
        g_cachedGppsPtr.store(0ULL, std::memory_order_release);
        g_cachedGppsVft.store(0ULL, std::memory_order_relaxed);
    }

    // Validate SettingsManager and its hash-table header (+0xA8 buckets, +0xB0 bucketCount)
    // BEFORE calling SettingsManager::getContainer (acquires +0x40 CS; SEH unwind skips unlock under /EHs).
    uintptr_t settingsMgr = 0;
    uintptr_t bucketsPtr = 0;
    uint32_t bucketCount = 0;
    if (!ru::seh::SafeReadPtr(kGlobalSettingsManagerPtr, settingsMgr) ||
        !ru::seh::IsPlausibleAlignedPtr(settingsMgr, 8u) ||
        !ru::seh::SafeReadPtr(settingsMgr + 0xA8ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(settingsMgr + 0xB0ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return nullptr;
    }
    auto getContainer = reinterpret_cast<FnSettingsGetContainer>(kAddrSettingsGetContainer);
    void* obj = getContainer(settingsMgr, reinterpret_cast<const fb::TypeInfo*>(kClassInfoGlobalPostProc));
    const auto objAddr = reinterpret_cast<uintptr_t>(obj);
    if (!ru::seh::IsPlausibleUserPtr(objAddr)) {
        return nullptr;
    }
    uintptr_t vft = 0ULL;
    if (ru::seh::SafeReadPtr(objAddr, vft) && ru::seh::IsPlausibleUserPtr(vft)) {
        g_cachedGppsVft.store(vft, std::memory_order_relaxed);
        g_cachedGppsPtr.store(objAddr, std::memory_order_release);
    }
    return static_cast<uint8_t*>(obj);
}

uint8_t* TryGetWorldRenderSettingsSeh() noexcept {
    __try {
        const uintptr_t wrs = *reinterpret_cast<const uintptr_t*>(kGlobalWorldRenderSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrs)) {
            return nullptr;
        }
        return reinterpret_cast<uint8_t*>(wrs);
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return nullptr;
    }
}

uint8_t* TryGetVisualEnvironmentManagerSeh() noexcept {
    __try {
        const uintptr_t vem = *reinterpret_cast<const uintptr_t*>(kGlobalVemPtr);
        if (!ru::seh::IsPlausibleUserPtr(vem)) {
            return nullptr;
        }
        return reinterpret_cast<uint8_t*>(vem);
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return nullptr;
    }
}

void TryMarkVemDirtySeh(uint8_t* vem) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem))) {
        return;
    }
    __try {
        auto setDirty = reinterpret_cast<FnVemSetDirty>(kAddrVemSetDirty);
        setDirty(vem);
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

bool TryApplyGlobalSpriteDofPerfFixSeh(
    uint8_t* gpps,
    bool* outDidWrite,
    float* outPrevR1,
    float* outPrevR2) noexcept {
    if (outDidWrite != nullptr) {
        *outDidWrite = false;
    }
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps))) {
        return false;
    }
    __try {
        float curR1 = 33.0f;
        float curR2 = 33.0f;
        std::memcpy(&curR1, gpps + kOffGppsSpriteDofMinRadiusLayer1, sizeof(float));
        std::memcpy(&curR2, gpps + kOffGppsSpriteDofMinRadiusLayer2, sizeof(float));
        if (outPrevR1 != nullptr) {
            *outPrevR1 = curR1;
        }
        if (outPrevR2 != nullptr) {
            *outPrevR2 = curR2;
        }
        if (curR1 != kSpriteDofMinRadiusLayer1 ||
            curR2 != kSpriteDofMinRadiusLayer2) {
            const float r1 = kSpriteDofMinRadiusLayer1;
            const float r2 = kSpriteDofMinRadiusLayer2;
            std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer1, &r1, sizeof(float));
            std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer2, &r2, sizeof(float));
            if (outDidWrite != nullptr) {
                *outDidWrite = true;
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return false;
    }
}

bool IsGlobalSpriteDofPerfFixActiveSeh(const uint8_t* gpps) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps))) {
        return false;
    }
    __try {
        float curR1 = 0.0f;
        float curR2 = 0.0f;
        std::memcpy(&curR1, gpps + kOffGppsSpriteDofMinRadiusLayer1, sizeof(float));
        std::memcpy(&curR2, gpps + kOffGppsSpriteDofMinRadiusLayer2, sizeof(float));
        return curR1 == kSpriteDofMinRadiusLayer1 &&
               curR2 == kSpriteDofMinRadiusLayer2;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return false;
    }
}

void RestoreGlobalSpriteDofPerfFixSeh(uint8_t* gpps, const GlobalSpriteDofSnapshot* snap) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps)) || snap == nullptr || !snap->captured) {
        return;
    }
    __try {
        std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer1, &snap->origMinRadiusLayer1, sizeof(float));
        std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer2, &snap->origMinRadiusLayer2, sizeof(float));
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

void ApplyGlobalSpriteDofPerfFix() noexcept {
    uint8_t* gpps = TryGetGlobalPostProcessSettingsSeh();
    if (gpps == nullptr) {
        return;
    }

    // Lock-free read-only fast path: zero locks and zero writes once applied & logged.
    if (g_globalSpriteDofLogged.load(std::memory_order_acquire) &&
        IsGlobalSpriteDofPerfFixActiveSeh(gpps)) {
        return;
    }

    // Slow path: serialize read-original, write, capture, and log-once under g_effectsLock
    // so concurrent init/render/VEM calls can never snapshot already-mutated values.
    bool  shouldLog = false;
    float logOrigR1 = 33.0f;
    float logOrigR2 = 33.0f;
    AcquireSRWLockExclusive(&g_effectsLock);
    bool  didWrite = false;
    float prevR1   = 33.0f;
    float prevR2   = 33.0f;
    if (TryApplyGlobalSpriteDofPerfFixSeh(gpps, &didWrite, &prevR1, &prevR2)) {
        if (!g_globalSpriteDofSnapshot.captured) {
            g_globalSpriteDofSnapshot.origMinRadiusLayer1 = prevR1;
            g_globalSpriteDofSnapshot.origMinRadiusLayer2 = prevR2;
            g_globalSpriteDofSnapshot.captured            = true;
        }
        if (didWrite && !g_globalSpriteDofSnapshot.loggedOnce) {
            g_globalSpriteDofSnapshot.loggedOnce = true;
            g_globalSpriteDofLogged.store(true, std::memory_order_release);
            shouldLog = true;
            logOrigR1 = g_globalSpriteDofSnapshot.origMinRadiusLayer1;
            logOrigR2 = g_globalSpriteDofSnapshot.origMinRadiusLayer2;
        } else if (!didWrite && g_globalSpriteDofSnapshot.captured && !g_globalSpriteDofSnapshot.loggedOnce) {
            g_globalSpriteDofSnapshot.loggedOnce = true;
            g_globalSpriteDofLogged.store(true, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_effectsLock);

    if (shouldLog) {
        ru::log::Info(
            "PhotoModeEffects: Applied global SpriteDof pyramid fix (MinR1=%.1f->%.1f, MinR2=%.1f->%.1f).",
            logOrigR1, kSpriteDofMinRadiusLayer1,
            logOrigR2, kSpriteDofMinRadiusLayer2);
    }
}

bool SnapshotGppsSeh(uint8_t* gpps, GppsSnapshot* out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps)) || out == nullptr) {
        return false;
    }
    __try {
        std::memcpy(out->forceBloomScale,     gpps + kOffGppsForceBloomScale,     16);
        std::memcpy(out->forceVignetteColor,  gpps + kOffGppsForceVignetteColor,  16);
        std::memcpy(out->filmGrainColorScale, gpps + kOffGppsFilmGrainColorScale, 16);
        std::memcpy(out->brightness,          gpps + kOffGppsBrightness,          16);
        std::memcpy(out->contrast,            gpps + kOffGppsContrast,            16);
        std::memcpy(out->saturation,          gpps + kOffGppsSaturation,          16);
        std::memcpy(&out->forceMiddleGray,       gpps + kOffGppsForceMiddleGray,       4);
        std::memcpy(&out->forceExposure,         gpps + kOffGppsForceExposure,         4);
        std::memcpy(&out->forceDofEnable,        gpps + kOffGppsForceDofEnable,        4);
        std::memcpy(&out->forceDofBlurFactor,    gpps + kOffGppsForceDofBlurFactor,    4);
        std::memcpy(&out->forceDofBlurAdd,       gpps + kOffGppsForceDofBlurAdd,       4);
        std::memcpy(&out->forceDofFocusDistance, gpps + kOffGppsForceDofFocusDistance, 4);
        std::memcpy(out->forceSimpleDof,         gpps + kOffGppsForceSimpleDofNearStart, 20);
        std::memcpy(out->forceSpriteDofFar,      gpps + kOffGppsForceSpriteDofFarStart,  12);
        std::memcpy(out->forceVignetteScale,     gpps + kOffGppsForceVignetteScale,       8);
        std::memcpy(&out->forceVignetteExponent, gpps + kOffGppsForceVignetteExponent,    4);
        std::memcpy(&out->forceTonemapMethod,    gpps + kOffGppsForceTonemapMethod,       4);
        std::memcpy(&out->forceChromoEnable,     gpps + kOffGppsForceChromoEnable,        4);
        std::memcpy(&out->forceChromoOffset,     gpps + kOffGppsForceChromoOffset,        4);
        std::memcpy(&out->forceChromoScale,      gpps + kOffGppsForceChromoScale,         4);
        std::memcpy(out->filmGrainTextureScale,  gpps + kOffGppsFilmGrainTextureScale,    8);
        std::memcpy(&out->lensScopeColorScale,   gpps + kOffGppsLensScopeColorScale,      4);
        std::memcpy(&out->hue,                   gpps + kOffGppsHue,                      4);
        std::memcpy(&out->dofMethod,             gpps + kOffGppsDofMethod,                4);
        out->exposureClampEnable        = gpps[kOffGppsExposureClampEnable];
        out->directExposureEnable       = gpps[kOffGppsDirectExposureEnable];
        out->blurEnable                 = gpps[kOffGppsBlurEnable];
        out->downsampleBeforeBlurEnable = gpps[kOffGppsDownsampleBeforeBlurEnable];
        out->vignetteEnable             = gpps[kOffGppsVignetteEnable];
        out->colorGradingEnable    = gpps[kOffGppsColorGradingEnable];
        out->colorTransformEnable  = gpps[kOffGppsColorTransformEnable];
        out->filmGrainEnable       = gpps[kOffGppsFilmGrainEnable];
        out->filmGrainLinearFilter = gpps[kOffGppsFilmGrainLinearFilter];
        out->filmGrainRandomEnable = gpps[kOffGppsFilmGrainRandomEnable];
        out->lensScopeEnable            = gpps[kOffGppsLensScopeEnable];
        out->spriteDofEnable            = gpps[kOffGppsSpriteDofEnable];
        out->spriteDofMergeEnable       = gpps[kOffGppsSpriteDofMergeEnable];
        out->spriteDofDepthFilterEnable = gpps[kOffGppsSpriteDofDepthFilterEnable];
        out->spriteDofBuffer32bit       = gpps[kOffGppsSpriteDofBuffer32bit];
        out->spriteDofHalfRes           = gpps[kOffGppsSpriteDofHalfRes];
        out->forceLensScopeActive       = gpps[kOffGppsForceLensScopeActive];
        out->valid = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        out->valid = false;
        return false;
    }
}

void RestoreGppsSeh(uint8_t* gpps, const GppsSnapshot* snap) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps)) || snap == nullptr || !snap->valid) {
        return;
    }
    __try {
        std::memcpy(gpps + kOffGppsForceBloomScale,        snap->forceBloomScale,     16);
        std::memcpy(gpps + kOffGppsForceVignetteColor,     snap->forceVignetteColor,  16);
        std::memcpy(gpps + kOffGppsFilmGrainColorScale,    snap->filmGrainColorScale, 16);
        std::memcpy(gpps + kOffGppsBrightness,             snap->brightness,          16);
        std::memcpy(gpps + kOffGppsContrast,               snap->contrast,            16);
        std::memcpy(gpps + kOffGppsSaturation,             snap->saturation,          16);
        std::memcpy(gpps + kOffGppsForceMiddleGray,        &snap->forceMiddleGray,       4);
        std::memcpy(gpps + kOffGppsForceExposure,          &snap->forceExposure,         4);
        std::memcpy(gpps + kOffGppsForceDofEnable,         &snap->forceDofEnable,        4);
        std::memcpy(gpps + kOffGppsForceDofBlurFactor,     &snap->forceDofBlurFactor,    4);
        std::memcpy(gpps + kOffGppsForceDofBlurAdd,        &snap->forceDofBlurAdd,       4);
        std::memcpy(gpps + kOffGppsForceDofFocusDistance,  &snap->forceDofFocusDistance, 4);
        std::memcpy(gpps + kOffGppsForceSimpleDofNearStart, snap->forceSimpleDof,       20);
        std::memcpy(gpps + kOffGppsForceSpriteDofFarStart,  snap->forceSpriteDofFar,    12);
        std::memcpy(gpps + kOffGppsForceVignetteScale,      snap->forceVignetteScale,    8);
        std::memcpy(gpps + kOffGppsForceVignetteExponent,  &snap->forceVignetteExponent, 4);
        std::memcpy(gpps + kOffGppsForceTonemapMethod,     &snap->forceTonemapMethod,    4);
        std::memcpy(gpps + kOffGppsForceChromoEnable,      &snap->forceChromoEnable,     4);
        std::memcpy(gpps + kOffGppsForceChromoOffset,      &snap->forceChromoOffset,     4);
        std::memcpy(gpps + kOffGppsForceChromoScale,       &snap->forceChromoScale,      4);
        std::memcpy(gpps + kOffGppsFilmGrainTextureScale,   snap->filmGrainTextureScale, 8);
        std::memcpy(gpps + kOffGppsLensScopeColorScale,    &snap->lensScopeColorScale,   4);
        std::memcpy(gpps + kOffGppsHue,                    &snap->hue,                   4);
        std::memcpy(gpps + kOffGppsDofMethod,              &snap->dofMethod,             4);
        gpps[kOffGppsExposureClampEnable]        = snap->exposureClampEnable;
        gpps[kOffGppsDirectExposureEnable]       = snap->directExposureEnable;
        gpps[kOffGppsBlurEnable]                 = snap->blurEnable;
        gpps[kOffGppsDownsampleBeforeBlurEnable] = snap->downsampleBeforeBlurEnable;
        gpps[kOffGppsVignetteEnable]             = snap->vignetteEnable;
        gpps[kOffGppsColorGradingEnable]    = snap->colorGradingEnable;
        gpps[kOffGppsColorTransformEnable]  = snap->colorTransformEnable;
        gpps[kOffGppsFilmGrainEnable]       = snap->filmGrainEnable;
        gpps[kOffGppsFilmGrainLinearFilter] = snap->filmGrainLinearFilter;
        gpps[kOffGppsFilmGrainRandomEnable] = snap->filmGrainRandomEnable;
        gpps[kOffGppsLensScopeEnable]            = snap->lensScopeEnable;
        gpps[kOffGppsSpriteDofEnable]            = snap->spriteDofEnable;
        gpps[kOffGppsSpriteDofMergeEnable]       = snap->spriteDofMergeEnable;
        gpps[kOffGppsSpriteDofDepthFilterEnable] = snap->spriteDofDepthFilterEnable;
        gpps[kOffGppsSpriteDofBuffer32bit]       = snap->spriteDofBuffer32bit;
        gpps[kOffGppsSpriteDofHalfRes]           = snap->spriteDofHalfRes;
        gpps[kOffGppsForceLensScopeActive]       = snap->forceLensScopeActive;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

bool SnapshotWrsSeh(uint8_t* wrs, WrsSnapshot* out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(wrs)) || out == nullptr) {
        return false;
    }
    __try {
        out->lensFlaresEnable = wrs[kOffWrsLensFlaresEnable];
        out->valid = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        out->valid = false;
        return false;
    }
}

void RestoreWrsSeh(uint8_t* wrs, const WrsSnapshot* snap) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(wrs)) || snap == nullptr || !snap->valid) {
        return;
    }
    __try {
        wrs[kOffWrsLensFlaresEnable] = snap->lensFlaresEnable;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

void ReadVemTonemapBaselineSeh(uint8_t* vem, TonemapBaseline* out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem)) || out == nullptr) {
        return;
    }
    __try {
        float mg = 0.18f;
        float minExp = 0.10f;
        float maxExp = 4.0f;
        float bs[3] = {0.35f, 0.35f, 0.35f};
        std::memcpy(&mg,     vem + kOffVemTonemapMiddleGray,  sizeof(float));
        std::memcpy(&minExp, vem + kOffVemTonemapMinExposure, sizeof(float));
        std::memcpy(&maxExp, vem + kOffVemTonemapMaxExposure, sizeof(float));
        std::memcpy(bs,      vem + kOffVemTonemapBloomScale,  sizeof(bs));
        if (std::isfinite(mg) && mg >= 0.02f && mg <= 2.0f) {
            out->middleGray = mg;
        }
        if (std::isfinite(minExp) && minExp > 1e-4f && minExp < 1000.0f &&
            std::isfinite(maxExp) && maxExp >= minExp && maxExp < 10000.0f) {
            out->minExposure = minExp;
            out->maxExposure = maxExp;
        }
        const float bLenSq = bs[0] * bs[0] + bs[1] * bs[1] + bs[2] * bs[2];
        if (std::isfinite(bLenSq) && bLenSq > 1e-5f && bLenSq < 100.0f) {
            out->bloomScale[0] = bs[0];
            out->bloomScale[1] = bs[1];
            out->bloomScale[2] = bs[2];
        }
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

void RestoreVemTonemapExposureLimitsSeh(uint8_t* vem, const TonemapBaseline* base) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem)) || base == nullptr) {
        return;
    }
    __try {
        std::memcpy(vem + kOffVemTonemapMinExposure, &base->minExposure, sizeof(float));
        std::memcpy(vem + kOffVemTonemapMaxExposure, &base->maxExposure, sizeof(float));
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

void ApplyVemOverridesSeh(uint8_t* vem, const ActiveVemOverrides* ov) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem)) || ov == nullptr) {
        return;
    }
    __try {
        // GOTCHA #4: SpriteDoF setup in WorldRenderer::setupView (0x1406D068F) ONLY checks
        // merged VE.Dof.Enable (vem + 0x18F8) and ignores gpps->ForceDofEnable (+0xB0).
        // Keep VE.Dof.SimpleDofBlurFilter (vem + 0x18B0) non-zero (BfGaussian9Pixels) for the SpriteDof pre-filter.
        if (ov->forceDofEnable) {
            vem[kOffVemDofEnable] = ov->dofEnabled ? 1u : 0u;
            const int32_t filter = (std::clamp)(ov->dofBlurFilter, 1, 6);
            std::memcpy(vem + kOffVemDofBlurFilter, &filter, sizeof(int32_t));
        }

        // GOTCHA #3: VE.FilmGrain.Enable takes precedence over GPPS FilmGrain settings.
        // Zeroing it ensures Photo Mode's GPPS FilmGrain slider always has sole control.
        if (ov->overrideFilmGrain) {
            vem[kOffVemFilmGrainEnable] = 0u;
        }

        // Native SunFlare suppression when Lens Flare is turned off.
        if (ov->suppressSunFlare) {
            vem[kOffVemSunFlareEnable] = 0u;
        }

        // Suppress half-res LensScope pass while Photo Mode uses full-res Combine Chromostereopsis CA.
        if (ov->suppressLensScope) {
            vem[kOffVemLensScopeEnable] = 0u;
        }

        // GOTCHA #5: Scale VE Tonemap.MinExposure (+0x12BC) & MaxExposure (+0x12C0) by the exact same
        // 2^EV factor as ForceMiddleGray so clamp(2^EV * MG / L, 2^EV * Min, 2^EV * Max) === 2^EV * E_0
        // across every daylight, twilight, tunnel, and midnight scene with zero clamp-wall dead zones!
        if (ov->overrideExposureLimits) {
            std::memcpy(vem + kOffVemTonemapMinExposure, &ov->targetMinExposure, sizeof(float));
            std::memcpy(vem + kOffVemTonemapMaxExposure, &ov->targetMaxExposure, sizeof(float));
        }
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

bool TryCopyLutEntriesSeh(
    void* cgu,
    const EastlLutVectorView* srcVec,
    LutBlendEntry outEntries[8],
    int* outCount) noexcept {
    if (outEntries == nullptr || outCount == nullptr) {
        return false;
    }
    *outCount = 0;
    __try {
        int count = 0;
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcVec)) &&
            ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcVec->mpBegin)) &&
            srcVec->mpEnd >= srcVec->mpBegin) {
            const ptrdiff_t rawCount = srcVec->mpEnd - srcVec->mpBegin;
            if (rawCount > 0 && rawCount <= 64) {
                const int copyN = static_cast<int>((std::min)(rawCount, ptrdiff_t{7}));
                for (int i = 0; i < copyN; ++i) {
                    outEntries[i] = srcVec->mpBegin[i];
                }
                count = copyN;
            }
        }
        if (count == 0 && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cgu))) {
            void* identityTex = *reinterpret_cast<void* const*>(
                static_cast<const uint8_t*>(cgu) + kOffCguIdentityLutTex);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(identityTex))) {
                outEntries[0].weight  = 1.0f;
                outEntries[0].pad     = 0u;
                outEntries[0].texture = identityTex;
                count = 1;
            }
        }
        *outCount = count;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        *outCount = 0;
        return false;
    }
}

void WriteGppsAndWrsApplySeh(
    uint8_t* gpps,
    uint8_t* wrs,
    const GppsSnapshot* origGpps,
    const PhotoModeEffectsState* s,
    float focalLengthMm,
    float focusDistM,
    bool dofDisabled,
    const TonemapBaseline* baseTonemap,
    bool snapExposureNow) noexcept {
    __try {
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gpps))) {
            // Ensure native 3D LUT and 4x4 ColorTransform pipelines are enabled.
            gpps[kOffGppsColorGradingEnable]   = 1u;
            gpps[kOffGppsColorTransformEnable] = 1u;

            // --- Tab 2: Always-On Native Physical Camera Bokeh DoF (35mm Thin-Lens Math) ---
            // Verified (visual_fx_re.md §6-§7):
            //   - PostProcessSystem::checkSettingsChanged (0x1405DB7F4) detects SpriteDofEnable (+0x1FC)
            //     immediately on the next rendered frame (even while paused) and triggers
            //     PostProcessView::allocTargets (0x1405D76C0) + WorldRenderer::prepareView (0x1406CA210).
            //   - Keep SpriteDofEnable = 1 throughout Photo Mode so skipping sub-2px hyperfocal SpriteDof
            //     has zero RT reallocation hitch (and DiaphragmDof always runs on drawSpriteDof).
            //   - SpriteDof lossless native perf config (0x1405CB8F0 + all 10 DXBC shaders):
            //       HalfRes = 1 (16x less overdraw + restores DepthFilterEnable edge-bleed filter),
            //       Buffer32bit = 0 (RGBA16F, 2x less ROP BW, min weight >= 2.38e-4 > 4x FP16 normal),
            //       MinRadiusLayer1/2 = 14/28 (unlocks dead L1 W/4 pyramid, exact DXBC energy conservation),
            //       MergeEnable = 1 (vanilla 2x2 TGSM sprite merge),
            //       BlurMax capped to Frostbite's 64/1080*100 = 5.925926f (<=128px @ 4K),
            //       and skip when maxDiaPx <= 2.0f (SpriteDofCombine outputs 0.0 blend for cocDia <= 2.0).
            const float N   = GetFStopValue(s->fStopIndex); // Always physical: 1.4f..22.0f
            const float fMm = (std::clamp)(fb::SanitizeFinite(focalLengthMm, 35.0f), 14.0f, 200.0f);
            const float fM  = fMm * 0.001f;
            const float S   = (std::clamp)(fb::SanitizeFinite(focusDistM, 5.0f), 0.3f, 500.0f);
            constexpr float kCocM          = 0.00003f; // 0.03 mm 35mm full-frame circle of confusion
            constexpr float kSensorHeightM = 0.024f;   // 24 mm vertical full-frame height

            const float H = (fM * fM) / (N * kCocM) + fM;
            const float dFar = (S < (H - fM - 1e-4f))
                ? (std::min)((S * (H - fM)) / (std::max)(H - S, 1e-4f), 5000.0f)
                : 5000.0f;

            const float cocInfFrac = (fM * fM) / (N * (std::max)(S - fM, 0.1f) * kSensorHeightM);
            const float negOne = -1.0f;
            const float blurFactor = dofDisabled ? 0.0f : 1.0f;

            std::memcpy(gpps + kOffGppsForceDofBlurFactor,    &blurFactor, 4);
            std::memcpy(gpps + kOffGppsForceDofBlurAdd,       &negOne,     4);
            std::memcpy(gpps + kOffGppsForceDofFocusDistance, &S,          4);

            gpps[kOffGppsSpriteDofEnable]            = 1u;
            gpps[kOffGppsSpriteDofMergeEnable]       = 1u;
            gpps[kOffGppsSpriteDofDepthFilterEnable] = 1u;
            gpps[kOffGppsSpriteDofBuffer32bit]       = 0u;
            gpps[kOffGppsSpriteDofHalfRes]           = 1u;
            gpps[kOffGppsDownsampleBeforeBlurEnable] = 1u;

            const float minR1 = kSpriteDofMinRadiusLayer1;
            const float minR2 = kSpriteDofMinRadiusLayer2;
            std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer1, &minR1, 4);
            std::memcpy(gpps + kOffGppsSpriteDofMinRadiusLayer2, &minR2, 4);

            // Always Bokeh (DofMethod_Sprite = 1; DiaphragmDof intercepts drawSpriteDof globally and
            // uses a lossless CopyResource passthrough when DoF is disabled at 500m while keeping the
            // 1x1 FocusMeter active for crosshair spot-focus and avoiding SpriteDof RT reallocation).
            const int32_t methodSprite = 1;
            const float farSpan = (std::max)(0.05f, dFar - S);
            const float farStart = dofDisabled
                ? 5000.0f
                : (std::clamp)(farSpan, 0.05f, 2000.0f);
            const float farEnd   = dofDisabled
                ? 5000.0f
                : (std::clamp)(
                      farStart + (std::max)(0.5f, farSpan * 2.5f + S * 0.35f),
                      farStart + 0.25f, 5000.0f);
            const int32_t forceDofEnable = 1;
            const float   spriteBlurMax  = dofDisabled
                ? 0.0f
                : (std::clamp)(cocInfFrac * 220.0f, 0.0f, kSpriteDofMaxBlurCap);

            std::memcpy(gpps + kOffGppsForceDofEnable,         &forceDofEnable, 4);
            std::memcpy(gpps + kOffGppsDofMethod,              &methodSprite,   4);
            std::memcpy(gpps + kOffGppsForceSpriteDofFarStart, &farStart,       4);
            std::memcpy(gpps + kOffGppsForceSpriteDofFarEnd,   &farEnd,         4);
            std::memcpy(gpps + kOffGppsForceSpriteDofBlurMax,  &spriteBlurMax,  4);

            // Clear legacy Gaussian overrides to sentinel -1.0f.
            const float resetSimple[5] = {-1.0f, -1.0f, -1.0f, -1.0f, -1.0f};
            std::memcpy(gpps + kOffGppsForceSimpleDofNearStart, resetSimple, 20);

            // --- Tab 2: Native Vignette (GOTCHA #1 & #2) ---
            // GOTCHA #2: Always set gpps->BlurEnable (+0x1E8) = 0 in Photo Mode so ForceVignette*
            // never activates unwanted Vignette-Edge-Blur (and also suppresses ViewFx BlurAdd).
            gpps[kOffGppsBlurEnable] = 0u;

            const float vig = (std::clamp)(fb::SanitizeFinite(s->vignette, 0.0f), 0.0f, 1.0f);
            if (vig > 0.001f) {
                gpps[kOffGppsVignetteEnable] = 1u;
                const float scale[2] = {0.45f + 0.85f * vig, 0.45f + 0.85f * vig};
                const float exponent = 2.6f - 1.1f * vig; // Higher vignette widens & deepens corners
                const float color[4] = {0.0f, 0.0f, 0.0f, 0.20f + 0.80f * vig};
                std::memcpy(gpps + kOffGppsForceVignetteScale,    scale,     8);
                std::memcpy(gpps + kOffGppsForceVignetteExponent, &exponent, 4);
                std::memcpy(gpps + kOffGppsForceVignetteColor,    color,    16);
            } else {
                // GOTCHA #1: Must reset all 3 ForceVignette* fields to -1.0f sentinel!
                const float resetScale[2] = {-1.0f, -1.0f};
                const float resetExp      = -1.0f;
                const float resetColor[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
                std::memcpy(gpps + kOffGppsForceVignetteScale,    resetScale, 8);
                std::memcpy(gpps + kOffGppsForceVignetteExponent, &resetExp,  4);
                std::memcpy(gpps + kOffGppsForceVignetteColor,    resetColor, 16);
                gpps[kOffGppsVignetteEnable] = 0u;
            }

            // --- Tab 2: Native Film Grain (GOTCHA #3 handled in VEM post-hook) ---
            // Verified in Globals.sb & DXBC (11f6e9c7): Systems/PostProcess/FilmGrainNoise is 512x512 R8
            // (mean=0.5925, std=0.1876). Point sampling (LinearFilter=0) + static per-shot pattern
            // (RandomEnable=0) prevents bilinear contrast loss & SMAA T2x temporal averaging while paused;
            // TextureScale=(0.55,0.55) yields crisp ~1.8px 35mm grain clumps visible at 1080p/1440p/4K.
            const float grain = (std::clamp)(fb::SanitizeFinite(s->filmGrain, 0.0f), 0.0f, 1.0f);
            if (grain > 0.001f) {
                gpps[kOffGppsFilmGrainEnable]       = 1u;
                gpps[kOffGppsFilmGrainLinearFilter] = 0u;
                gpps[kOffGppsFilmGrainRandomEnable] = 0u;
                const float grainAmp = 0.22f * grain + 0.20f * grain * grain; // 0.024 @ 10%, 0.16 @ 50%, 0.42 @ 100%
                const float grainColor[4] = {grainAmp, grainAmp, grainAmp, 0.0f};
                const float grainTexScale[2] = {0.55f, 0.55f};
                std::memcpy(gpps + kOffGppsFilmGrainColorScale,   grainColor,    16);
                std::memcpy(gpps + kOffGppsFilmGrainTextureScale, grainTexScale,  8);
            } else {
                gpps[kOffGppsFilmGrainEnable]       = 0u;
                gpps[kOffGppsFilmGrainLinearFilter] = 0u;
                gpps[kOffGppsFilmGrainRandomEnable] = 0u;
                const float zeroGrain[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                std::memcpy(gpps + kOffGppsFilmGrainColorScale, zeroGrain, 16);
            }

            // --- Tab 2: Native Full-Res Radial Chromatic Aberration (Combine Chromostereopsis) ---
            // Verified in drawFinalPost (0x1405C4B97..0x1405C4BF2), 0x1405CEC0E, and DXBC (11f6e9c7):
            //   uv_plus/minus = uv +/- (uv - 0.5) * (Offset / screenWidth) -> 0px shift at center,
            //   linearly increasing radial RGB dispersion toward screen edges at 100% native resolution
            //   with zero downsample, zero blur, and zero HDR blowout!
            // Keep broken half-res LensScope disabled in Photo Mode.
            gpps[kOffGppsForceLensScopeActive] = 0u;
            gpps[kOffGppsLensScopeEnable]      = 0u;
            if (origGpps != nullptr && origGpps->valid) {
                std::memcpy(gpps + kOffGppsLensScopeColorScale, &origGpps->lensScopeColorScale, 4);
            }

            const float ca = (std::clamp)(fb::SanitizeFinite(s->chromaticAberration, 0.0f), 0.0f, 1.0f);
            if (ca > 0.001f) {
                const int32_t chromoOn     = 1;
                const int32_t chromoOffset = (std::clamp)(static_cast<int32_t>(std::lround(2.0f + 22.0f * ca)), 2, 24);
                const float   chromoScale  = (std::clamp)(ca * 3.5f, 0.0f, 1.0f);
                std::memcpy(gpps + kOffGppsForceChromoEnable, &chromoOn,     4);
                std::memcpy(gpps + kOffGppsForceChromoOffset, &chromoOffset, 4);
                std::memcpy(gpps + kOffGppsForceChromoScale,  &chromoScale,  4);
            } else {
                const int32_t chromoOff = 0;
                const int32_t offReset  = -1;
                const float   sclReset  = -1.0f;
                std::memcpy(gpps + kOffGppsForceChromoEnable, &chromoOff, 4);
                std::memcpy(gpps + kOffGppsForceChromoOffset, &offReset,  4);
                std::memcpy(gpps + kOffGppsForceChromoScale,  &sclReset,  4);
            }

            // --- Tab 3: Native SOTA Physical 1/3 EV Exposure & Color ---
            // Verified in drawFinalPost (0x1405C39BC..0x1405C401A) + Combine DXBC (11f6e9c7):
            //   - Combine multiplies pre-tonemap linear HDR by cb0[12] (colorScale = exposure * hdrScale / wb).
            //   - drawFinalPost computes exposure = clamp(MiddleGray / (avgLum + 1e-4), MinExposure, MaxExposure),
            //     then lerps toward it over ExposureAdjustTime using realDeltaTime ([rbx + 0x1060]) unless
            //     gpps->DirectExposureEnable (+0x1E6) == 1.
            //   - Scaling MiddleGray, VE.MinExposure, and VE.MaxExposure jointly by 2^EV yields an EXACT
            //     2^(1/3) linear photographic stop per detent across all lighting conditions with zero clamp wall
            //     and zero discontinuity; at 0.0 EV (index 9), scene auto-exposure is 100% untouched.
            const int evIdx = GetExposureEvIndex(s->exposureEv);
            const float disabledExposure = -1.0f;
            std::memcpy(gpps + kOffGppsForceExposure, &disabledExposure, 4);
            gpps[kOffGppsExposureClampEnable] = (origGpps != nullptr && origGpps->valid)
                ? origGpps->exposureClampEnable
                : 1u;
            gpps[kOffGppsDirectExposureEnable] = snapExposureNow
                ? 1u
                : ((origGpps != nullptr && origGpps->valid) ? origGpps->directExposureEnable : 0u);

            if (evIdx != kDefaultExposureEvIndex) {
                const float exactEv = GetExposureEvFromIndex(evIdx);
                const float evScale = std::pow(2.0f, exactEv);
                const float baseMg  = (baseTonemap != nullptr) ? baseTonemap->middleGray : 0.18f;
                const float targetMiddleGray = (std::clamp)(baseMg * evScale, 0.002f, 16.0f);
                std::memcpy(gpps + kOffGppsForceMiddleGray, &targetMiddleGray, 4);
            } else {
                const float disabledMg = -1.0f; // <= 0.0f disables ForceMiddleGray (0x1405C39CD)
                std::memcpy(gpps + kOffGppsForceMiddleGray, &disabledMg, 4);
            }

            // Tonemap method: Default / AgX / GT7 keep Frostbite ForceTonemapMethod = -1 (scene default)
            // with AgX / GT7 handled by display::Tonemapper; Linear forces native Frostbite TonemapMethod_Linear (0).
            const int32_t tm = (s->tonemapMethod == kPhotoModeTonemapLinear) ? 0 : -1;
            std::memcpy(gpps + kOffGppsForceTonemapMethod, &tm, 4);

            // Bloom (1.0f = scene VE default sentinel (-1,-1,-1); 0.0f = off; otherwise scaled)
            const float bloom = (std::clamp)(fb::SanitizeFinite(s->bloom, 1.0f), 0.0f, 2.0f);
            if (std::fabs(bloom - 1.0f) < 1e-3f) {
                const float sentinelBloom[4] = {-1.0f, -1.0f, -1.0f, 0.0f};
                std::memcpy(gpps + kOffGppsForceBloomScale, sentinelBloom, 16);
            } else if (bloom <= 1e-3f) {
                const float zeroBloom[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                std::memcpy(gpps + kOffGppsForceBloomScale, zeroBloom, 16);
            } else {
                const float b0 = (baseTonemap != nullptr) ? fb::SanitizeFinite(baseTonemap->bloomScale[0], 0.35f) : 0.35f;
                const float b1 = (baseTonemap != nullptr) ? fb::SanitizeFinite(baseTonemap->bloomScale[1], 0.35f) : 0.35f;
                const float b2 = (baseTonemap != nullptr) ? fb::SanitizeFinite(baseTonemap->bloomScale[2], 0.35f) : 0.35f;
                const float scaledBloom[4] = {b0 * bloom, b1 * bloom, b2 * bloom, 0.0f};
                std::memcpy(gpps + kOffGppsForceBloomScale, scaledBloom, 16);
            }

            // ColorTransform: Brightness (RGB Tint), Contrast, Saturation, Hue
            const float sat = (std::clamp)(fb::SanitizeFinite(s->saturation, 1.0f), 0.0f, 2.0f);
            const float con = (std::clamp)(fb::SanitizeFinite(s->contrast,   1.0f), 0.5f, 1.5f);
            const float rT  = (std::clamp)(fb::SanitizeFinite(s->redTint,    1.0f), 0.5f, 1.5f);
            const float gT  = (std::clamp)(fb::SanitizeFinite(s->greenTint,  1.0f), 0.5f, 1.5f);
            const float bT  = (std::clamp)(fb::SanitizeFinite(s->blueTint,   1.0f), 0.5f, 1.5f);
            const float hue = (std::clamp)(fb::SanitizeFinite(s->hue,        0.0f), -180.0f, 180.0f);

            const float brightVec[4] = {rT,  gT,  bT,  0.0f};
            const float conVec[4]    = {con, con, con, 0.0f};
            const float satVec[4]    = {sat, sat, sat, 0.0f};
            std::memcpy(gpps + kOffGppsBrightness, brightVec, 16);
            std::memcpy(gpps + kOffGppsContrast,   conVec,    16);
            std::memcpy(gpps + kOffGppsSaturation, satVec,    16);
            std::memcpy(gpps + kOffGppsHue,        &hue,       4);
        }

        // --- WorldRenderSettings: Lens Flare ---
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(wrs))) {
            wrs[kOffWrsLensFlaresEnable] = s->lensFlare ? 1u : 0u;
        }
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
    }
}

// ============================================================================
// Detours
// ============================================================================

// ColorGradingUpdater dirty-hash / double-buffer slot offsets (verified 0x1406F3C10):
constexpr size_t kOffCguLastStateHash = 0x308ULL; // uint32_t
constexpr size_t kOffCguActiveIndex   = 0x30CULL; // uint32_t

bool TryReadCguStateSeh(const void* cgu, uint32_t* outHash, uint32_t* outIdx) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cgu))) {
        return false;
    }
    __try {
        const auto* base = static_cast<const uint8_t*>(cgu);
        *outHash = *reinterpret_cast<const uint32_t*>(base + kOffCguLastStateHash);
        *outIdx  = *reinterpret_cast<const uint32_t*>(base + kOffCguActiveIndex);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hook_ColorGradingUpdater_Update(
    void* cgu,
    void* lutVecPtr,
    const void* colorTransformMat4,
    void* gpps) {
    ActiveHookCallGuard guard(g_activeHookCalls);
    ActiveCguCallGuard cguGuard(g_activeCguCalls);

    uint32_t hashBefore = 0u;
    uint32_t idxBefore  = 0u;
    const bool okBefore = TryReadCguStateSeh(cgu, &hashBefore, &idxBefore);

    bool invokedCustom = false;
    if (g_effectsActive.load(std::memory_order_acquire) &&
        g_lutHooksReady.load(std::memory_order_acquire)) {
        const int lutIdx = g_activeLutIndex.load(std::memory_order_acquire);
        const float strength = (std::clamp)(fb::SanitizeFinite(g_activeLutStrength.load(std::memory_order_acquire), 1.0f), 0.0f, 1.0f);
        if (lutIdx >= 1 && lutIdx <= kShippedLutCount && strength > 0.001f) {
            void* sentinelTex = GetShippedLutSentinelTexture(lutIdx);
            if (sentinelTex != nullptr) {
                LutBlendEntry localEntries[8]{};
                int count = 0;

                if (strength >= 0.999f) {
                    // 100% selected LUT: single base entry (entry 0 weight is ignored by Frostbite).
                    localEntries[0].weight  = 1.0f;
                    localEntries[0].pad     = 0u;
                    localEntries[0].texture = sentinelTex;
                    count = 1;
                } else {
                    // Blend target LUT over active world LUTs (or identity LUT if empty), strictly <= 8 entries!
                    TryCopyLutEntriesSeh(
                        cgu,
                        static_cast<const EastlLutVectorView*>(lutVecPtr),
                        localEntries,
                        &count);
                    if (count > 7) {
                        count = 7;
                    }
                    localEntries[count].weight  = strength;
                    localEntries[count].pad     = 0u;
                    localEntries[count].texture = sentinelTex;
                    ++count;
                }

                EastlLutVectorView localVec{
                    localEntries,
                    localEntries + count,
                    localEntries + 8,
                    nullptr
                };
                g_hookColorGradingUpdate->fastcall<void>(cgu, &localVec, colorTransformMat4, gpps);
                invokedCustom = true;
            }
        }
    }

    if (!invokedCustom) {
        g_hookColorGradingUpdate->fastcall<void>(cgu, lutVecPtr, colorTransformMat4, gpps);
    }

    uint32_t hashAfter = 0u;
    uint32_t idxAfter  = 0u;
    const bool okAfter = TryReadCguStateSeh(cgu, &hashAfter, &idxAfter);
    if (!okBefore || !okAfter || hashAfter != hashBefore || idxAfter != idxBefore) {
        ru::display::NotifyColorGradingLutUpdated();
    }
}

bool WriteMappedLutSeh(uintptr_t outMappedAddr, const uint8_t* pixels) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(outMappedAddr)) {
        return false;
    }
    __try {
        auto* outMapped = reinterpret_cast<MappedTexture*>(outMappedAddr);
        outMapped->pData      = const_cast<uint8_t*>(pixels);
        outMapped->rowPitch   = kLutRowPitch;   // 128
        outMapped->slicePitch = kLutSlicePitch; // 4096
        return true;
    } __except (ru::seh::RecordFaultFilter(g_postProcessFault, GetExceptionCode())) {
        return false;
    }
}

void OnCguColorCubeBlendLockMid(SafetyHookContext& ctx) noexcept {
    ActiveHookCallGuard guard(g_activeHookCalls);

    void* const tex = reinterpret_cast<void*>(static_cast<uintptr_t>(ctx.rbx));
    if (const uint8_t* pixels = LookupShippedLutPixels(tex); pixels != nullptr) {
        const uintptr_t origRsp = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (WriteMappedLutSeh(origRsp + 0x58ULL, pixels)) {
            g_pendingSentinelUnlocks.fetch_add(1, std::memory_order_acq_rel);
            ctx.rip = kAddrCguLockInputLutSkip;
        }
    }
}

void OnCguWaitAndUnlockMid(SafetyHookContext& ctx) noexcept {
    ActiveHookCallGuard guard(g_activeHookCalls);

    uintptr_t texAddr = 0ULL;
    const uintptr_t nodeAddr = static_cast<uintptr_t>(ctx.rbx);
    if (ru::seh::IsPlausibleUserPtr(nodeAddr) &&
        ru::seh::SafeReadPtr(nodeAddr + 0x18ULL, texAddr) &&
        IsShippedLutSentinelTexture(reinterpret_cast<void*>(texAddr))) {
        int cur = g_pendingSentinelUnlocks.load(std::memory_order_acquire);
        while (cur > 0 && !g_pendingSentinelUnlocks.compare_exchange_weak(
                   cur, cur - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        ctx.rip = kAddrCguUnlockLutSkip;
    }
}

void __fastcall Hook_Vem_UpdateStates(void* vem, const void* renderViewState) {
    ActiveHookCallGuard guard(g_activeHookCalls);

    g_hookVemUpdateStates->fastcall<void>(vem, renderViewState);

    // Apply Photo Mode World live GPU Car Wetness (ShaderParams) via single shared VEM hook.
    if (vem != nullptr) {
        OnVemUpdateStatesPostHook(vem);
    }

    // Ensure the lossless game-wide SpriteDof 3-layer pyramid fix (MinR1=14, MinR2=28)
    // stays active even outside Photo Mode (e.g., hideout/garage exit cutscenes & level reloads).
    ApplyGlobalSpriteDofPerfFix();

    if (vem != nullptr && g_effectsActive.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&g_effectsLock);
        if (g_effectsActive.load(std::memory_order_acquire)) {
            auto* vemBytes = static_cast<uint8_t*>(vem);
            // Capture freshly merged clean VE Tonemap baseline (handles Time-of-Day & biome transitions)
            // BEFORE applying Photo Mode's VEM overrides.
            TonemapBaseline freshBase = g_tonemapBaseline;
            ReadVemTonemapBaselineSeh(vemBytes, &freshBase);
            g_tonemapBaseline = freshBase;
            ActiveVemOverrides ov = g_vemOverrides;
            if (ov.overrideExposureLimits) {
                const float evScale = std::pow(2.0f, GetExposureEvFromIndex(g_lastAppliedEvIndex));
                ov.targetMinExposure = (std::clamp)(freshBase.minExposure * evScale, 1e-4f, 64.0f);
                ov.targetMaxExposure = (std::clamp)(freshBase.maxExposure * evScale, ov.targetMinExposure, 128.0f);
                g_vemOverrides.targetMinExposure = ov.targetMinExposure;
                g_vemOverrides.targetMaxExposure = ov.targetMaxExposure;
            }
            ApplyVemOverridesSeh(vemBytes, &ov);
        }
        ReleaseSRWLockExclusive(&g_effectsLock);
    }
}

} // namespace

// ============================================================================
// Public Helpers & Lifecycle API
// ============================================================================

float GetFStopValue(int fStopIndex) noexcept {
    static constexpr std::array<float, kFStopCount> kFStops = {
        1.4f, 2.0f, 2.8f, 4.0f, 5.6f, 8.0f, 11.0f, 16.0f, 22.0f
    };
    const int idx = (std::clamp)(fStopIndex, 0, kFStopCount - 1);
    return kFStops[static_cast<size_t>(idx)];
}

const char* GetFStopLabel(int fStopIndex) noexcept {
    static constexpr std::array<const char*, kFStopCount> kLabels = {
        "f/1.4", "f/2.0", "f/2.8", "f/4.0", "f/5.6", "f/8.0", "f/11", "f/16", "f/22"
    };
    const int idx = (std::clamp)(fStopIndex, 0, kFStopCount - 1);
    return kLabels[static_cast<size_t>(idx)];
}

const char* GetFocusModeLabel(PhotoModeFocusMode mode) noexcept {
    switch (mode) {
        case PhotoModeFocusMode::Car:    return "Car";
        case PhotoModeFocusMode::Manual: return "Manual";
        case PhotoModeFocusMode::Auto:
        default:                         return "Auto";
    }
}

float GetExposureEvFromIndex(int evIndex) noexcept {
    const int idx = (std::clamp)(evIndex, 0, kExposureEvStepCount - 1);
    return static_cast<float>(idx - kDefaultExposureEvIndex) / 3.0f;
}

int GetExposureEvIndex(float exposureEv) noexcept {
    if (!std::isfinite(exposureEv)) {
        return kDefaultExposureEvIndex;
    }
    const int step = static_cast<int>(std::lround(exposureEv * 3.0f));
    return (std::clamp)(step + kDefaultExposureEvIndex, 0, kExposureEvStepCount - 1);
}

const char* GetExposureEvLabel(int evIndex) noexcept {
    static constexpr std::array<const char*, kExposureEvStepCount> kLabels = {
        "-3.0 EV", "-2.7 EV", "-2.3 EV",
        "-2.0 EV", "-1.7 EV", "-1.3 EV",
        "-1.0 EV", "-0.7 EV", "-0.3 EV",
        "0.0 EV",
        "+0.3 EV", "+0.7 EV", "+1.0 EV",
        "+1.3 EV", "+1.7 EV", "+2.0 EV",
        "+2.3 EV", "+2.7 EV", "+3.0 EV"
    };
    const int idx = (std::clamp)(evIndex, 0, kExposureEvStepCount - 1);
    return kLabels[static_cast<size_t>(idx)];
}

const char* GetTonemapMethodLabel(int tonemapMethod) noexcept {
    switch (tonemapMethod) {
        case kPhotoModeTonemapAgX:    return "AgX";
        case kPhotoModeTonemapGT7:    return "GT7";
        case kPhotoModeTonemapLinear: return "Linear";
        default:                      return "Default";
    }
}

void OnColorGradingLutCapMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<int> activeGuard(g_activeCguCalls);
    // REND-01: ColorGradingState::update_chunk2 copies r10d LUT entries into fixed 8-slot stack arrays.
    if (static_cast<uint32_t>(ctx.r10) > 8u) {
        ctx.r10 = 8u;
    }
}

void OnColorGradingLutCopyCapMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<int> activeGuard(g_activeCguCalls);
    // REND-01: ColorGradingState::update_chunk3 reloads the unclamped LUT vector size from r14
    // and calls memcpy(NULL, r14, rsi) when ebx >= 9. Clamp ebx/rsi to the 8-slot inline buffer.
    if (static_cast<uint32_t>(ctx.rbx) > 8u) {
        ctx.rbx = 8u;
        ctx.rsi = 8u * 16u;
    }
}

void InstallPhotoModeEffects() noexcept {
    if (g_hooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    auto installOne = [](
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t addr,
        uintptr_t minEnd,
        const uint8_t prologue[16],
        void* detour,
        const char* label) -> bool {
        if (!VerifyFunctionPdataAndPrologue(addr, minEnd, prologue, label)) {
            return false;
        }
        auto res = safetyhook::InlineHook::create(
            reinterpret_cast<void*>(addr), detour, safetyhook::InlineHook::StartDisabled);
        if (!res) {
            ru::log::Error("PhotoModeEffects: SafetyHookInline failed for %s @ 0x%llX.",
                           label, static_cast<unsigned long long>(addr));
            return false;
        }
        *slot = std::move(*res);
        if (const auto enableRes = slot->enable(); !enableRes) {
            slot->reset();
            ru::log::Error("PhotoModeEffects: SafetyHookInline enable failed for %s @ 0x%llX.",
                           label, static_cast<unsigned long long>(addr));
            return false;
        }
        return true;
    };

    g_lutHooksReady.store(false, std::memory_order_release);
    g_pendingSentinelUnlocks.store(0, std::memory_order_release);

    // Install ColorGradingUpdater lock/unlock mid-hooks (both tracked under g_activeHookCalls) BEFORE
    // ColorGradingUpdater::update so sentinel LUT keys can never reach unhooked Dx11RenderDevice::lock/unlock,
    // and any partial rollback only unwinds hooks covered by g_activeHookCalls.
    const bool pdataLutOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrCguLockInputLutMid,
            kAddrCguLockInputLutChunkBeg,
            kAddrCguLockInputLutChunkEnd,
            "ColorGradingUpdater::colorCubeBlend (lock input LUT)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrCguUnlockLutMid,
            kAddrCguUnlockLutChunkBeg,
            kAddrCguUnlockLutChunkEnd,
            "ColorGradingUpdater::waitAndUnlock (unlock LUT)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrColorGradingLutCapMid,
            kAddrColorGradingChunk2Beg,
            kAddrColorGradingChunk2End,
            "ColorGradingState::update_chunk2 (LutCap8)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrColorGradingLutCopyCapMid,
            kAddrColorGradingChunk3Beg,
            kAddrColorGradingChunk3End,
            "ColorGradingState::update_chunk3 (LutCopyCap8)",
            true);

    ru::hooks::HookTransaction lutTx;
    lutTx.SetDrainCounter(&g_activeHookCalls, 200);
    const bool okLock = pdataLutOk && lutTx.AddMidVerified(
        g_hookCguLockInputLut,
        kAddrCguLockInputLutMid,
        kSigCguLockInputLutMid,
        sizeof(kSigCguLockInputLutMid),
        &OnCguColorCubeBlendLockMid,
        "ColorGradingUpdater::colorCubeBlend lock");
    const bool okUnlock = okLock && lutTx.AddMidVerified(
        g_hookCguUnlockLut,
        kAddrCguUnlockLutMid,
        kSigCguUnlockLutMid,
        sizeof(kSigCguUnlockLutMid),
        &OnCguWaitAndUnlockMid,
        "ColorGradingUpdater::waitAndUnlock unlock");
    const bool okCgu = okUnlock && lutTx.AddInlineVerified(
        g_hookColorGradingUpdate, kAddrColorGradingUpdate, kAddrColorGradingUpdateEnd,
        kPrologueColorGradingUpdate, sizeof(kPrologueColorGradingUpdate),
        reinterpret_cast<void*>(&Hook_ColorGradingUpdater_Update),
        "ColorGradingUpdater::update");

    const bool okLutCap = okCgu &&
        lutTx.AddMidVerified(
            g_hookColorGradingLutCap,
            kAddrColorGradingLutCapMid,
            kSigColorGradingLutCap,
            sizeof(kSigColorGradingLutCap),
            &OnColorGradingLutCapMid,
            "ColorGradingState::update_chunk2(LutCap8)") &&
        lutTx.AddMidVerified(
            g_hookColorGradingLutCopyCap,
            kAddrColorGradingLutCopyCapMid,
            kSigColorGradingLutCopyCap,
            sizeof(kSigColorGradingLutCopyCap),
            &OnColorGradingLutCopyCapMid,
            "ColorGradingState::update_chunk3(LutCopyCap8)");

    if (okCgu && okLock && okUnlock && okLutCap) {
        lutTx.Commit();
        g_lutHooksReady.store(true, std::memory_order_release);
        ru::display::SetColorGradingTrackerActive(true);
    } else {
        g_lutHooksReady.store(false, std::memory_order_release);
    g_pendingSentinelUnlocks.store(0, std::memory_order_release);
        ru::display::SetColorGradingTrackerActive(false);
        lutTx.Rollback();
        ru::log::Error(
            "PhotoModeEffects: partial LUT hook failure (cgu=%d cguLock=%d cguUnlock=%d); rolled back LUT hooks.",
            okCgu ? 1 : 0, okLock ? 1 : 0, okUnlock ? 1 : 0);
    }

    const bool okVem = installOne(
        g_hookVemUpdateStates, kAddrVemUpdateStates, kAddrVemUpdateStatesEnd,
        kPrologueVemUpdateStates, reinterpret_cast<void*>(&Hook_Vem_UpdateStates),
        "VisualEnvironmentManager::updateStates");

    g_hooksInstalled.store(true, std::memory_order_release);
    ru::log::Info(
        "PhotoModeEffects: installed hooks (cgu=%d cguLock=%d cguUnlock=%d vem=%d lutReady=%d).",
        okCgu ? 1 : 0, okLock ? 1 : 0, okUnlock ? 1 : 0, okVem ? 1 : 0,
        g_lutHooksReady.load(std::memory_order_acquire) ? 1 : 0);

    // Apply global lossless SpriteDof 3-layer pyramid fix immediately if SettingsManager is already live.
    ApplyGlobalSpriteDofPerfFix();
}

void ShutdownPhotoModeEffects() noexcept {
    ru::display::SetDiaphragmDofPhotoParams(ru::display::DiaphragmDofPhotoParams{});
    ru::display::SetPhotoModeTonemapperOverride(ru::display::TonemapperOverride::None);
    if (g_effectsActive.load(std::memory_order_acquire)) {
        OnPhotoModeExitEffects();
    }

    g_lutHooksReady.store(false, std::memory_order_release);
    ru::display::SetColorGradingTrackerActive(false);
    bool safeToFreeShippedLuts = true;
    if (g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        // Phase 1: disable upstream callers and drain every in-flight ColorGradingUpdater::update
        // invocation so no new SentinelLutKey* can be inserted into cgu->m_lockedTextureMap.
        if (*g_hookVemUpdateStates)        (void)g_hookVemUpdateStates->disable();
        if (*g_hookColorGradingLutCopyCap) (void)g_hookColorGradingLutCopyCap->disable();
        if (*g_hookColorGradingLutCap)     (void)g_hookColorGradingLutCap->disable();
        if (*g_hookColorGradingUpdate)     (void)g_hookColorGradingUpdate->disable();

        const bool cguDrained = ru::hooks::DrainActiveCalls(g_activeCguCalls, 200);

        // Phase 2: disable the input-lock mid-hook, then wait for any sentinel keys already
        // queued in cgu->m_lockedTextureMap to pass through waitAndUnlock while g_hookCguUnlockLut
        // is still armed.
        if (*g_hookCguLockInputLut) (void)g_hookCguLockInputLut->disable();

        const bool pendingUnlocksDrained =
            cguDrained && ru::hooks::DrainActiveCalls(g_pendingSentinelUnlocks, 200);

        if (pendingUnlocksDrained) {
            if (*g_hookCguUnlockLut) (void)g_hookCguUnlockLut->disable();
        } else {
            safeToFreeShippedLuts = false;
        }

        const bool allDrained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 200);

        if (cguDrained && pendingUnlocksDrained && allDrained) {
            if (*g_hookVemUpdateStates)        g_hookVemUpdateStates->reset();
            if (*g_hookColorGradingLutCopyCap) g_hookColorGradingLutCopyCap->reset();
            if (*g_hookColorGradingLutCap)     g_hookColorGradingLutCap->reset();
            if (*g_hookColorGradingUpdate)     g_hookColorGradingUpdate->reset();
            if (*g_hookCguUnlockLut)       g_hookCguUnlockLut->reset();
            if (*g_hookCguLockInputLut)    g_hookCguLockInputLut->reset();
        } else {
            safeToFreeShippedLuts = false;
            log::Warn(
                "PhotoModeEffects: shutdown drain timed out (cguDrained=%d, pendingUnlocksDrained=%d, allDrained=%d); retaining hooks/LUTs.",
                cguDrained ? 1 : 0,
                pendingUnlocksDrained ? 1 : 0,
                allDrained ? 1 : 0);
        }
    }

    // Now that all hooks (including VEM::updateStates) are unhooked & drained, restore original
    // game-wide SpriteDof pyramid thresholds bit-identically.
    GlobalSpriteDofSnapshot globalDofCopy{};
    AcquireSRWLockExclusive(&g_effectsLock);
    globalDofCopy             = g_globalSpriteDofSnapshot;
    g_globalSpriteDofSnapshot = GlobalSpriteDofSnapshot{};
    g_globalSpriteDofLogged.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_effectsLock);
    if (globalDofCopy.captured) {
        if (uint8_t* gpps = TryGetGlobalPostProcessSettingsSeh(); gpps != nullptr) {
            RestoreGlobalSpriteDofPerfFixSeh(gpps, &globalDofCopy);
        }
    }

    if (safeToFreeShippedLuts) {
        ShutdownShippedLuts();
    }
}

void OnPhotoModeEnterEffects() noexcept {
    // Lazy one-time load of all 20 shipped Redview County 3D LUTs (~10 ms first time).
    EnsureShippedLutsLoaded();

    // Ensure the global SpriteDof 3-layer pyramid fix is captured & applied before snapshotting GPPS.
    ApplyGlobalSpriteDofPerfFix();

    uint8_t* gpps = TryGetGlobalPostProcessSettingsSeh();
    uint8_t* wrs  = TryGetWorldRenderSettingsSeh();
    uint8_t* vem  = TryGetVisualEnvironmentManagerSeh();

    const bool alreadyActive = g_effectsActive.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&g_effectsLock);
    if (!g_gppsSnapshot.valid && gpps != nullptr) {
        SnapshotGppsSeh(gpps, &g_gppsSnapshot);
    }
    if (!g_wrsSnapshot.valid && wrs != nullptr) {
        SnapshotWrsSeh(wrs, &g_wrsSnapshot);
    }
    if (!alreadyActive && vem != nullptr) {
        g_tonemapBaseline = TonemapBaseline{};
        ReadVemTonemapBaselineSeh(vem, &g_tonemapBaseline);
    }
    g_vemOverrides       = ActiveVemOverrides{};
    g_lastAppliedEvIndex = kDefaultExposureEvIndex;
    g_exposureSnapFrames = 0;
    ReleaseSRWLockExclusive(&g_effectsLock);

    g_activeLutIndex.store(0, std::memory_order_release);
    g_activeLutStrength.store(1.0f, std::memory_order_release);
    g_effectsActive.store(true, std::memory_order_release);
}

void OnPhotoModeExitEffects() noexcept {
    ru::display::SetDiaphragmDofPhotoParams(ru::display::DiaphragmDofPhotoParams{});
    ru::display::SetPhotoModeTonemapperOverride(ru::display::TonemapperOverride::None);
    g_effectsActive.store(false, std::memory_order_release);
    g_activeLutIndex.store(0, std::memory_order_release);
    g_activeLutStrength.store(1.0f, std::memory_order_release);

    uint8_t* gpps = TryGetGlobalPostProcessSettingsSeh();
    uint8_t* wrs  = TryGetWorldRenderSettingsSeh();
    uint8_t* vem  = TryGetVisualEnvironmentManagerSeh();

    GppsSnapshot    gppsCopy{};
    WrsSnapshot     wrsCopy{};
    AcquireSRWLockExclusive(&g_effectsLock);
    gppsCopy               = g_gppsSnapshot;
    wrsCopy                = g_wrsSnapshot;
    const TonemapBaseline baseTmCopy             = g_tonemapBaseline;
    const bool            wasOverridingExpLimits = g_vemOverrides.overrideExposureLimits;
    g_gppsSnapshot.valid = false;
    g_wrsSnapshot.valid  = false;
    g_vemOverrides       = ActiveVemOverrides{};
    g_lastAppliedEvIndex = kDefaultExposureEvIndex;
    g_exposureSnapFrames = 0;
    // Force VisualEnvironmentManager to immediately rebuild clean vanilla merged states under g_effectsLock.
    if (vem != nullptr) {
        if (wasOverridingExpLimits) {
            RestoreVemTonemapExposureLimitsSeh(vem, &baseTmCopy);
        }
        TryMarkVemDirtySeh(vem);
    }
    ReleaseSRWLockExclusive(&g_effectsLock);

    if (gppsCopy.valid && gpps != nullptr) {
        RestoreGppsSeh(gpps, &gppsCopy);
    }
    if (wrsCopy.valid && wrs != nullptr) {
        RestoreWrsSeh(wrs, &wrsCopy);
    }
}

void ApplyPhotoModeEffects(
    const PhotoModeEffectsState& state,
    float focalLengthMm,
    float autoFocusDistM,
    bool afLocked) noexcept {
    if (!g_effectsActive.load(std::memory_order_acquire)) {
        return;
    }

    // Update atomic LUT state consumed by render-thread hooks.
    const int clampedLut = (state.lutIndex >= 0 && state.lutIndex <= kShippedLutCount) ? state.lutIndex : 0;
    const float clampedStrength = (std::clamp)(fb::SanitizeFinite(state.lutStrength, 1.0f), 0.0f, 1.0f);
    g_activeLutIndex.store(clampedLut, std::memory_order_release);
    g_activeLutStrength.store(clampedStrength, std::memory_order_release);

    const bool  isAutoFocus   = (state.focusMode == PhotoModeFocusMode::Auto) && !afLocked;
    const bool  isManualFocus = (state.focusMode == PhotoModeFocusMode::Manual);
    const bool  dofDisabled   = IsPhotoModeDofDisabled(state);
    const float focusDist     = isManualFocus
        ? fb::SanitizeFinite(state.manualFocusDist, 5.0f)
        : fb::SanitizeFinite(autoFocusDistM, 5.0f);

    // Always-on physical Bokeh DoF via global 7-blade Near+Far DiaphragmDof.
    const float fMm = (std::clamp)(fb::SanitizeFinite(focalLengthMm, 35.0f), 14.0f, 200.0f);
    const float S   = (std::clamp)(focusDist, 0.3f, 500.0f);
    const float N   = GetFStopValue(state.fStopIndex);
    const int32_t blurFilter = 4; // BfGaussian9Pixels default for SpriteDof pre-filter

    // Prepare VEM post-hook override block.
    const int evIdx = GetExposureEvIndex(state.exposureEv);

    ActiveVemOverrides nextOv{};
    nextOv.forceDofEnable         = true;
    nextOv.dofEnabled             = true;
    nextOv.dofBlurFilter          = blurFilter;
    nextOv.overrideFilmGrain      = true;
    nextOv.suppressLensScope      = true;
    nextOv.suppressSunFlare       = !state.lensFlare;
    nextOv.overrideExposureLimits = (evIdx != kDefaultExposureEvIndex);

    uint8_t* gpps = TryGetGlobalPostProcessSettingsSeh();
    uint8_t* wrs  = TryGetWorldRenderSettingsSeh();
    uint8_t* vem  = TryGetVisualEnvironmentManagerSeh();

    GppsSnapshot    gppsSnap{};
    TonemapBaseline baseTm{};
    bool            snapExposureNow = false;

    AcquireSRWLockExclusive(&g_effectsLock);
    // Lazily capture baseline snapshots if settings managers became live after Photo Mode entry.
    if (!g_gppsSnapshot.valid && gpps != nullptr) {
        SnapshotGppsSeh(gpps, &g_gppsSnapshot);
    }
    if (!g_wrsSnapshot.valid && wrs != nullptr) {
        SnapshotWrsSeh(wrs, &g_wrsSnapshot);
    }

    bool needVemRebuild       = false;
    bool restoreCleanExpLimit = false;
    if (g_vemOverrides.suppressSunFlare && !nextOv.suppressSunFlare) {
        needVemRebuild = true;
    }
    if (g_vemOverrides.overrideExposureLimits && !nextOv.overrideExposureLimits) {
        restoreCleanExpLimit = true;
        needVemRebuild       = true;
    }
    if (evIdx != g_lastAppliedEvIndex) {
        g_lastAppliedEvIndex = evIdx;
        g_exposureSnapFrames = 4; // Instant mechanical 1/3 EV dial snap across render-thread latency
    }
    if (g_exposureSnapFrames > 0) {
        snapExposureNow = true;
        --g_exposureSnapFrames;
    }
    baseTm = g_tonemapBaseline;
    if (nextOv.overrideExposureLimits) {
        const float evScale = std::pow(2.0f, GetExposureEvFromIndex(evIdx));
        nextOv.targetMinExposure = (std::clamp)(baseTm.minExposure * evScale, 1e-4f, 64.0f);
        nextOv.targetMaxExposure = (std::clamp)(baseTm.maxExposure * evScale, nextOv.targetMinExposure, 128.0f);
    }
    g_vemOverrides = nextOv;
    gppsSnap       = g_gppsSnapshot;

    // Apply merged VEM overrides under g_effectsLock to serialize against Hook_Vem_UpdateStates.
    if (vem != nullptr) {
        if (restoreCleanExpLimit) {
            RestoreVemTonemapExposureLimitsSeh(vem, &baseTm);
        }
        ApplyVemOverridesSeh(vem, &nextOv);
        if (needVemRebuild) {
            TryMarkVemDirtySeh(vem);
        }
    }
    ReleaseSRWLockExclusive(&g_effectsLock);

    WriteGppsAndWrsApplySeh(
        gpps, wrs, &gppsSnap, &state,
        fMm, focusDist, dofDisabled, &baseTm, snapExposureNow);

    // Publish Tonemapper override after ForceTonemapMethod is updated so switching AgX/GT7 -> Linear
    // never flashes a single frame of vanilla Filmic.
    ru::display::TonemapperOverride tmOverride = ru::display::TonemapperOverride::Default;
    if (state.tonemapMethod == kPhotoModeTonemapAgX) {
        tmOverride = ru::display::TonemapperOverride::AgX;
    } else if (state.tonemapMethod == kPhotoModeTonemapGT7) {
        tmOverride = ru::display::TonemapperOverride::GT7;
    }
    ru::display::SetPhotoModeTonemapperOverride(tmOverride);

    ru::display::DiaphragmDofPhotoParams dofParams{};
    dofParams.active        = true;
    dofParams.disableDof    = dofDisabled;
    dofParams.useAutoFocus  = isAutoFocus;
    dofParams.focalLengthMm = fMm;
    dofParams.fStop         = N;
    dofParams.focusDistM    = S;
    dofParams.captureBoost  = IsCaptureBusy();
    ru::display::SetDiaphragmDofPhotoParams(dofParams);
}

} // namespace ru::photomode
