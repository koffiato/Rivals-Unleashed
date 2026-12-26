// SPDX-License-Identifier: MIT
#include "display/PlanarReflectionOpt.h"
#include "display/JitterController.h"
#include "display/TemporalAa.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses (.pdata + byte signatures verified):
//
// 1) WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418):
//    Takes (WorldRenderer* this) and allocates planar RTs on views[0..1]
//    at [this + 0x280 + i * 0x32A00]:
//      +0x4B0: Dx11Texture* noBlurColor   (bindFlags=0x28)
//      +0x4B8: Dx11Texture* hBlurColor    (bindFlags=0x28)
//      +0x4C0: Dx11Texture* vBlurColor    (bindFlags=0x28)
//      +0x4C8: Dx11Texture* depth         (bindFlags=0x48)
//      +0x4D0: Dx11RenderTargetView* rtvNoBlur (noBlurColor + depth)
//      +0x4D8: Dx11RenderTargetView* rtvHBlur  (hBlurColor  + depth)
//      +0x4E0: Dx11RenderTargetView* rtvVBlur  (vBlurColor  + depth)
// 2) WorldRendererViewTargets::~dtor (.pdata 0x1406BD8C0..0x1406BDFC9):
//    Releases [this + 0x4B0..+0x4E0].
// 3) WorldRenderer::setupView_chunk11 (.pdata 0x1406D1CE5..0x1406D2108):
//    At 0x1406D1E55 (movdqa [r14+0x2C00], xmm0; 9B):
//      r14  = WorldRendererViewTargets* (view)
//      rdi  = PlanarReflectionEntity* (or nullptr; [rdi+0x28]+0x60 = PlanarReflectionType)
//      xmm0 = reflection plane equation (nx, ny, nz, d)
//    Later at 0x1406D2078, setupView queries [r14+0x4C8]->getWidth()/getHeight()
//    for the planar viewport, and setupPassShaderViews / setupViewShaderParams /
//    drawPlanarReflection dynamically bind and render using [view+0x4B0..+0x4E0].
constexpr uintptr_t kAddrPrepareViewBegin        = 0x1406CA210ULL;
constexpr uintptr_t kAddrPrepareViewEnd          = 0x1406CD418ULL;
constexpr uintptr_t kAddrViewTargetsDtorBegin    = 0x1406BD8C0ULL;
constexpr uintptr_t kAddrViewTargetsDtorEnd      = 0x1406BDFC9ULL;
constexpr uintptr_t kAddrSetupViewChunk11Begin   = 0x1406D1CE5ULL;
constexpr uintptr_t kAddrSetupViewChunk11End     = 0x1406D2108ULL;
constexpr uintptr_t kAddrSetupViewPlanarPlaneMid = 0x1406D1E55ULL;
constexpr uintptr_t kAddrRenderViewSetViewportOff = 0x1405AF660ULL;

constexpr uintptr_t kGlobalDx11RenderDevice      = ru::frostbite::kGlobalDx11RenderDevice;

constexpr uintptr_t kOffWorldRendererArena       = 0x0010ULL;
constexpr uintptr_t kOffWorldRendererSettings    = 0x00C8ULL;
constexpr uintptr_t kOffWorldRendererViewsBase   = 0x0280ULL;
constexpr uintptr_t kStrideWorldRendererView     = 0x32A00ULL;
constexpr size_t    kWorldRendererViewCount      = 2u;

constexpr uintptr_t kOffWrsPlanarEnable          = 0x02B1ULL;

constexpr uintptr_t kOffViewPlanarBase           = 0x04B0ULL; // 7 pointers: 4 textures + 3 RTVs
constexpr size_t    kPlanarSlotCount             = 7u;
constexpr uintptr_t kOffViewCurrCameraY          = 0x05D0ULL + 0x0034ULL; // currView.m_transform.trans.y
constexpr uintptr_t kOffViewPlanarCurrRenderView = 0x1930ULL; // m_planarReflectionView.currRenderView
constexpr uintptr_t kOffViewPlanarCullRenderView = 0x1DC0ULL; // m_planarReflectionView.cullRenderView
constexpr uintptr_t kOffViewPlanarVertBlur       = 0x32370ULL;
constexpr uintptr_t kOffViewPlanarHorizBlur      = 0x32378ULL;

