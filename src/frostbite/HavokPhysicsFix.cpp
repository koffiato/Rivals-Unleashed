// SPDX-License-Identifier: MIT
#include "frostbite/HavokPhysicsFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::frostbite {
namespace {

// ============================================================================
// 1. Havok hkMotionUtil Runaway / NaN Velocity Reset Bug (4 live sites)
//    When m_linearVelocity (+0xE0) or m_angularVelocity (+0xF0) fails Havok's
//    finite / < 1e6 check (cmp al, 7; je skip), Havok loads 0x14167E2C0 =
//    (1.0f, 0.0f, 0.0f, 0.0f) and stores it into BOTH linear and angular
//    velocity, injecting permanent +1.0 m/s X-drift and +1.0 rad/s X-spin
//    instead of zeroing the corrupted body's velocities.
//    Replacing each 7-byte RIP-relative movaps with `xorps reg, reg; nop4`
//    zeroes the register in-place with zero runtime overhead.
// ============================================================================

struct HavokCodePatch {
    const char* name;
    uintptr_t   pdataBegin;
    uintptr_t   pdataEnd;
    uintptr_t   address;
    uint8_t     expected[7];
    uint8_t     patched[7];
};

constexpr HavokCodePatch kMotionVelZeroPatches[4] = {
    {
        "hkMotionUtil::stepMotions",
        0x140E20C98ULL,
        0x140E21191ULL,
        0x140E20D63ULL,
        {0x0F, 0x28, 0x05, 0x56, 0xD5, 0x85, 0x00}, // movaps xmm0, [0x14167E2C0]
        {0x0F, 0x57, 0xC0, 0x0F, 0x1F, 0x40, 0x00}, // xorps xmm0, xmm0; nop dword ptr [rax]
    },
    {
        "hkMotionUtil::integrateMotions(path1)",
        0x140E211F3ULL,
        0x140E2211CULL,
        0x140E21394ULL,
        {0x0F, 0x28, 0x05, 0x25, 0xCF, 0x85, 0x00}, // movaps xmm0, [0x14167E2C0]
        {0x0F, 0x57, 0xC0, 0x0F, 0x1F, 0x40, 0x00}, // xorps xmm0, xmm0; nop dword ptr [rax]
    },
    {
        "hkMotionUtil::integrateMotions(path2)",
        0x140E211F3ULL,
        0x140E2211CULL,
        0x140E21569ULL,
        {0x0F, 0x28, 0x05, 0x50, 0xCD, 0x85, 0x00}, // movaps xmm0, [0x14167E2C0]
        {0x0F, 0x57, 0xC0, 0x0F, 0x1F, 0x40, 0x00}, // xorps xmm0, xmm0; nop dword ptr [rax]
    },
    {
        "hkMotionUtil::stepMotion",
        0x140E2293AULL,
        0x140E2332FULL,
        0x140E22AF1ULL,
        {0x0F, 0x28, 0x35, 0xC8, 0xB7, 0x85, 0x00}, // movaps xmm6, [0x14167E2C0]
        {0x0F, 0x57, 0xF6, 0x0F, 0x1F, 0x40, 0x00}, // xorps xmm6, xmm6; nop dword ptr [rax]
    },
};

// ============================================================================
// 2. hkpWorldCinfo::ctor Fixed 250-Slot TOI Event Queue (0x140DF8033)
//    Frostbite's Havok world setup (0x14055C530) leaves m_sizeOfToiEventQueue
//    (+0x6C) at Havok's default 250 (0xFA). hkpContinuousSimulation::ctor
//    (0x140E031C0) reserves hkArray<hkpToiEvent> dynamically to world+0x424,
//    and addToiEvent (0x140E04690) silently discards CCD events once full.
//    Raising the default from 250 to 1024 prevents CCD tunneling during
//    multi-vehicle pileups and breakable cascades (+108 KB per physics world).
// ============================================================================

constexpr HavokCodePatch kToiQueueSizePatch = {
    "hkpWorldCinfo::m_sizeOfToiEventQueue",
    0x140DF7FA0ULL,
    0x140DF8194ULL,
    0x140DF8033ULL,
    {0xC7, 0x43, 0x6C, 0xFA, 0x00, 0x00, 0x00}, // mov dword ptr [rbx + 0x6c], 250
    {0xC7, 0x43, 0x6C, 0x00, 0x04, 0x00, 0x00}, // mov dword ptr [rbx + 0x6c], 1024
};

// ============================================================================
// 3. hkClassMember::getSubtypeFromName Missing NULL Check on strchr(']')
//    (.pdata chunk 0x140D3EE13..0x140D3EE99, site 0x140D3EE35)
//    After finding '[' in rdi, 0x140D3EE30 calls strchr(name, ']') and
//    immediately computes (eax - edi - 1) without checking rax != NULL or
//    rax > rdi, passing a wrapped negative length to hkStringBuf::set.
// ============================================================================

constexpr uintptr_t kAddrGetSubtypeBodyBegin = 0x140D3EE13ULL;
constexpr uintptr_t kAddrGetSubtypeBodyEnd   = 0x140D3EE99ULL;
constexpr uintptr_t kAddrGetSubtypeSite      = 0x140D3EE35ULL;
constexpr uintptr_t kAddrGetSubtypeBailRet   = 0x140D3EE99ULL;

constexpr uint8_t kSigGetSubtypeSite[15] = {
    0x48, 0x8D, 0x57, 0x01,             // lea rdx, [rdi + 1]
    0x48, 0x8D, 0x4C, 0x24, 0x20,       // lea rcx, [rsp + 0x20]
    0x2B, 0xC7,                         // sub eax, edi
    0x44, 0x8D, 0x40, 0xFF,             // lea r8d, [rax - 1]
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_getSubtypeHook{};
std::atomic<uint32_t>         g_activeHavokCalls{0u};
std::atomic<bool>             g_velZeroApplied[4]{};
std::atomic<bool>             g_toiSizeApplied{false};

void OnGetSubtypeCloseBracketMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHavokCalls);
    if (ctx.rax == 0ULL || ctx.rax <= ctx.rdi) {
        ctx.rax = 0ULL; // SUBTYPE_NONE
        ctx.rip = kAddrGetSubtypeBailRet;
    }
}

