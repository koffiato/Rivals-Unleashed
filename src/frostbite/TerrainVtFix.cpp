// SPDX-License-Identifier: MIT
#include "frostbite/TerrainVtFix.h"

#include "frostbite/EngineSettings.h"
#include "core/RuntimeState.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite {
namespace {

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// Verified VisualTerrain / TerrainTextureTree / TerrainIndirectionTexture addresses in NFS14.exe v1.4.0.0 x64:
// - 0x14063F829 (6B `2B B3 50 02 00 00` = `sub esi, [rbx+0x250]`), mid-hook @ 0x14063F82F
// - 0x1406418CD (7B `44 2B AF 50 02 00 00` = `sub r13d, [rdi+0x250]`), mid-hook @ 0x1406418D4
// - 0x14061D730 (7B `44 2B BB C8 00 00 00` = `sub r15d, [rbx+0xC8]` in TerrainStreamingTree::update chunk 0x14061D654..0x14061D79B, 16B clear before loop target 0x14061D740)
// - 0x140635F7B (8B `48 8B 56 18 48 8B 4E 10` = `mov rdx, [rsi+0x18]; mov rcx, [rsi+0x10]` in VisualTerrain::applySettings)
// - 0x140630ECF (8B `4C 8D 9C 24 E0 00 00 00` = `lea r11, [rsp+0xE0]` epilogue of TerrainIndirectionTexture::init 0x140630950..0x140630F09, rsi=this)
// - 0x1406365F7 (8B `41 0F 2E 65 D0 8B 47 10` = `ucomiss xmm4, [r13-0x30]; mov eax, [rdi+0x10]` in TerrainVtIndir job 0x140636421..0x140636886)
constexpr uintptr_t kAddrRetire1FuncStart         = 0x14063F7E0ULL;
constexpr uintptr_t kAddrRetire1FuncEnd           = 0x14063FB51ULL;
constexpr uintptr_t kAddrTerrainVtRetire1Insn     = 0x14063F829ULL;
constexpr uintptr_t kAddrTerrainVtRetire1Hook     = 0x14063F82FULL;
constexpr uintptr_t kAddrRetire2FuncStart         = 0x140641569ULL;
constexpr uintptr_t kAddrRetire2FuncEnd           = 0x140641A95ULL;
constexpr uintptr_t kAddrTerrainVtRetire2Insn     = 0x1406418CDULL;
constexpr uintptr_t kAddrTerrainVtRetire2Hook     = 0x1406418D4ULL;
constexpr uintptr_t kAddrStreamingRetireChunkStart = 0x14061D654ULL;
constexpr uintptr_t kAddrStreamingRetireChunkEnd   = 0x14061D79BULL;
constexpr uintptr_t kAddrStreamingRetireHook       = 0x14061D730ULL;
constexpr uintptr_t kAddrTerrainCommitEntryMid     = 0x14061D6BDULL;
constexpr uintptr_t kAddrTerrainCommitGateMid      = 0x14061D6E8ULL;
constexpr uintptr_t kAddrTerrainCommitDeferTarget  = 0x14061D70BULL;
constexpr uintptr_t kAddrApplySettingsStart       = 0x140635EB0ULL;
constexpr uintptr_t kAddrApplySettingsEnd         = 0x1406363E9ULL;
constexpr uintptr_t kAddrVisualTerrainApplyCopy   = 0x140635F7BULL;
constexpr uintptr_t kAddrIndirInitStart           = 0x140630950ULL;
constexpr uintptr_t kAddrIndirInitEnd             = 0x140630F09ULL;
constexpr uintptr_t kAddrIndirInitEpilogue        = 0x140630ECFULL;
constexpr uintptr_t kAddrIndirJobChunkStart       = 0x140636421ULL;
constexpr uintptr_t kAddrIndirJobChunkEnd         = 0x140636886ULL;
constexpr uintptr_t kAddrIndirJobOriginCmp        = 0x1406365F7ULL;

// VisualTerrain::update (0x140628600..0x140628FA7, runs at client render FPS):
// - 0x1406288D3/8E0: hardcoded 0.6/0.4 camera velocity EMA shrinks tau 65.3 -> 32.6/16.3/8.2 ms at 60/120/240 FPS.
// - 0x140628959: `divss xmm0, xmm7` computes LodCenterExtrapolationDistanceMax / renderDt, inflating max
//   extrapolation velocity 2x/4x/8x at 60/120/240 FPS. Hook post-clamp at 0x140628965 (6B `movss [rsp+0x60], xmm0`)
//   with zero ctx.rip jump so SafetyHook never overlaps a resumed instruction.
constexpr uintptr_t kAddrVisualTerrainUpdStart    = 0x140628600ULL;
constexpr uintptr_t kAddrVisualTerrainUpdEnd      = 0x140628FA7ULL;
constexpr uintptr_t kAddrVisualTerrainVelEmaSite  = 0x1406288EDULL;
constexpr uintptr_t kAddrVisualTerrainExtrapSite  = 0x140628965ULL;

// HbaoSystem::drawHbaoTemporalComposite (0x1405C63E0..0x1405C676A, runs at client render FPS):
// HbaoTemporalFilterMaxNumFrames (default 8 -> 267 ms @ 30 FPS) shrinks to 133/67/33 ms at 60/120/240 FPS
// when stock HBAO or HbaoFull is active. CurrentN is L8 (0..255), so scaling up to 64 keeps 267 ms parity.
constexpr uintptr_t kAddrHbaoTempCompStart        = 0x1405C63E0ULL;
constexpr uintptr_t kAddrHbaoTempCompEnd          = 0x1405C676AULL;
constexpr uintptr_t kAddrHbaoTempMaxFramesSite    = 0x1405C66AAULL;

constexpr float     kIndirOriginSentinel        = -1.0e9f;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire1Hook{};
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire2Hook{};
ru::NoDestruct<SafetyHookMid> g_terrainStreamingRetireHook{};
ru::NoDestruct<SafetyHookMid> g_visualTerrainApplyHook{};
ru::NoDestruct<SafetyHookMid> g_terrainIndirInitHook{};
ru::NoDestruct<SafetyHookMid> g_terrainIndirOriginCmpHook{};
ru::NoDestruct<SafetyHookMid> g_visualTerrainVelEmaHook{};
ru::NoDestruct<SafetyHookMid> g_visualTerrainExtrapHook{};
ru::NoDestruct<SafetyHookMid> g_hbaoTempMaxFramesHook{};
ru::NoDestruct<SafetyHookMid> g_terrainCommitEntryHook{};
ru::NoDestruct<SafetyHookMid> g_terrainCommitGateHook{};
std::atomic<uint32_t>         g_activeTerrainCalls{0};
std::atomic<uint32_t>         g_indirNanHealCount{0};
std::atomic<int64_t>          g_terrainCommitBudgetTicks{0};
std::atomic<int64_t>          g_terrainCommitDeadlineQpc{0};
std::atomic<uint32_t>         g_terrainCommitCount{0u};
std::atomic<bool>             g_terrainCommitExceeded{false};
std::atomic<int64_t>          g_hbaoLastQpc{0};
std::atomic<uint32_t>         g_hbaoEmaDtBits{0x3D088889u}; // 1/30f
double                        g_hbaoInvQpcFreq = 0.0;

ru::seh::FaultSite g_vtReadSourceFault{"TerrainVtFix::ReadSourceSettings"};
ru::seh::FaultSite g_vtIndirInitFault{"TerrainVtFix::SanitizeIndirInit"};
ru::seh::FaultSite g_vtIndirOriginFault{"TerrainVtFix::SanitizeIndirOrigin"};

uint32_t GetEffectiveTerrainRetireWaitFrames() noexcept {
    if (ru::state::IsLoadingBurstWindowActive()) {
        return 2u;
    }
    return ru::frostbite::GetTerrainVtSlotWaitFrames();
}

void OnTerrainVtRetire1(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    uint32_t fc = 0u;
    if (!ru::seh::SafeReadU32(ctx.rbx + 0x178ULL, fc)) {
        return;
    }
    const uint32_t waitFrames = GetEffectiveTerrainRetireWaitFrames();
    ctx.rsi                   = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

void OnTerrainVtRetire2(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    uint32_t fc = 0u;
    if (!ru::seh::SafeReadU32(ctx.rdi + 0x178ULL, fc)) {
        return;
    }
    const uint32_t waitFrames = GetEffectiveTerrainRetireWaitFrames();
    ctx.r13                   = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

// TerrainStreamingTree::update (0x14061D730) retires heightfield/mask/color streaming
// atlas slots using `fc - m_gpuCount` ([rbx+0xC8] = 1 on single-GPU), allowing the CPU
// to reuse atlas tiles 1 frame later at high FPS while the GPU is still sampling them.
void OnTerrainStreamingRetire(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    uint32_t fc = 0u;
    uint32_t gpuCount = 0u;
    if (!ru::seh::SafeReadU32(ctx.rbx + 0xC4ULL, fc) ||
        !ru::seh::SafeReadU32(ctx.rbx + 0xC8ULL, gpuCount)) {
        return;
    }
    const uint32_t targetWait = GetEffectiveTerrainRetireWaitFrames();
    const uint32_t waitFrames = (targetWait > gpuCount) ? targetWait : gpuCount;
    const uint32_t desired    = (fc > waitFrames) ? (fc - waitFrames) : 0u;
    // Relocated `sub r15d, dword ptr [rbx + 0xC8]` runs immediately after this mid-hook,
    // leaving r15d == desired (mod 2^32, zero-extended to r15).
    ctx.r15 = static_cast<uintptr_t>(static_cast<uint32_t>(desired + gpuCount));
}

uint8_t* ReadVisualTerrainSourceSettingsSeh(uintptr_t visualTerrainAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(visualTerrainAddr)) {
        return nullptr;
    }
    __try {
        auto* src         = *reinterpret_cast<uint8_t* const*>(visualTerrainAddr + 0x18ULL);
        const auto srcAddr = reinterpret_cast<uintptr_t>(src);
        if (!ru::seh::IsPlausibleUserPtr(srcAddr)) {
            return nullptr;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(srcAddr);
        if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return nullptr;
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(srcAddr + 0xD0ULL);
        return src;
    } __except (ru::seh::RecordFaultFilter(g_vtReadSourceFault, GetExceptionCode())) {
        return nullptr;
    }
}

void OnVisualTerrainApplySettings(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    uint8_t* srcBytes = ReadVisualTerrainSourceSettingsSeh(ctx.rsi);
    if (!srcBytes) {
        return;
    }
    ru::frostbite::ClampVisualTerrainSettings(
        srcBytes,
        ru::frostbite::GetTerrainVtSlotWaitFrames(),
        "TerrainVtFix");
}

// Vanilla Frostbite 3 bug in TerrainIndirectionTexture::init (0x140630950):
// allocates the 0xB0-stride cascade array and each cascade's 64x64 RGBA8 CPU mip buffers
// from unzeroed MemoryArena memory, leaving +0x64/+0x68 (prevOriginX/Z) uninitialized.
// On atlas rebuilds, recycled RGBA8 pixels (0xFF8xxxxx..0xFFFFFFFF) are IEEE-754 NaNs,
// and TerrainVtIndir (0x1406365F7..0x14063660E) compares them with /fp:fast ucomiss + jne/je
// without jp, permanently skipping clipmap population for every affected cascade.
uint32_t SanitizeTerrainIndirCascadesSeh(uintptr_t indirMgrAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(indirMgrAddr)) {
        return 0u;
    }
    __try {
        const uintptr_t arrAddr    = *reinterpret_cast<const uintptr_t*>(indirMgrAddr + 0x00ULL);
        const uint32_t cascadeCnt  = *reinterpret_cast<const uint32_t*>(indirMgrAddr + 0xD8ULL);
        const uint32_t mipCnt      = *reinterpret_cast<const uint32_t*>(indirMgrAddr + 0x138ULL);
        if (!ru::seh::IsPlausibleUserPtr(arrAddr) || cascadeCnt == 0u || cascadeCnt > 16u) {
            return 0u;
        }
        const uint32_t clampedMips = (mipCnt <= 5u) ? mipCnt : 5u;
        uint32_t sanitized = 0u;
        for (uint32_t i = 0u; i < cascadeCnt; ++i) {
            const uintptr_t entry = arrAddr + static_cast<uintptr_t>(i) * 0xB0ULL;
            const uintptr_t backPtr = *reinterpret_cast<const uintptr_t*>(entry + 0xA8ULL);
            if (backPtr != indirMgrAddr) {
                continue;
            }
            for (uint32_t m = 0u; m < clampedMips; ++m) {
                const uint32_t dim   = 64u >> m;
                const uintptr_t mPtr = *reinterpret_cast<const uintptr_t*>(entry + 0x10ULL + static_cast<uintptr_t>(m) * 0x10ULL);
                const uint32_t pitch = *reinterpret_cast<const uint32_t*>(entry + 0x18ULL + static_cast<uintptr_t>(m) * 0x10ULL);
                if (ru::seh::IsPlausibleUserPtr(mPtr) && pitch == dim * 4u) {
                    std::memset(reinterpret_cast<void*>(mPtr), 0, static_cast<size_t>(dim) * static_cast<size_t>(pitch));
                }
            }
            *reinterpret_cast<float*>(entry + 0x64ULL) = kIndirOriginSentinel;
            *reinterpret_cast<float*>(entry + 0x68ULL) = kIndirOriginSentinel;
            ++sanitized;
        }
        return sanitized;
    } __except (ru::seh::RecordFaultFilter(g_vtIndirInitFault, GetExceptionCode())) {
        return 0u;
    }
}

void OnTerrainIndirInitComplete(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    const uint32_t count = SanitizeTerrainIndirCascadesSeh(ctx.rsi);
    if (count > 0u) {
        log::Info("TerrainVtFix: initialized %u TerrainIndirectionTexture cascades (zeroed CPU mip buffers + finite origin sentinels).",
                  count);
    }
}

bool HealIndirOriginIfNonFiniteSeh(uintptr_t originAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(originAddr)) {
        return false;
    }
    __try {
        auto* origin = reinterpret_cast<float*>(originAddr);
        if (!std::isfinite(origin[0]) || !std::isfinite(origin[1])) {
            origin[0] = kIndirOriginSentinel;
            origin[1] = kIndirOriginSentinel;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_vtIndirOriginFault, GetExceptionCode())) {
        return false;
    }
}

void OnTerrainIndirJobCompareOrigin(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    if (ctx.r13 < 0x30ULL) {
        return;
    }
    if (HealIndirOriginIfNonFiniteSeh(ctx.r13 - 0x30ULL)) {
        const uint32_t n = g_indirNanHealCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 8u) {
            log::Warn("TerrainVtFix: healed non-finite TerrainIndirectionTexture cascade origin before ucomiss (#%u).", n);
        }
    }
}

void OnVisualTerrainVelEmaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    const float dt = ctx.xmm7.f32[0];
    if (!std::isfinite(dt) || dt <= 0.0f || std::fabs(dt - (1.0f / 30.0f)) <= 1e-4f) {
        return;
    }
    const float keep = std::pow(0.6f, (std::clamp)(dt * 30.0f, 0.0f, 4.0f));
    const float gain = 1.0f - keep;
    ctx.xmm2.f32[0] = keep;
    ctx.xmm1.f32[0] = gain;
    if (ctx.rbp >= 0x60ULL) {
        (void)ru::seh::WriteFieldSafeNoProtect<float>(ctx.rbp - 0x30ULL, keep);
        (void)ru::seh::WriteFieldSafeNoProtect<float>(ctx.rbp - 0x60ULL, gain);
    }
}

void OnVisualTerrainExtrapDivMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    // At 0x140628965 (`movss [rsp+0x60], xmm0`), rax = VisualTerrainSettings*, xmm7 = dt,
    // xmm3 = velMag, and xmm0 = min(velMag, distMax / dt). Leave <= 30 FPS bit-exact vanilla;
    // above 30 FPS cap extrapolation velocity at distMax / (1/30f) = distMax * 30.0f.
    const float dt = ctx.xmm7.f32[0];
    if (!std::isfinite(dt) || dt >= (1.0f / 30.0f)) {
        return;
    }
    float distMax = 0.0f;
    if (!ru::seh::IsPlausibleUserPtr(ctx.rax) ||
        !ru::seh::SafeReadF32(ctx.rax + 0x20ULL, distMax) ||
        !std::isfinite(distMax) || distMax < 0.0f) {
        return;
    }
    const float maxVel = distMax * 30.0f;
    const float vel    = ctx.xmm3.f32[0];
    if (std::isfinite(vel)) {
        ctx.xmm0.f32[0] = (vel < maxVel) ? vel : maxVel;
    }
}

void OnHbaoTemporalMaxFramesMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    const uint32_t baseFrames = static_cast<uint32_t>(ctx.rax);
    if (baseFrames == 0u || baseFrames >= 64u || g_hbaoInvQpcFreq <= 0.0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const int64_t prev = g_hbaoLastQpc.exchange(now.QuadPart, std::memory_order_relaxed);
    uint32_t emaBits = g_hbaoEmaDtBits.load(std::memory_order_relaxed);
    float emaDt = 1.0f / 30.0f;
    std::memcpy(&emaDt, &emaBits, sizeof(emaDt));
    if (!std::isfinite(emaDt) || emaDt <= 0.0f) {
        emaDt = 1.0f / 30.0f;
    }

    if (prev > 0 && now.QuadPart > prev) {
        const float dt = static_cast<float>(static_cast<double>(now.QuadPart - prev) * g_hbaoInvQpcFreq);
        // Ignore sub-millisecond secondary views and long pause/load stalls.
        if (dt >= 0.001f && dt <= 0.25f) {
            emaDt = emaDt * 0.9f + dt * 0.1f;
            uint32_t nextBits = 0u;
            std::memcpy(&nextBits, &emaDt, sizeof(nextBits));
            g_hbaoEmaDtBits.store(nextBits, std::memory_order_relaxed);
        }
    }

    if (emaDt < (1.0f / 30.0f) - 0.001f) {
        const float ratio = (std::clamp)((1.0f / 30.0f) / emaDt, 1.0f, 8.0f);
        const uint32_t scaled = static_cast<uint32_t>(std::lround(static_cast<float>(baseFrames) * ratio));
        ctx.rax = static_cast<uintptr_t>((std::clamp)(scaled, baseFrames, 64u));
    }
}