constexpr uintptr_t kOffEntityData               = 0x0028ULL;
constexpr uintptr_t kOffPlanarEntityDataType     = 0x0060ULL; // 0 = RoadReflection, 1 = Spatial

constexpr uint32_t  kBindFlagsColorRtSrv         = 0x28u;
constexpr uint32_t  kBindFlagsDepthDsSrv         = 0x48u;
constexpr uint32_t  kMinFullDimForDownscale      = 128u;
constexpr uint32_t  kMinLowResDim                = 64u;
constexpr float     kMaxRoadPlaneHeightDeltaM    = 4.0f;

constexpr uint8_t kSigPrepareView[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0xF8,
};

constexpr uint8_t kSigViewTargetsDtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
};

constexpr uint8_t kSigSetupViewPlanarPlaneMid[14] = {
    0x66, 0x41, 0x0F, 0x7F, 0x86, 0x00, 0x2C, 0x00, 0x00, // movdqa [r14+0x2C00], xmm0
    0xE8, 0xBD, 0x7C, 0xA6, 0xFF,                         // call 0x140139B20
};

constexpr uint8_t kSigSetViewportOffset[37] = {
    0xF3, 0x0F, 0x10, 0x02,                   // movss   xmm0, dword ptr [rdx]
    0x0F, 0x2E, 0x41, 0x40,                   // ucomiss xmm0, dword ptr [rcx + 0x40]
    0x75, 0x0B,                               // jne     +0x0B
    0xF3, 0x0F, 0x10, 0x42, 0x04,             // movss   xmm0, dword ptr [rdx + 0x4]
    0x0F, 0x2E, 0x41, 0x44,                   // ucomiss xmm0, dword ptr [rcx + 0x44]
    0x74, 0x0E,                               // je      +0x0E
    0x48, 0x8B, 0x02,                         // mov     rax, qword ptr [rdx]
    0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, // or      dword ptr [rcx + 0x90], 9
    0x48, 0x89, 0x41, 0x40,                   // mov     qword ptr [rcx + 0x40], rax
    0xF3, 0xC3,                               // repz ret
};

// Exact Frostbite 3 TextureCreateDesc layout verified at 0x1406CC51C..0x1406CC6E4.
struct alignas(16) FbTextureCreateDesc {
    uint32_t debugOrReserved0 = 0u; // +0x00
    uint32_t dimensionFlags   = 1u; // +0x04
    uint32_t reserved08       = 0u; // +0x08
    uint32_t reserved0C       = 0u; // +0x0C
    uint32_t width            = 0u; // +0x10
    uint32_t height           = 0u; // +0x14
    uint32_t depth            = 1u; // +0x18
    uint32_t sliceCount       = 1u; // +0x1C
    uint32_t mipmapCount      = 1u; // +0x20
    uint32_t sampleCount      = 0u; // +0x24
    uint32_t format           = 0u; // +0x28
    uint32_t reserved2C       = 0u; // +0x2C
    uint8_t  flags30          = 0u; // +0x30
    uint8_t  pad31[3]{};            // +0x31..+0x33
    uint32_t bindFlags        = 0u; // +0x34
    uint32_t initialDataCount = 0u; // +0x38
    uint32_t reserved3C       = 0u; // +0x3C
    uint64_t reserved40       = 0u; // +0x40
    uint64_t reserved48       = 0u; // +0x48
    uint64_t reserved50       = 0u; // +0x50
    uint64_t reserved58       = 0u; // +0x58
};
static_assert(sizeof(FbTextureCreateDesc) == 0x60u);

