// SPDX-License-Identifier: MIT
#include "frostbite/VegetationFix.h"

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
#include <cstdint>
#include <type_traits>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses (WLD-01)
constexpr uintptr_t kAddrComputeLodDissolveStart   = 0x14066D7E0ULL;
constexpr uintptr_t kAddrComputeLodDissolveEnd     = 0x14066D9C4ULL;
constexpr uintptr_t kGlobalMeshSettingsPtr         = 0x141CE6AB8ULL;
constexpr uintptr_t kGlobalSettingsManagerPtr      = 0x141CACD28ULL;
constexpr uintptr_t kAddrMeshSettingsTypeInfo      = 0x141F8D550ULL;
constexpr uintptr_t kAddrSettingsGetContainer      = 0x14016FAC0ULL;

constexpr uintptr_t kAddrVegClUpdateStart          = 0x140674A20ULL;
constexpr uintptr_t kAddrVegClUpdateEnd            = 0x1406751C2ULL;
constexpr uintptr_t kAddrVegClUpdateEntryJae       = 0x140674E04ULL;
constexpr uintptr_t kAddrVegClUpdateLoopCond       = 0x140674E10ULL;
constexpr uintptr_t kAddrVegClUpdateLoopBody       = 0x140674E1BULL;
constexpr uintptr_t kAddrVegClEffectBudgetSite     = 0x140674E2CULL;
constexpr uintptr_t kAddrVegClEffectSkip           = 0x140674E77ULL;
constexpr uintptr_t kAddrVegClSimBudgetSite        = 0x140674E88ULL;
constexpr uintptr_t kAddrVegClSimSkip              = 0x140674F0AULL;
constexpr uintptr_t kAddrVegClUpdateBackEdge       = 0x140674F18ULL;
constexpr uintptr_t kAddrVegClUpdateLoopExit       = 0x140674F1EULL;

constexpr uintptr_t kAddrBreakPartChunkStart       = 0x14066C1A8ULL;
constexpr uintptr_t kAddrBreakPartChunkEnd         = 0x14066C500ULL;
constexpr uintptr_t kAddrBreakPartFlagSite         = 0x14066C479ULL;

constexpr uint8_t kPrologComputeLodDissolve[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0x8B, 0x42, 0x20, 0x0F, 0xB6,
};