bool ApplyVerifiedCodePatch(const HavokCodePatch& patch) {
    if (!hooks::VerifyFunctionPdataContaining(patch.address, patch.pdataBegin, patch.pdataEnd, patch.name, true)) {
        return false;
    }
    return mem::PatchBytesVerified(
        patch.address,
        patch.expected,
        patch.patched,
        sizeof(patch.expected),
        patch.name);
}

void RevertVerifiedCodePatch(const HavokCodePatch& patch) {
    (void)mem::PatchBytesVerified(
        patch.address,
        patch.patched,
        patch.expected,
        sizeof(patch.expected),
        patch.name);
}

} // namespace

void InstallHavokPhysicsFixes() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    uint32_t velCount = 0u;
    for (size_t i = 0u; i < 4u; ++i) {
        if (ApplyVerifiedCodePatch(kMotionVelZeroPatches[i])) {
            g_velZeroApplied[i].store(true, std::memory_order_release);
            ++velCount;
        }
    }
    if (velCount > 0u) {
        log::Info("HavokPhysicsFix: patched %u/4 hkMotionUtil runaway-velocity guards to zero instead of (1,0,0,0).", velCount);
    }

    if (ApplyVerifiedCodePatch(kToiQueueSizePatch)) {
        g_toiSizeApplied.store(true, std::memory_order_release);
        log::Info("HavokPhysicsFix: raised hkpWorldCinfo::m_sizeOfToiEventQueue from 250 to 1024.");
    }

    if (hooks::VerifyFunctionPdataContaining(
            kAddrGetSubtypeSite,
            kAddrGetSubtypeBodyBegin,
            kAddrGetSubtypeBodyEnd,
            "hkClassMember::getSubtypeFromName",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHavokCalls, 200);
        if (tx.AddMidVerified(
                g_getSubtypeHook,
                kAddrGetSubtypeSite,
                kSigGetSubtypeSite,
                sizeof(kSigGetSubtypeSite),
                &OnGetSubtypeCloseBracketMid,
                "hkClassMember::getSubtypeFromName")) {
            tx.Commit();
            log::Info("HavokPhysicsFix: installed hkClassMember::getSubtypeFromName NULL closing-bracket guard.");
        }
    }
}

void ShutdownHavokPhysicsFixes() {
    if (*g_getSubtypeHook) {
        (void)g_getSubtypeHook->disable();
    }
    if (hooks::DrainActiveCalls(g_activeHavokCalls, 250)) {
        if (*g_getSubtypeHook) {
            g_getSubtypeHook->reset();
        }
    } else {
        log::Warn("HavokPhysicsFix: shutdown drain timed out; retaining disabled trampoline.");
    }

    if (g_toiSizeApplied.exchange(false, std::memory_order_acq_rel)) {
        RevertVerifiedCodePatch(kToiQueueSizePatch);
    }
    for (size_t i = 0u; i < 4u; ++i) {
        if (g_velZeroApplied[i].exchange(false, std::memory_order_acq_rel)) {
            RevertVerifiedCodePatch(kMotionVelZeroPatches[i]);
        }
    }
}

} // namespace ru::frostbite