// Exact Frostbite 3 RenderTargetViewDesc layout verified at 0x1406CC720..0x1406CC84C and
// Dx11RenderTargetView::create (0x1405E8451..0x1405E8459 reads readOnlyDepth at +0x60 and
// readOnlyStencil at +0x61; stock prepareView explicitly zeroes [rbp-0x70] = rtvDesc+0x60).
struct alignas(16) FbRenderTargetViewDesc {
    uint8_t  raw[0x70]{};
};
static_assert(sizeof(FbRenderTargetViewDesc) == 0x70u);

using FnFbRefOp          = void(__fastcall*)(void* obj);
using FnFbTexQueryU32    = uint32_t(__fastcall*)(void* tex);
using FnFbCreateTexture  = void*(__fastcall*)(void* dev, void* arena, const void* desc);
using FnFbCreateRtv      = void*(__fastcall*)(void* dev, void* arena, const void* desc);
using FnSetViewportOffset = void(__fastcall*)(void* renderView, const float* offset2);

using PlanarPtrArray = std::array<uintptr_t, kPlanarSlotCount>;

struct PlanarViewSlot {
    uintptr_t      worldRenderer = 0u;
    uintptr_t      viewPtr       = 0u;
    PlanarPtrArray stock{};
    PlanarPtrArray low{};
    uint32_t       fullW         = 0u;
    uint32_t       fullH         = 0u;
    uint32_t       lowW          = 0u;
    uint32_t       lowH          = 0u;
    bool           usingLow      = false;
    bool           inUse         = false;
};

constexpr size_t kMaxTrackedPlanarViews = 8u;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_prepareViewHook{};
ru::NoDestruct<SafetyHookInline> g_viewTargetsDtorHook{};
ru::NoDestruct<SafetyHookMid>    g_setupViewPlanarMidHook{};

std::atomic<uint32_t> g_activePlanarCalls{0u};
std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_canCallSetViewportOffset{false};
std::atomic<bool>     g_loggedFirstLowRes{false};
std::atomic<bool>     g_loggedFirstUnjitter{false};

ru::seh::FaultSite    g_faultUnjitter{"PlanarReflectionOpt::Unjitter"};

SRWLOCK                                                g_planarLock = SRWLOCK_INIT;
std::array<PlanarViewSlot, kMaxTrackedPlanarViews>     g_planarSlots{};

bool CallFbAddRef(uintptr_t objAddr) noexcept {
    uintptr_t vtbl = 0u;
    uintptr_t fnAddr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(objAddr) ||
        !ru::seh::SafeReadPtr(objAddr, vtbl) ||
        !ru::seh::IsPlausibleUserPtr(vtbl) ||
        !ru::seh::SafeReadPtr(vtbl + 0x08ULL, fnAddr) ||
        !ru::seh::IsPlausibleUserPtr(fnAddr)) {
        return false;
    }
    reinterpret_cast<FnFbRefOp>(fnAddr)(reinterpret_cast<void*>(objAddr));
    return true;
}

void CallFbRelease(uintptr_t objAddr) noexcept {
    uintptr_t vtbl = 0u;
    uintptr_t fnAddr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(objAddr) ||
        !ru::seh::SafeReadPtr(objAddr, vtbl) ||
        !ru::seh::IsPlausibleUserPtr(vtbl) ||
        !ru::seh::SafeReadPtr(vtbl + 0x10ULL, fnAddr) ||
        !ru::seh::IsPlausibleUserPtr(fnAddr)) {
        return;
    }
    reinterpret_cast<FnFbRefOp>(fnAddr)(reinterpret_cast<void*>(objAddr));
}

bool QueryFbTexU32(uintptr_t texAddr, uintptr_t vtblOffset, uint32_t& outVal) noexcept {
    outVal = 0u;
    uintptr_t vtbl = 0u;
    uintptr_t fnAddr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(texAddr) ||
        !ru::seh::SafeReadPtr(texAddr, vtbl) ||
        !ru::seh::IsPlausibleUserPtr(vtbl) ||
        !ru::seh::SafeReadPtr(vtbl + vtblOffset, fnAddr) ||
        !ru::seh::IsPlausibleUserPtr(fnAddr)) {
        return false;
    }
    outVal = reinterpret_cast<FnFbTexQueryU32>(fnAddr)(reinterpret_cast<void*>(texAddr));
    return true;
}