constexpr uint8_t kOrigVegEntryJae[6]  = { 0x0F, 0x83, 0x1C, 0x01, 0x00, 0x00 }; // jae 0x140674f26
constexpr uint8_t kPatchVegEntryNop[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

constexpr uint8_t kSigVegLoopCond[11] = {
    0x44, 0x3B, 0x64, 0x24, 0x78,             // cmp r12d, [rsp+0x78]
    0x0F, 0x83, 0x03, 0x01, 0x00, 0x00,       // jae 0x140674f1e
};

constexpr uint8_t kSigVegEffectBudget[7] = {
    0xF6, 0x44, 0x3B, 0x14, 0x02,             // test byte ptr [rbx+rdi+0x14], 2
    0x74, 0x44,                               // je 0x140674e77
};

constexpr uint8_t kSigVegSimBudget[8] = {
    0x42, 0xF6, 0x44, 0x37, 0x14, 0x01,       // test byte ptr [rdi+r14+0x14], 1
    0x74, 0x7A,                               // je 0x140674f0a
};

constexpr uint8_t kOrigVegBackEdge[6]  = { 0x0F, 0x82, 0xF2, 0xFE, 0xFF, 0xFF }; // jb 0x140674e10
constexpr uint8_t kPatchVegBackEdge[6] = { 0xE9, 0xF3, 0xFE, 0xFF, 0xFF, 0x90 }; // jmp 0x140674e10; nop

constexpr uint8_t kOrigBreakPartOr[3]    = { 0x80, 0xC9, 0x04 }; // or cl, 4
constexpr uint8_t kPatchBreakPartTest[3] = { 0xF6, 0xC1, 0x04 }; // test cl, 4

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_computeLodDissolveHook{};
ru::NoDestruct<SafetyHookMid>    g_vegClUpdateLoopHook{};
ru::NoDestruct<SafetyHookMid>    g_vegClEffectBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_vegClSimBudgetHook{};
std::atomic<uint32_t>            g_activeVegCalls{0};
std::atomic<bool>                g_vegInstalled{false};
std::atomic<bool>                g_vegClPatchesApplied{false};
std::atomic<bool>                g_breakPartPatchApplied{false};
ru::seh::FaultSite               g_vegFault{"VegetationFix::MemoryAccess"};

float ComputeLodDissolveFactorSeh(uintptr_t meshData, float distance) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(meshData)) {
            return 0.0f;
        }
        const uintptr_t lodTable = *reinterpret_cast<const uintptr_t*>(meshData + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(lodTable)) {
            return 0.0f;
        }
        const uint32_t lodCount = *reinterpret_cast<const uint16_t*>(lodTable + 0x6CULL);
        const uint32_t activeLod = *reinterpret_cast<const uint8_t*>(meshData + 0x34ULL);
        if (lodCount == activeLod || lodCount == 1u) {
            return 0.0f;
        }

        auto* meshSettingsSlot = reinterpret_cast<uintptr_t*>(kGlobalMeshSettingsPtr);
        uintptr_t meshSettings = *meshSettingsSlot;
        if (meshSettings == 0) {
            const uintptr_t settingsMgr = *reinterpret_cast<const uintptr_t*>(kGlobalSettingsManagerPtr);
            if (!ru::seh::IsPlausibleUserPtr(settingsMgr)) {
                return 0.0f;
            }
            using GetContainerFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
            meshSettings = reinterpret_cast<GetContainerFn>(kAddrSettingsGetContainer)(
                settingsMgr, kAddrMeshSettingsTypeInfo);
            *meshSettingsSlot = meshSettings;
            if (!ru::seh::IsPlausibleUserPtr(meshSettings)) {
                return 0.0f;
            }
        }

        const float distSq = distance * distance;
        const float scale =
            *reinterpret_cast<const float*>(meshSettings + 0x24ULL) *
            *reinterpret_cast<const float*>(meshData + 0x38ULL);

        // LOD distance thresholds live at meshData + 0x18C..0x1A0 (6 entries for LOD0..LOD5).
        float prevDistSq = 0.0f;
        for (uint32_t i = 0; i < 6u; ++i) {
            if (lodCount <= i) {
                break;
            }
            const float nextDistSq =
                scale * *reinterpret_cast<const float*>(meshData + 0x18CULL + static_cast<size_t>(i) * 4u);
            if (distSq <= nextDistSq) {
                if (i == 0u) {
                    return (nextDistSq > 1e-6f && std::isfinite(nextDistSq))
                        ? (distSq / nextDistSq)
                        : 1.0f;
                }
                const float denom = nextDistSq - prevDistSq;
                if (denom <= 1e-6f || !std::isfinite(denom)) {
                    return 1.0f;
                }
                return (distSq - prevDistSq) / denom;
            }
            prevDistSq = nextDistSq;
        }
        return 1.0f;
    } __except (ru::seh::RecordFaultFilter(g_vegFault, GetExceptionCode())) {
        return 1.0f;
    }
}

float __fastcall Hook_ComputeLodDissolveFactor(uintptr_t /*self*/, uintptr_t meshData, float distance) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVegCalls);
    return ComputeLodDissolveFactorSeh(meshData, distance);
}

void OnVegClUpdateLoopCondMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVegCalls);
    // WLD-01(2): continue deactivation loop while EITHER effect budget (r15d < r9d)
    // OR sim budget (r12d < simBudget) still has remaining items, bounded by esi < totalTrees.
    const uint32_t esi  = static_cast<uint32_t>(ctx.rsi);
    const uint32_t r15d = static_cast<uint32_t>(ctx.r15);
    const uint32_t r9d  = static_cast<uint32_t>(ctx.r9);
    const uint32_t r12d = static_cast<uint32_t>(ctx.r12);
    // SafetyHookMid pushes trampoline return address before push rsp, so origRsp == ctx.rsp + 8.
    const uintptr_t origRsp = ctx.rsp + sizeof(uintptr_t);
    uint32_t totalTrees = 0u;
    uint32_t simBudget  = 0u;
    if (ru::seh::SafeReadU32(origRsp + 0x70ULL, totalTrees) &&
        ru::seh::SafeReadU32(origRsp + 0x78ULL, simBudget) &&
        esi < totalTrees &&
        (r15d < r9d || r12d < simBudget)) {
        ctx.rip = kAddrVegClUpdateLoopBody;
    } else {
        ctx.rip = kAddrVegClUpdateLoopExit;
    }
}

void OnVegClEffectBudgetMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVegCalls);
    // Enforce effect deactivation budget independently when loop continues for sim deactivations.
    if (static_cast<uint32_t>(ctx.r15) >= static_cast<uint32_t>(ctx.r9)) {
        ctx.rip = kAddrVegClEffectSkip;
    }
}

void OnVegClSimBudgetMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVegCalls);
    // Enforce sim deactivation budget independently when loop continues for effect deactivations.
    const uintptr_t origRsp = ctx.rsp + sizeof(uintptr_t);
    uint32_t simBudget = 0u;
    if (ru::seh::SafeReadU32(origRsp + 0x78ULL, simBudget) &&
        static_cast<uint32_t>(ctx.r12) >= simBudget) {
        ctx.rip = kAddrVegClSimSkip;
    }
}

} // namespace

void InstallVegetationFixes() {
    if (g_vegInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    bool dissolveOk = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrComputeLodDissolveStart,
            kAddrComputeLodDissolveEnd,
            kPrologComputeLodDissolve,
            sizeof(kPrologComputeLodDissolve),
            "VegetationRenderer::computeLodDissolveFactor")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVegCalls, 200);
        if (tx.AddInlineVerified(
                g_computeLodDissolveHook,
                kAddrComputeLodDissolveStart,
                kAddrComputeLodDissolveEnd,
                kPrologComputeLodDissolve,
                sizeof(kPrologComputeLodDissolve),
                reinterpret_cast<void*>(&Hook_ComputeLodDissolveFactor),
                "VegetationRenderer::computeLodDissolveFactor (WLD-01)",
                true)) {
            tx.Commit();
            dissolveOk = true;
        } else {
            tx.Rollback();
        }
    }

    bool simLeakOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVegClUpdateLoopCond,
            kAddrVegClUpdateStart,
            kAddrVegClUpdateEnd,
            "VegetationSystem::clientUpdateJobWorker",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVegCalls, 200);
        if (tx.AddMidVerified(
                g_vegClUpdateLoopHook,
                kAddrVegClUpdateLoopCond,
                kSigVegLoopCond,
                sizeof(kSigVegLoopCond),
                &OnVegClUpdateLoopCondMid,
                "VegetationSystem::clientUpdateJobWorker deactivation loop (WLD-01)") &&
            tx.AddMidVerified(
                g_vegClEffectBudgetHook,
                kAddrVegClEffectBudgetSite,
                kSigVegEffectBudget,
                sizeof(kSigVegEffectBudget),
                &OnVegClEffectBudgetMid,
                "VegetationSystem::clientUpdateJobWorker effect budget (WLD-01)") &&
            tx.AddMidVerified(
                g_vegClSimBudgetHook,
                kAddrVegClSimBudgetSite,
                kSigVegSimBudget,
                sizeof(kSigVegSimBudget),
                &OnVegClSimBudgetMid,
                "VegetationSystem::clientUpdateJobWorker sim budget (WLD-01)")) {
            tx.Commit();
            if (ru::mem::PatchBytesVerified(
                    kAddrVegClUpdateEntryJae,
                    kOrigVegEntryJae,
                    kPatchVegEntryNop,
                    sizeof(kOrigVegEntryJae),
                    "vegClUpdate entry jae -> nop")) {
                if (ru::mem::PatchBytesVerified(
                        kAddrVegClUpdateBackEdge,
                        kOrigVegBackEdge,
                        kPatchVegBackEdge,
                        sizeof(kOrigVegBackEdge),
                        "vegClUpdate back-edge -> jmp")) {
                    g_vegClPatchesApplied.store(true, std::memory_order_release);
                    simLeakOk = true;
                } else {
                    (void)ru::mem::PatchBytesVerified(
                        kAddrVegClUpdateEntryJae,
                        kPatchVegEntryNop,
                        kOrigVegEntryJae,
                        sizeof(kOrigVegEntryJae),
                        "vegClUpdate entry nop -> restore jae");
                    (void)g_vegClSimBudgetHook->disable();
                    (void)g_vegClEffectBudgetHook->disable();
                    (void)g_vegClUpdateLoopHook->disable();
                    if (ru::hooks::DrainActiveCalls(g_activeVegCalls, 200)) {
                        g_vegClSimBudgetHook->reset();
                        g_vegClEffectBudgetHook->reset();
                        g_vegClUpdateLoopHook->reset();
                    }
                }
            } else {
                (void)g_vegClSimBudgetHook->disable();
                (void)g_vegClEffectBudgetHook->disable();
                (void)g_vegClUpdateLoopHook->disable();
                if (ru::hooks::DrainActiveCalls(g_activeVegCalls, 200)) {
                    g_vegClSimBudgetHook->reset();
                    g_vegClEffectBudgetHook->reset();
                    g_vegClUpdateLoopHook->reset();
                }
            }
        } else {
            tx.Rollback();
        }
    }

    bool breakPartOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrBreakPartFlagSite,
            kAddrBreakPartChunkStart,
            kAddrBreakPartChunkEnd,
            "VegetationTreeInstance::breakPartAndSpawnPhysics_chunk2",
            true)) {
        if (ru::mem::PatchBytesVerified(
                kAddrBreakPartFlagSite,
                kOrigBreakPartOr,
                kPatchBreakPartTest,
                sizeof(kOrigBreakPartOr),
                "breakPartAndSpawnPhysics or->test")) {
            g_breakPartPatchApplied.store(true, std::memory_order_release);
            breakPartOk = true;
        }
    }

    ru::log::Info(
        "VegetationFix (WLD-01): installed (dissolve=%d, simLeak=%d, breakPart=%d).",
        dissolveOk ? 1 : 0, simLeakOk ? 1 : 0, breakPartOk ? 1 : 0);
}

