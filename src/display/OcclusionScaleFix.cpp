// SPDX-License-Identifier: MIT
#include "display/OcclusionScaleFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000, ASLR off) PE .pdata & addresses:
// - WorldViewParams (wrView + 0x570):
//     +0x1C (u32): scaled internal render target width  (W_int)
//     +0x20 (u32): scaled internal render target height (H_int)
//     +0x44 (u16): unscaled output viewport width       (W_out)
//     +0x46 (u16): unscaled output viewport height      (H_out)
constexpr size_t   kOffWorldViewParamsScaledWidth  = 0x1CULL;
constexpr size_t   kOffWorldViewParamsScaledHeight = 0x20ULL;
constexpr uint32_t kMinPlausibleDim                = 64u;
constexpr uint32_t kMaxPlausibleDim                = 16384u;

// Site 1: LensFlareRenderer::drawOcclusionQueries (.pdata 0x1406DB440..0x1406DB9F7)
//   0x1406DB55C: movzx eax, word [rdi+0x44]; movd xmm9, eax; cvtdq2ps xmm9, xmm9; movzx eax, word [rdi+0x46]
//   0x1406DB576: mov eax, [rip+0x1660960]; lea rdi, [rip+0x166090d]; test al, 1  (rdi = WorldViewParams*)
constexpr uintptr_t kAddrRenderOccludersStart  = 0x1406DB440ULL;
constexpr uintptr_t kAddrRenderOccludersEnd    = 0x1406DB9F7ULL;
constexpr uintptr_t kAddrRenderOccludersLoadVp = 0x1406DB55CULL;
constexpr uintptr_t kAddrRenderOccludersHook   = 0x1406DB576ULL;

// Site 2: OcclusionQueryManager::update (.pdata entry chunk 0x1406F11D0..0x1406F1239)
//   0x1406F11E1: movzx eax, word [r8+0x46]   (H_out -> xmm6)
//   0x1406F11FB: movzx eax, word [r8+0x44]   (W_out -> xmm0)
//   0x1406F121F: mulss xmm6, xmm0; sar rdx, 8; mov rax, rdx  (r10 = WorldViewParams*)
constexpr uintptr_t kAddrSkyVisStart   = 0x1406F11D0ULL;
constexpr uintptr_t kAddrSkyVisEnd     = 0x1406F1239ULL;
constexpr uintptr_t kAddrSkyVisLoadH   = 0x1406F11E1ULL;
constexpr uintptr_t kAddrSkyVisLoadW   = 0x1406F11FBULL;
constexpr uintptr_t kAddrSkyVisHook    = 0x1406F121FULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_lensFlareOccluderHook{};
ru::NoDestruct<SafetyHookMid> g_skyVisHook{};
std::atomic<bool>             g_installed{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<bool>             g_loggedLensFlareScaleOnce{false};
std::atomic<bool>             g_loggedSkyVisScaleOnce{false};

bool ReadScaledDimensions(uintptr_t worldViewParamsAddr, uint32_t& outW, uint32_t& outH) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldViewParamsAddr)) {
        return false;
    }
    uint32_t w = 0;
    uint32_t h = 0;
    if (!ru::seh::SafeReadU32(worldViewParamsAddr + kOffWorldViewParamsScaledWidth, w) ||
        !ru::seh::SafeReadU32(worldViewParamsAddr + kOffWorldViewParamsScaledHeight, h)) {
        return false;
    }
    if (w < kMinPlausibleDim || w > kMaxPlausibleDim ||
        h < kMinPlausibleDim || h > kMaxPlausibleDim) {
        return false;
    }
    outW = w;
    outH = h;
    return true;
}

void ApplyScaledViewport(
    uintptr_t worldViewParamsAddr,
    float& inOutW,
    float& inOutH,
    std::atomic<bool>& loggedOnce,
    const char* passName) noexcept {
    uint32_t scaledW = 0;
    uint32_t scaledH = 0;
    if (!ReadScaledDimensions(worldViewParamsAddr, scaledW, scaledH)) {
        return;
    }

    const float unscaledW = inOutW;
    const float unscaledH = inOutH;
    const float fScaledW = static_cast<float>(scaledW);
    const float fScaledH = static_cast<float>(scaledH);
    inOutW = fScaledW;
    inOutH = fScaledH;

    if ((std::fabs(fScaledW - unscaledW) > 0.5f || std::fabs(fScaledH - unscaledH) > 0.5f) &&
        !loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "OcclusionScaleFix: %s expected viewport %.0fx%.0f -> %ux%u (scaled).",
            passName,
            static_cast<double>(unscaledW),
            static_cast<double>(unscaledH),
            scaledW,
            scaledH);
    }
}

void OnLensFlareOccluderViewport(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    ApplyScaledViewport(ctx.rdi, ctx.xmm9.f32[0], ctx.xmm10.f32[0], g_loggedLensFlareScaleOnce, "LensFlare");
}