void ReleasePlanarSet(PlanarPtrArray& set) noexcept {
    // Release RTVs (indices 4..6) first, before the color/depth textures (indices 0..3) they reference.
    for (size_t i = 4u; i < kPlanarSlotCount; ++i) {
        if (set[i] != 0u) {
            CallFbRelease(set[i]);
            set[i] = 0u;
        }
    }
    for (size_t i = 0u; i < 4u; ++i) {
        if (set[i] != 0u) {
            CallFbRelease(set[i]);
            set[i] = 0u;
        }
    }
}

bool ReadViewPlanarPtrs(uintptr_t viewPtr, PlanarPtrArray& outPtrs) noexcept {
    for (size_t i = 0u; i < kPlanarSlotCount; ++i) {
        uintptr_t p = 0u;
        if (!ru::seh::SafeReadPtr(viewPtr + kOffViewPlanarBase + i * sizeof(uintptr_t), p) ||
            !ru::seh::IsPlausibleUserPtr(p)) {
            return false;
        }
        outPtrs[i] = p;
    }
    return true;
}

bool WriteViewPlanarPtrs(uintptr_t viewPtr, const PlanarPtrArray& ptrs) noexcept {
    for (size_t i = 0u; i < kPlanarSlotCount; ++i) {
        if (!ru::seh::WriteFieldSafeNoProtect<uintptr_t>(
                viewPtr + kOffViewPlanarBase + i * sizeof(uintptr_t),
                ptrs[i])) {
            return false;
        }
    }
    return true;
}

void RestoreStockPtrsIfActive(const PlanarViewSlot& slot) noexcept {
    if (!slot.inUse || !slot.usingLow || !ru::seh::IsPlausibleUserPtr(slot.viewPtr)) {
        return;
    }
    PlanarPtrArray cur{};
    if (ReadViewPlanarPtrs(slot.viewPtr, cur) && cur == slot.low) {
        (void)WriteViewPlanarPtrs(slot.viewPtr, slot.stock);
    }
}