void ShutdownVegetationFixes() {
    if (g_breakPartPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytesVerified(
            kAddrBreakPartFlagSite,
            kPatchBreakPartTest,
            kOrigBreakPartOr,
            sizeof(kOrigBreakPartOr),
            "breakPartAndSpawnPhysics restore or");
    }

    if (g_vegClPatchesApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytesVerified(
            kAddrVegClUpdateEntryJae,
            kPatchVegEntryNop,
            kOrigVegEntryJae,
            sizeof(kOrigVegEntryJae),
            "vegClUpdate restore entry jae");
        (void)ru::mem::PatchBytesVerified(
            kAddrVegClUpdateBackEdge,
            kPatchVegBackEdge,
            kOrigVegBackEdge,
            sizeof(kOrigVegBackEdge),
            "vegClUpdate restore back-edge");
    }

    if (*g_vegClSimBudgetHook) {
        (void)g_vegClSimBudgetHook->disable();
    }
    if (*g_vegClEffectBudgetHook) {
        (void)g_vegClEffectBudgetHook->disable();
    }
    if (*g_vegClUpdateLoopHook) {
        (void)g_vegClUpdateLoopHook->disable();
    }
    if (*g_computeLodDissolveHook) {
        (void)g_computeLodDissolveHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeVegCalls, 200)) {
        g_vegClSimBudgetHook->reset();
        g_vegClEffectBudgetHook->reset();
        g_vegClUpdateLoopHook->reset();
        g_computeLodDissolveHook->reset();
    }
    g_vegInstalled.store(false, std::memory_order_release);
}

} // namespace ru::frostbite