void OnSkyVisibilityViewport(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    ApplyScaledViewport(ctx.r10, ctx.xmm0.f32[0], ctx.xmm6.f32[0], g_loggedSkyVisScaleOnce, "SkyVisibility");
}

bool TryInstallMidSite(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t siteAddr,
    uintptr_t pdataStart,
    uintptr_t pdataEnd,
    const uint8_t* expectedHookBytes,
    size_t expectedHookLen,
    safetyhook::MidHookFn callback,
    const char* label) noexcept {
    if (!ru::hooks::VerifyFunctionPdataContaining(siteAddr, pdataStart, pdataEnd, label, true)) {
        return false;
    }
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMidVerified(slot, siteAddr, expectedHookBytes, expectedHookLen, callback, label)) {
        return false;
    }
    tx.Commit();
    return true;
}

} // namespace

void InstallOcclusionScaleFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    static constexpr uint8_t kSigRenderOccludersLoadVp[17] = {
        0x0F, 0xB7, 0x47, 0x44,             // movzx eax, word ptr [rdi + 0x44]
        0x66, 0x44, 0x0F, 0x6E, 0xC8,       // movd xmm9, eax
        0x45, 0x0F, 0x5B, 0xC9,             // cvtdq2ps xmm9, xmm9
        0x0F, 0xB7, 0x47, 0x46,             // movzx eax, word ptr [rdi + 0x46]
    };
    static constexpr uint8_t kSigRenderOccludersHook[15] = {
        0x8B, 0x05, 0x60, 0x09, 0x66, 0x01, // mov eax, dword ptr [rip + 0x1660960]
        0x48, 0x8D, 0x3D, 0x0D, 0x09, 0x66, 0x01, // lea rdi, [rip + 0x166090d]
        0xA8, 0x01,                         // test al, 1
    };

    static constexpr uint8_t kSigSkyVisLoadH[5] = {0x41, 0x0F, 0xB7, 0x40, 0x46}; // movzx eax, word [r8 + 0x46]
    static constexpr uint8_t kSigSkyVisLoadW[5] = {0x41, 0x0F, 0xB7, 0x40, 0x44}; // movzx eax, word [r8 + 0x44]
    static constexpr uint8_t kSigSkyVisHook[11] = {
        0xF3, 0x0F, 0x59, 0xF0,             // mulss xmm6, xmm0
        0x48, 0xC1, 0xFA, 0x08,             // sar rdx, 8
        0x48, 0x8B, 0xC2,                   // mov rax, rdx
    };

    bool lensFlareInstalled = false;
    if (ru::hooks::VerifyPrologueBytes(
            kAddrRenderOccludersLoadVp,
            kSigRenderOccludersLoadVp,
            sizeof(kSigRenderOccludersLoadVp),
            "OcclusionScaleFix::LensFlareLoadVp")) {
        lensFlareInstalled = TryInstallMidSite(
            g_lensFlareOccluderHook,
            kAddrRenderOccludersHook,
            kAddrRenderOccludersStart,
            kAddrRenderOccludersEnd,
            kSigRenderOccludersHook,
            sizeof(kSigRenderOccludersHook),
            &OnLensFlareOccluderViewport,
            "OcclusionScaleFix::LensFlareOccluderViewport");
    }

    bool skyVisInstalled = false;
    if (ru::hooks::VerifyPrologueBytes(
            kAddrSkyVisLoadH, kSigSkyVisLoadH, sizeof(kSigSkyVisLoadH), "OcclusionScaleFix::SkyVisLoadH") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrSkyVisLoadW, kSigSkyVisLoadW, sizeof(kSigSkyVisLoadW), "OcclusionScaleFix::SkyVisLoadW")) {
        skyVisInstalled = TryInstallMidSite(
            g_skyVisHook,
            kAddrSkyVisHook,
            kAddrSkyVisStart,
            kAddrSkyVisEnd,
            kSigSkyVisHook,
            sizeof(kSigSkyVisHook),
            &OnSkyVisibilityViewport,
            "OcclusionScaleFix::SkyVisibilityViewport");
    }

    if (!lensFlareInstalled && !skyVisInstalled) {
        g_installed.store(false, std::memory_order_release);
    }

    log::Info(
        "OcclusionScaleFix installed (LensFlare=%d @ 0x%llX, SkyVisibility=%d @ 0x%llX).",
        lensFlareInstalled ? 1 : 0,
        static_cast<unsigned long long>(kAddrRenderOccludersHook),
        skyVisInstalled ? 1 : 0,
        static_cast<unsigned long long>(kAddrSkyVisHook));
}

void ShutdownOcclusionScaleFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_skyVisHook) {
        (void)g_skyVisHook->disable();
    }
    if (*g_lensFlareOccluderHook) {
        (void)g_lensFlareOccluderHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        if (*g_skyVisHook) {
            g_skyVisHook->reset();
        }
        if (*g_lensFlareOccluderHook) {
            g_lensFlareOccluderHook->reset();
        }
    } else {
        log::Warn("OcclusionScaleFix: shutdown drain timed out; retaining disabled hook stubs.");
    }
}

} // namespace ru::display