bool CreateLowResPlanarSet(
    uintptr_t dx11DevAddr,
    uintptr_t arenaAddr,
    uint32_t lowW,
    uint32_t lowH,
    uint32_t colorFmt,
    uint32_t depthFmt,
    PlanarPtrArray& outLow) noexcept {
    outLow.fill(0u);

    uintptr_t devVtbl = 0u;
    uintptr_t createTexFnAddr = 0u;
    uintptr_t createRtvFnAddr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(dx11DevAddr) ||
        !ru::seh::IsPlausibleUserPtr(arenaAddr) ||
        !ru::seh::SafeReadPtr(dx11DevAddr, devVtbl) ||
        !ru::seh::IsPlausibleUserPtr(devVtbl) ||
        !ru::seh::SafeReadPtr(devVtbl + 0x78ULL, createTexFnAddr) ||
        !ru::seh::SafeReadPtr(devVtbl + 0x88ULL, createRtvFnAddr) ||
        !ru::seh::IsPlausibleUserPtr(createTexFnAddr) ||
        !ru::seh::IsPlausibleUserPtr(createRtvFnAddr)) {
        return false;
    }

    auto* const devObj   = reinterpret_cast<void*>(dx11DevAddr);
    auto* const arenaObj = reinterpret_cast<void*>(arenaAddr);
    const auto createTex = reinterpret_cast<FnFbCreateTexture>(createTexFnAddr);
    const auto createRtv = reinterpret_cast<FnFbCreateRtv>(createRtvFnAddr);

    FbTextureCreateDesc texDesc{};
    texDesc.dimensionFlags = 1u;
    texDesc.width          = lowW;
    texDesc.height         = lowH;
    texDesc.depth          = 1u;
    texDesc.sliceCount     = 1u;
    texDesc.mipmapCount    = 1u;
    texDesc.sampleCount    = 0u;
    texDesc.format         = colorFmt;
    texDesc.bindFlags      = kBindFlagsColorRtSrv;

    for (size_t i = 0u; i < 3u; ++i) {
        void* tex = createTex(devObj, arenaObj, &texDesc);
        const auto texAddr = reinterpret_cast<uintptr_t>(tex);
        if (!ru::seh::IsPlausibleUserPtr(texAddr) || !CallFbAddRef(texAddr)) {
            ReleasePlanarSet(outLow);
            return false;
        }
        outLow[i] = texAddr;
    }

    texDesc.format    = depthFmt;
    texDesc.bindFlags = kBindFlagsDepthDsSrv;
    {
        void* depthTex = createTex(devObj, arenaObj, &texDesc);
        const auto depthAddr = reinterpret_cast<uintptr_t>(depthTex);
        if (!ru::seh::IsPlausibleUserPtr(depthAddr) || !CallFbAddRef(depthAddr)) {
            ReleasePlanarSet(outLow);
            return false;
        }
        outLow[3] = depthAddr;
    }

    for (size_t i = 0u; i < 3u; ++i) {
        FbRenderTargetViewDesc rtvDesc{};
        std::memcpy(&rtvDesc.raw[0x10], &outLow[i], sizeof(uintptr_t));
        std::memcpy(&rtvDesc.raw[0x50], &outLow[3], sizeof(uintptr_t));

        void* rtv = createRtv(devObj, arenaObj, &rtvDesc);
        const auto rtvAddr = reinterpret_cast<uintptr_t>(rtv);
        if (!ru::seh::IsPlausibleUserPtr(rtvAddr) || !CallFbAddRef(rtvAddr)) {
            ReleasePlanarSet(outLow);
            return false;
        }
        outLow[4u + i] = rtvAddr;
    }

    return true;
}

void DetachAndReleaseViews(uintptr_t matchWorldRenderer, uintptr_t matchViewPtr, bool detachAll) noexcept {
    std::array<PlanarPtrArray, kMaxTrackedPlanarViews> setsToRelease{};
    size_t releaseCount = 0u;

    AcquireSRWLockExclusive(&g_planarLock);
    for (auto& slot : g_planarSlots) {
        if (!slot.inUse) {
            continue;
        }
        const bool matched =
            detachAll ||
            (matchWorldRenderer != 0u && slot.worldRenderer == matchWorldRenderer) ||
            (matchViewPtr != 0u && slot.viewPtr == matchViewPtr);
        if (!matched) {
            continue;
        }
        RestoreStockPtrsIfActive(slot);
        setsToRelease[releaseCount++] = slot.low;
        slot = PlanarViewSlot{};
    }
    ReleaseSRWLockExclusive(&g_planarLock);

    for (size_t i = 0u; i < releaseCount; ++i) {
        ReleasePlanarSet(setsToRelease[i]);
    }
}