void OnTerrainCommitEntryMid(SafetyHookContext&) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    g_terrainCommitCount.store(0u, std::memory_order_relaxed);
    g_terrainCommitExceeded.store(false, std::memory_order_relaxed);
    const int64_t budgetTicks = g_terrainCommitBudgetTicks.load(std::memory_order_relaxed);
    if (!ru::state::IsLoadingBurstWindowActive() && budgetTicks > 0) {
        LARGE_INTEGER now{};
        if (QueryPerformanceCounter(&now)) {
            g_terrainCommitDeadlineQpc.store(now.QuadPart + budgetTicks, std::memory_order_relaxed);
            return;
        }
    }
    g_terrainCommitDeadlineQpc.store(0, std::memory_order_relaxed);
}

void OnTerrainCommitGateMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    if (ru::state::IsLoadingBurstWindowActive()) {
        return;
    }
    if (g_terrainCommitExceeded.load(std::memory_order_relaxed)) {
        ctx.rip = kAddrTerrainCommitDeferTarget;
        return;
    }
    const uint32_t count = g_terrainCommitCount.load(std::memory_order_relaxed);
    if (count >= 1u) {
        const int64_t deadline = g_terrainCommitDeadlineQpc.load(std::memory_order_relaxed);
        if (deadline > 0) {
            LARGE_INTEGER now{};
            if (QueryPerformanceCounter(&now) && now.QuadPart >= deadline) {
                g_terrainCommitExceeded.store(true, std::memory_order_relaxed);
                ctx.rip = kAddrTerrainCommitDeferTarget;
                return;
            }
        }
    }
    g_terrainCommitCount.store(count + 1u, std::memory_order_relaxed);
}

} // namespace

void InstallTerrainVtFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kExpectedRetire1Bytes[6] = {
        0x2B, 0xB3, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedRetire2Bytes[7] = {
        0x44, 0x2B, 0xAF, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedStreamingRetireBytes[12] = {
        0x44, 0x2B, 0xBB, 0xC8, 0x00, 0x00, 0x00,
        0x39, 0x7B, 0x6C,
        0x76, 0x5D,
    };
    static constexpr uint8_t kExpectedApplyCopyBytes[8] = {
        0x48, 0x8B, 0x56, 0x18, 0x48, 0x8B, 0x4E, 0x10,
    };
    static constexpr uint8_t kExpectedIndirInitEpilogueBytes[8] = {
        0x4C, 0x8D, 0x9C, 0x24, 0xE0, 0x00, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedIndirOriginCmpBytes[8] = {
        0x41, 0x0F, 0x2E, 0x65, 0xD0, 0x8B, 0x47, 0x10,
    };
    static constexpr uint8_t kExpectedVtVelEmaBytes[6] = {
        0x0F, 0x28, 0xDC,                               // movaps xmm3, xmm4
        0x0F, 0x5C, 0xDD,                               // subps xmm3, xmm5
    };
    static constexpr uint8_t kExpectedVtExtrapDivBytes[6] = {
        0xF3, 0x0F, 0x11, 0x44, 0x24, 0x60,             // movss dword ptr [rsp + 0x60], xmm0
    };
    static constexpr uint8_t kExpectedHbaoTempFramesBytes[8] = {
        0xF3, 0x0F, 0x11, 0x45, 0x84,                   // movss dword ptr [rbp - 0x7c], xmm0
        0x89, 0x45, 0x88,                               // mov dword ptr [rbp - 0x78], eax
    };

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_hbaoInvQpcFreq = 1.0 / static_cast<double>(freq.QuadPart);
        // 0.5 ms per-tree terrain tile commit budget during live driving (>= 1 tile guaranteed).
        g_terrainCommitBudgetTicks.store(freq.QuadPart / 2000LL, std::memory_order_release);
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeTerrainCalls, 200);

    const bool okRetire1 =
        ru::hooks::VerifyFunctionPdata(kAddrRetire1FuncStart, kAddrRetire1FuncEnd, "TerrainVtFix::Retire1", true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrTerrainVtRetire1Insn, kExpectedRetire1Bytes, sizeof(kExpectedRetire1Bytes), "TerrainVtFix::Retire1") &&
        tx.AddMid(g_terrainVtRetire1Hook, kAddrTerrainVtRetire1Hook, &OnTerrainVtRetire1, "TerrainVtFix::Retire1");

    const bool okRetire2 = okRetire1 &&
        ru::hooks::VerifyFunctionPdata(kAddrRetire2FuncStart, kAddrRetire2FuncEnd, "TerrainVtFix::Retire2", true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrTerrainVtRetire2Insn, kExpectedRetire2Bytes, sizeof(kExpectedRetire2Bytes), "TerrainVtFix::Retire2") &&
        tx.AddMid(g_terrainVtRetire2Hook, kAddrTerrainVtRetire2Hook, &OnTerrainVtRetire2, "TerrainVtFix::Retire2");

    const bool okStreamRetire = okRetire2 &&
        ru::hooks::VerifyFunctionPdata(
            kAddrStreamingRetireChunkStart, kAddrStreamingRetireChunkEnd, "TerrainStreamingTree::update", true) &&
        tx.AddMidVerified(
            g_terrainStreamingRetireHook,
            kAddrStreamingRetireHook,
            kExpectedStreamingRetireBytes,
            sizeof(kExpectedStreamingRetireBytes),
            &OnTerrainStreamingRetire,
            "TerrainStreamingTree::update");

    const bool okApply = okStreamRetire &&
        ru::hooks::VerifyFunctionPdata(kAddrApplySettingsStart, kAddrApplySettingsEnd, "VisualTerrain::applySettings", true) &&
        tx.AddMidVerified(
            g_visualTerrainApplyHook,
            kAddrVisualTerrainApplyCopy,
            kExpectedApplyCopyBytes,
            sizeof(kExpectedApplyCopyBytes),
            &OnVisualTerrainApplySettings,
            "VisualTerrain::applySettings");

    const bool okIndirInit = okApply &&
        ru::hooks::VerifyFunctionPdata(kAddrIndirInitStart, kAddrIndirInitEnd, "TerrainIndirectionTexture::init", true) &&
        tx.AddMidVerified(
            g_terrainIndirInitHook,
            kAddrIndirInitEpilogue,
            kExpectedIndirInitEpilogueBytes,
            sizeof(kExpectedIndirInitEpilogueBytes),
            &OnTerrainIndirInitComplete,
            "TerrainIndirectionTexture::init");

    const bool okIndirCmp = okIndirInit &&
        ru::hooks::VerifyFunctionPdata(kAddrIndirJobChunkStart, kAddrIndirJobChunkEnd, "TerrainVtIndir::updateJob", true) &&
        tx.AddMidVerified(
            g_terrainIndirOriginCmpHook,
            kAddrIndirJobOriginCmp,
            kExpectedIndirOriginCmpBytes,
            sizeof(kExpectedIndirOriginCmpBytes),
            &OnTerrainIndirJobCompareOrigin,
            "TerrainVtIndir::updateJob");

    if (okIndirCmp) {
        tx.Commit();
    } else {
        tx.Rollback();
        log::Warn("TerrainVtFix: verification or mid-hook install failed; rolled back all terrain hooks.");
    }

    // Install independent high-FPS render pacing fixes (VisualTerrain velocity EMA/extrapolation & HBAO temporal window).
    bool okVtVel = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVisualTerrainVelEmaSite, kAddrVisualTerrainUpdStart, kAddrVisualTerrainUpdEnd, "VisualTerrain::update(velEma)", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrVisualTerrainExtrapSite, kAddrVisualTerrainUpdStart, kAddrVisualTerrainUpdEnd, "VisualTerrain::update(extrapDiv)", true)) {
        ru::hooks::HookTransaction txVel;
        txVel.SetDrainCounter(&g_activeTerrainCalls, 200);
        if (txVel.AddMidVerified(
                g_visualTerrainVelEmaHook,
                kAddrVisualTerrainVelEmaSite,
                kExpectedVtVelEmaBytes,
                sizeof(kExpectedVtVelEmaBytes),
                &OnVisualTerrainVelEmaMid,
                "VisualTerrain::update(velEma)") &&
            txVel.AddMidVerified(
                g_visualTerrainExtrapHook,
                kAddrVisualTerrainExtrapSite,
                kExpectedVtExtrapDivBytes,
                sizeof(kExpectedVtExtrapDivBytes),
                &OnVisualTerrainExtrapDivMid,
                "VisualTerrain::update(extrapDiv)")) {
            txVel.Commit();
            okVtVel = true;
        } else {
            txVel.Rollback();
        }
    }

    bool okHbaoTemp = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrHbaoTempMaxFramesSite, kAddrHbaoTempCompStart, kAddrHbaoTempCompEnd, "HbaoSystem::drawHbaoTemporalComposite", true)) {
        ru::hooks::HookTransaction txHbao;
        txHbao.SetDrainCounter(&g_activeTerrainCalls, 200);
        if (txHbao.AddMidVerified(
                g_hbaoTempMaxFramesHook,
                kAddrHbaoTempMaxFramesSite,
                kExpectedHbaoTempFramesBytes,
                sizeof(kExpectedHbaoTempFramesBytes),
                &OnHbaoTemporalMaxFramesMid,
                "HbaoSystem::drawHbaoTemporalComposite")) {
            txHbao.Commit();
            okHbaoTemp = true;
        }
    }

    bool okTerrainCommit = false;
    static constexpr uint8_t kExpectedTerrainCommitEntryBytes[10] = {
        0x4D, 0x69, 0xF6, 0xF0, 0x00, 0x00, 0x00,       // imul r14, r14, 0xF0
        0x4C, 0x03, 0xF6,                               // add r14, rsi
    };
    static constexpr uint8_t kExpectedTerrainCommitGateBytes[11] = {
        0x48, 0x8B, 0xD6,                               // mov rdx, rsi
        0x48, 0x8B, 0xCB,                               // mov rcx, rbx
        0xE8, 0x4D, 0x83, 0xFF, 0xFF,                   // call 0x140615A40
    };
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrTerrainCommitEntryMid, kAddrStreamingRetireChunkStart, kAddrStreamingRetireChunkEnd, "TerrainStreamingTree::updateInternal(entry)", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrTerrainCommitGateMid, kAddrStreamingRetireChunkStart, kAddrStreamingRetireChunkEnd, "TerrainStreamingTree::updateInternal(commitGate)", true)) {
        ru::hooks::HookTransaction txCommit;
        txCommit.SetDrainCounter(&g_activeTerrainCalls, 200);
        if (txCommit.AddMidVerified(
                g_terrainCommitEntryHook,
                kAddrTerrainCommitEntryMid,
                kExpectedTerrainCommitEntryBytes,
                sizeof(kExpectedTerrainCommitEntryBytes),
                &OnTerrainCommitEntryMid,
                "TerrainStreamingTree::updateInternal(entry)") &&
            txCommit.AddMidVerified(
                g_terrainCommitGateHook,
                kAddrTerrainCommitGateMid,
                kExpectedTerrainCommitGateBytes,
                sizeof(kExpectedTerrainCommitGateBytes),
                &OnTerrainCommitGateMid,
                "TerrainStreamingTree::updateInternal(commitGate)")) {
            txCommit.Commit();
            okTerrainCommit = true;
        } else {
            txCommit.Rollback();
        }
    }

    log::Info(
        "TerrainVtFix: hooks armed (Retire1=%d @ 0x%llX, Retire2=%d @ 0x%llX, StreamRetire=%d @ 0x%llX, ApplySettings=%d @ 0x%llX, IndirInit=%d @ 0x%llX, IndirNanGuard=%d @ 0x%llX, VelEma/Extrap=%d, HbaoTemporal=%d, CommitPacing=%d, initialWaitFrames=%u).",
        static_cast<bool>(*g_terrainVtRetire1Hook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire1Hook),
        static_cast<bool>(*g_terrainVtRetire2Hook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire2Hook),
        static_cast<bool>(*g_terrainStreamingRetireHook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrStreamingRetireHook),
        static_cast<bool>(*g_visualTerrainApplyHook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrVisualTerrainApplyCopy),
        static_cast<bool>(*g_terrainIndirInitHook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrIndirInitEpilogue),
        static_cast<bool>(*g_terrainIndirOriginCmpHook) ? 1 : 0,
        static_cast<unsigned long long>(kAddrIndirJobOriginCmp),
        okVtVel ? 1 : 0,
        okHbaoTemp ? 1 : 0,
        okTerrainCommit ? 1 : 0,
        ru::frostbite::GetTerrainVtSlotWaitFrames());
}

} // namespace ru::frostbite