void __fastcall Hooked_PrepareView(void* worldRendererPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePlanarCalls);
    const auto wrAddr = reinterpret_cast<uintptr_t>(worldRendererPtr);

    // Restore stock planar pointers on all views of this WorldRenderer BEFORE prepareView
    // runs WorldRendererViewTargets::operator=, so Frostbite releases its own objects cleanly.
    if (ru::seh::IsPlausibleUserPtr(wrAddr)) {
        DetachAndReleaseViews(wrAddr, 0u, false);
    }

    if (*g_prepareViewHook) {
        g_prepareViewHook->call<void>(worldRendererPtr);
    }

    if (!ru::seh::IsPlausibleUserPtr(wrAddr)) {
        return;
    }

    uintptr_t arenaAddr = 0u;
    uintptr_t wrsAddr   = 0u;
    uintptr_t dx11Dev   = 0u;
    uint8_t   planarEn  = 0u;
    if (!ru::seh::SafeReadPtr(wrAddr + kOffWorldRendererArena, arenaAddr) ||
        !ru::seh::SafeReadPtr(wrAddr + kOffWorldRendererSettings, wrsAddr) ||
        !ru::seh::SafeReadPtr(kGlobalDx11RenderDevice, dx11Dev) ||
        !ru::seh::IsPlausibleUserPtr(arenaAddr) ||
        !ru::seh::IsPlausibleUserPtr(wrsAddr) ||
        !ru::seh::IsPlausibleUserPtr(dx11Dev) ||
        !ru::seh::SafeReadU8(wrsAddr + kOffWrsPlanarEnable, planarEn) ||
        planarEn == 0u) {
        return;
    }

    for (size_t i = 0u; i < kWorldRendererViewCount; ++i) {
        const uintptr_t viewPtr = wrAddr + kOffWorldRendererViewsBase + i * kStrideWorldRendererView;
        PlanarPtrArray stock{};
        if (!ReadViewPlanarPtrs(viewPtr, stock)) {
            continue;
        }

        uint32_t fullW    = 0u;
        uint32_t fullH    = 0u;
        uint32_t colorFmt = 0u;
        uint32_t depthFmt = 0u;
        if (!QueryFbTexU32(stock[0], 0x58ULL, fullW) ||
            !QueryFbTexU32(stock[0], 0x60ULL, fullH) ||
            !QueryFbTexU32(stock[0], 0x48ULL, colorFmt) ||
            !QueryFbTexU32(stock[3], 0x48ULL, depthFmt) ||
            fullW < kMinFullDimForDownscale ||
            fullH < kMinFullDimForDownscale) {
            continue;
        }

        uint32_t lowW = (fullW / 2u) & ~3u;
        uint32_t lowH = (fullH / 2u) & ~3u;
        if (lowW < kMinLowResDim) lowW = kMinLowResDim;
        if (lowH < kMinLowResDim) lowH = kMinLowResDim;
        if (lowW >= fullW || lowH >= fullH) {
            continue;
        }

        PlanarPtrArray low{};
        if (!CreateLowResPlanarSet(dx11Dev, arenaAddr, lowW, lowH, colorFmt, depthFmt, low)) {
            continue;
        }

        bool stored = false;
        AcquireSRWLockExclusive(&g_planarLock);
        for (auto& slot : g_planarSlots) {
            if (!slot.inUse) {
                slot.worldRenderer = wrAddr;
                slot.viewPtr       = viewPtr;
                slot.stock         = stock;
                slot.low           = low;
                slot.fullW         = fullW;
                slot.fullH         = fullH;
                slot.lowW          = lowW;
                slot.lowH          = lowH;
                slot.usingLow      = false;
                slot.inUse         = true;
                stored             = true;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_planarLock);

        if (!stored) {
            ReleasePlanarSet(low);
        }
    }
}

void __fastcall Hooked_ViewTargetsDtor(void* viewPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePlanarCalls);
    const auto viewAddr = reinterpret_cast<uintptr_t>(viewPtr);
    if (ru::seh::IsPlausibleUserPtr(viewAddr)) {
        DetachAndReleaseViews(0u, viewAddr, false);
    }
    if (*g_viewTargetsDtorHook) {
        g_viewTargetsDtorHook->call<void>(viewPtr);
    }
}

bool ShouldUseLowResPlanar(uintptr_t viewPtr, uintptr_t planarEntityPtr, const float (&planeEq)[4]) noexcept {
    // Keep full 0.4x resolution outside live gameplay, during loading, in Hideout/Garage,
    // in Photo Mode, or whenever weather wetness/rain/snow is active or unknown.
    if (!ru::state::IsGameplaySimActive() ||
        ru::state::IsLoadingBurstWindowActive() ||
        !ru::state::IsUiContextStateReady() ||
        ru::state::IsInGarageOrHideout() ||
        ru::state::IsPhotoModeActive() ||
        !ru::state::IsWeatherStateValid() ||
        ru::state::IsWeatherWet()) {
        return false;
    }

    // Preserve full 0.4x resolution for placed Spatial PlanarReflectionEntity instances
    // (coastal water surfaces, indoor reflective floors, mirrors: PlanarReflectionType_Spatial == 1).
    if (ru::seh::IsPlausibleUserPtr(planarEntityPtr)) {
        uintptr_t dataPtr = 0u;
        int32_t   planarType = 1;
        if (!ru::seh::SafeReadPtr(planarEntityPtr + kOffEntityData, dataPtr) ||
            !ru::seh::IsPlausibleUserPtr(dataPtr) ||
            !ru::seh::SafeReadI32(dataPtr + kOffPlanarEntityDataType, planarType) ||
            planarType != 0) {
            return false;
        }
    }

    // Preserve full 0.4x resolution if both planar blur passes are disabled (sharp mirror/water surface).
    int32_t vertBlur  = 0;
    int32_t horizBlur = 0;
    if (!ru::seh::SafeReadI32(viewPtr + kOffViewPlanarVertBlur, vertBlur) ||
        !ru::seh::SafeReadI32(viewPtr + kOffViewPlanarHorizBlur, horizBlur) ||
        (vertBlur == 0 && horizBlur == 0)) {
        return false;
    }

    // Preserve full 0.4x resolution on bridges/overpasses/cliffs overlooking water bodies
    // (where the camera sits > 4 m above a horizontal reflection plane).
    const float ny = planeEq[1];
    const float d  = planeEq[3];
    float cameraY  = 0.0f;
    if (!std::isfinite(ny) || !std::isfinite(d) ||
        !ru::seh::SafeReadF32(viewPtr + kOffViewCurrCameraY, cameraY) ||
        !std::isfinite(cameraY)) {
        return false;
    }
    if (ny > 0.95f) {
        const float planeY = -d / ny;
        if (std::fabs(cameraY - planeY) > kMaxRoadPlaneHeightDeltaM) {
            return false;
        }
    }

    return true;
}

bool ClearPlanarReflectionViewportOffsetSeh(uintptr_t viewPtr) noexcept {
    __try {
        const uintptr_t planarCurr = viewPtr + kOffViewPlanarCurrRenderView;
        const uintptr_t planarCull = viewPtr + kOffViewPlanarCullRenderView;
        if (!ru::seh::IsPlausibleUserPtr(planarCurr) ||
            !ru::seh::IsPlausibleUserPtr(planarCull)) {
            return false;
        }
        static constexpr float kZeroOffset[2] = {0.0f, 0.0f};
        const auto setViewportOffset =
            reinterpret_cast<FnSetViewportOffset>(kAddrRenderViewSetViewportOff);
        setViewportOffset(reinterpret_cast<void*>(planarCurr), kZeroOffset);
        setViewportOffset(reinterpret_cast<void*>(planarCull), kZeroOffset);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultUnjitter, GetExceptionCode())) {
        return false;
    }
}

void OnSetupViewPlanarPlaneMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePlanarCalls);

    const uintptr_t viewPtr = ctx.r14;
    if (!ru::seh::IsPlausibleUserPtr(viewPtr)) {
        return;
    }

    if (g_canCallSetViewportOffset.load(std::memory_order_acquire) &&
        (ru::display::IsTemporalAccumulationActive() ||
         ru::display::GetJitterViewState(0u).mode != JitterMode::Off)) {
        if (ClearPlanarReflectionViewportOffsetSeh(viewPtr) &&
            !g_loggedFirstUnjitter.exchange(true, std::memory_order_relaxed)) {
            log::Info("PlanarReflectionOpt: cleared subpixel jitter viewportOffset on planar reflection views.");
        }
    }

    const float planeEq[4] = {
        ctx.xmm0.f32[0],
        ctx.xmm0.f32[1],
        ctx.xmm0.f32[2],
        ctx.xmm0.f32[3],
    };
    const bool wantLowBase = ShouldUseLowResPlanar(viewPtr, ctx.rdi, planeEq);
    const bool isFsr = (ru::display::GetActiveTemporalAaKind() == TemporalAaKind::Fsr);

    AcquireSRWLockExclusive(&g_planarLock);
    for (auto& slot : g_planarSlots) {
        if (!slot.inUse || slot.viewPtr != viewPtr) {
            continue;
        }
        // Under Fsr, also preserve 0.4x if 0.2x would drop below 128x72.
        const bool wantLow = wantLowBase && (!isFsr || (slot.lowW >= 128u && slot.lowH >= 72u));
        if (slot.usingLow != wantLow) {
            PlanarPtrArray cur{};
            const PlanarPtrArray& expected = slot.usingLow ? slot.low : slot.stock;
            const PlanarPtrArray& target   = wantLow ? slot.low : slot.stock;
            if (ReadViewPlanarPtrs(viewPtr, cur) && cur == expected) {
                if (WriteViewPlanarPtrs(viewPtr, target)) {
                    slot.usingLow = wantLow;
                    if (wantLow && !g_loggedFirstLowRes.exchange(true, std::memory_order_relaxed)) {
                        log::Info("PlanarReflectionOpt: engaged dry-inland 0.2x planar reflection scale (%ux%u vs stock %ux%u).",
                                  slot.lowW, slot.lowH, slot.fullW, slot.fullH);
                    }
                }
            }
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_planarLock);
}

} // namespace

void InstallPlanarReflectionOpt() noexcept {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const bool pdataOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrSetupViewPlanarPlaneMid,
            kAddrSetupViewChunk11Begin,
            kAddrSetupViewChunk11End,
            "WorldRenderer::setupView_chunk11",
            true);

    if (!pdataOk) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("PlanarReflectionOpt: setupView_chunk11 .pdata mismatch; skipped.");
        return;
    }

    const bool setViewportOk = ru::hooks::VerifyPrologueBytes(
        kAddrRenderViewSetViewportOff,
        kSigSetViewportOffset,
        sizeof(kSigSetViewportOffset),
        "PlanarReflectionOpt::SetViewportOffset");
    g_canCallSetViewportOffset.store(setViewportOk, std::memory_order_release);
    if (!setViewportOk) {
        log::Warn("PlanarReflectionOpt: RenderView::setViewportOffset verification failed; planar unjitter disabled.");
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activePlanarCalls, 200);
    const bool ok =
        tx.AddInlineVerified(
            g_prepareViewHook,
            kAddrPrepareViewBegin,
            kAddrPrepareViewEnd,
            kSigPrepareView,
            sizeof(kSigPrepareView),
            reinterpret_cast<void*>(&Hooked_PrepareView),
            "PlanarReflectionOpt::prepareView",
            true) &&
        tx.AddInlineVerified(
            g_viewTargetsDtorHook,
            kAddrViewTargetsDtorBegin,
            kAddrViewTargetsDtorEnd,
            kSigViewTargetsDtor,
            sizeof(kSigViewTargetsDtor),
            reinterpret_cast<void*>(&Hooked_ViewTargetsDtor),
            "PlanarReflectionOpt::viewTargetsDtor",
            true) &&
        tx.AddMidVerified(
            g_setupViewPlanarMidHook,
            kAddrSetupViewPlanarPlaneMid,
            kSigSetupViewPlanarPlaneMid,
            sizeof(kSigSetupViewPlanarPlaneMid),
            &OnSetupViewPlanarPlaneMid,
            "PlanarReflectionOpt::setupViewPlanarPlane");

    if (ok) {
        tx.Commit();
        log::Info("PlanarReflectionOpt: armed weather/zone-aware 0.2x dry-inland / 0.4x wet-water-garage planar scaling.");
    } else {
        tx.Rollback();
        g_installed.store(false, std::memory_order_release);
        log::Warn("PlanarReflectionOpt: verification or hook install failed; rolled back.");
    }
}

} // namespace ru::display
