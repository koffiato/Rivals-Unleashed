// SPDX-License-Identifier: MIT
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/JobSystemOpt.h"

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

// ============================================================================
// 4. HavokAsyncStepper Bus-Locking `lock xadd ..., eax` (eax==0) Spin Polls (CPU-10)
//    Replaces 6 read-modify-write MESI storms with read-only atomic TTAS loads
//    (`mov eax, [reg+off]; nop2`) preserving x86-64 TSO acquire semantics.
// ============================================================================

struct HavokVarPatch {
    const char* name;
    uintptr_t   pdataBegin;
    uintptr_t   pdataEnd;
    uintptr_t   address;
    size_t      size;
    uint8_t     expected[8];
    uint8_t     patched[8];
};

constexpr HavokVarPatch kHavokSpinTtasPatches[6] = {
    {
        "HavokAsyncStepper::step(wait1)",
        0x140530BC0ULL, 0x140530E94ULL, 0x140530DF5ULL, 8u,
        {0xF0, 0x0F, 0xC1, 0x87, 0xE4, 0x00, 0x00, 0x00}, // lock xadd [rdi+0xE4], eax
        {0x8B, 0x87, 0xE4, 0x00, 0x00, 0x00, 0x66, 0x90}, // mov eax, [rdi+0xE4]; nop2
    },
    {
        "HavokAsyncStepper::step(wait2)",
        0x140530BC0ULL, 0x140530E94ULL, 0x140530E45ULL, 8u,
        {0xF0, 0x0F, 0xC1, 0x87, 0xE4, 0x00, 0x00, 0x00}, // lock xadd [rdi+0xE4], eax
        {0x8B, 0x87, 0xE4, 0x00, 0x00, 0x00, 0x66, 0x90}, // mov eax, [rdi+0xE4]; nop2
    },
    {
        "HavokAsyncStepper::worker(poll1)",
        0x140532420ULL, 0x1405324A4ULL, 0x140532452ULL, 5u,
        {0xF0, 0x0F, 0xC1, 0x43, 0x10, 0x00, 0x00, 0x00}, // lock xadd [rbx+0x10], eax
        {0x8B, 0x43, 0x10, 0x66, 0x90, 0x00, 0x00, 0x00}, // mov eax, [rbx+0x10]; nop2
    },
    {
        "HavokAsyncStepper::worker(poll2)",
        0x140532420ULL, 0x1405324A4ULL, 0x14053245BULL, 5u,
        {0xF0, 0x0F, 0xC1, 0x43, 0x10, 0x00, 0x00, 0x00}, // lock xadd [rbx+0x10], eax
        {0x8B, 0x43, 0x10, 0x66, 0x90, 0x00, 0x00, 0x00}, // mov eax, [rbx+0x10]; nop2
    },
    {
        "HavokAsyncStepper::worker(poll3)",
        0x140532420ULL, 0x1405324A4ULL, 0x140532466ULL, 5u,
        {0xF0, 0x0F, 0xC1, 0x43, 0x08, 0x00, 0x00, 0x00}, // lock xadd [rbx+0x08], eax
        {0x8B, 0x43, 0x08, 0x66, 0x90, 0x00, 0x00, 0x00}, // mov eax, [rbx+0x08]; nop2
    },
    {
        "HavokAsyncStepper::worker(poll4)",
        0x140532420ULL, 0x1405324A4ULL, 0x140532471ULL, 5u,
        {0xF0, 0x0F, 0xC1, 0x43, 0x10, 0x00, 0x00, 0x00}, // lock xadd [rbx+0x10], eax
        {0x8B, 0x43, 0x10, 0x66, 0x90, 0x00, 0x00, 0x00}, // mov eax, [rbx+0x10]; nop2
    },
};

// ============================================================================
// 5. Multi-Threaded Client & Server Havok Worlds (CPU-05) + Contact-Listener Guards
//    HavokPhysicsWorld::ctor (.pdata 0x14051F580..0x14051F9A3) creates Client, Server,
//    and Effect worlds with SIMULATION_TYPE_MULTITHREADED (0x14055C5BD), but retail
//    PhysicsSettings leaves ClientWorldWorkerThreadCount (+0x30) and ServerWorldWorkerThreadCount
//    (+0x34) at 0. Frostbite's RaceVehicleContactListener (0x140576CB0) and
//    MassThresholdContactListener (0x14050EEC0) mutate listener state without internal locking,
//    so we serialize both callbacks with a recursive CRITICAL_SECTION atomically before
//    enabling 1-2 worker threads on Client and Server Havok worlds.
// ============================================================================

constexpr uintptr_t kAddrHavokWorldCtorBegin       = 0x14051F580ULL;
constexpr uintptr_t kAddrHavokWorldCtorEnd         = 0x14051F9A3ULL;
constexpr uintptr_t kAddrClientWorkersReadMid      = 0x14051F7F4ULL;
constexpr uintptr_t kAddrServerWorkersReadMid      = 0x14051F85BULL;

constexpr uintptr_t kAddrMassContactCbBegin        = 0x14050EEC0ULL;
constexpr uintptr_t kAddrMassContactCbEnd          = 0x14050EF1BULL;
constexpr uintptr_t kAddrVehicleContactCbBegin     = 0x140576CB0ULL;
constexpr uintptr_t kAddrVehicleContactCbEnd       = 0x140576CF9ULL;

constexpr uint8_t kSigClientWorkersRead[7] = {
    0x8B, 0x40, 0x30, // mov eax, [rax+0x30]
    0x8B, 0xCB,       // mov ecx, ebx
    0x3B, 0xC3,       // cmp eax, ebx
};
constexpr uint8_t kSigServerWorkersRead[8] = {
    0x8B, 0x40, 0x34, // mov eax, [rax+0x34]
    0x3B, 0xC3,       // cmp eax, ebx
    0x0F, 0x42, 0xD8, // cmovb ebx, eax
};
constexpr uint8_t kSigMassContactCb[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x48,
};
constexpr uint8_t kSigVehicleContactCb[16] = {
    0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x41, 0x54, 0x41,
    0x56, 0x49, 0x8D, 0xAB, 0xA8, 0xF5, 0xFF, 0xFF,
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookMid>    g_getSubtypeHook{};
ru::NoDestruct<SafetyHookMid>    g_clientWorkersHook{};
ru::NoDestruct<SafetyHookMid>    g_serverWorkersHook{};
ru::NoDestruct<SafetyHookInline> g_massContactCbHook{};
ru::NoDestruct<SafetyHookInline> g_vehicleContactCbHook{};
std::atomic<uint32_t>            g_activeHavokCalls{0u};
ru::hooks::StripedCallCounter    g_activeContactCalls{};
CRITICAL_SECTION                 g_contactListenerCs{};
std::atomic<bool>                g_contactCsInit{false};
std::atomic<bool>                g_velZeroApplied[4]{};
std::atomic<bool>                g_toiSizeApplied{false};
std::atomic<bool>                g_spinTtasApplied[6]{};

void OnGetSubtypeCloseBracketMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHavokCalls);
    if (ctx.rax == 0ULL || ctx.rax <= ctx.rdi) {
        ctx.rax = 0ULL; // SUBTYPE_NONE
        ctx.rip = kAddrGetSubtypeBailRet;
    }
}

uint32_t ComputeTargetHavokWorkers() noexcept {
    const uint32_t jobWorkers = GetConfiguredJobWorkerCount();
    if (jobWorkers >= 7u) {
        return 2u;
    }
    if (jobWorkers >= 5u) {
        return 1u;
    }
    return 0u;
}

void PatchPhysicsSettingsWorkersField(uintptr_t physicsSettingsAddr, uintptr_t fieldOffset, const char* worldLabel) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(physicsSettingsAddr)) {
        return;
    }
    uint32_t cur = 0u;
    if (!ru::seh::SafeReadU32(physicsSettingsAddr + fieldOffset, cur) || cur != 0u) {
        return;
    }
    const uint32_t target = ComputeTargetHavokWorkers();
    if (target == 0u) {
        return;
    }
    if (ru::seh::WriteFieldSafeNoProtect<uint32_t>(physicsSettingsAddr + fieldOffset, target)) {
        log::Info("HavokPhysicsFix: enabled %s Havok world workers 0 -> %u (jobWorkers=%u).",
                  worldLabel, target, GetConfiguredJobWorkerCount());
    }
}

void OnHavokClientWorkersMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHavokCalls);
    PatchPhysicsSettingsWorkersField(ctx.rax, 0x30ULL, "Client");
}

void OnHavokServerWorkersMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHavokCalls);
    PatchPhysicsSettingsWorkersField(ctx.rax, 0x34ULL, "Server");
}

void __fastcall Hooked_MassThresholdContactCb(void* self, const void* ev) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    if (!*g_massContactCbHook) {
        return;
    }
    EnterCriticalSection(&g_contactListenerCs);
    g_massContactCbHook->call<void>(self, ev);
    LeaveCriticalSection(&g_contactListenerCs);
}

void __fastcall Hooked_RaceVehicleContactCb(void* self, const void* ev) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    if (!*g_vehicleContactCbHook) {
        return;
    }
    EnterCriticalSection(&g_contactListenerCs);
    g_vehicleContactCbHook->call<void>(self, ev);
    LeaveCriticalSection(&g_contactListenerCs);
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

bool ApplyVerifiedVarPatch(const HavokVarPatch& patch) {
    if (!hooks::VerifyFunctionPdataContaining(patch.address, patch.pdataBegin, patch.pdataEnd, patch.name, true)) {
        return false;
    }
    return mem::PatchBytesVerified(
        patch.address,
        patch.expected,
        patch.patched,
        patch.size,
        patch.name);
}

void RevertVerifiedVarPatch(const HavokVarPatch& patch) {
    (void)mem::PatchBytesVerified(
        patch.address,
        patch.patched,
        patch.expected,
        patch.size,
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

    uint32_t ttasCount = 0u;
    for (size_t i = 0u; i < 6u; ++i) {
        if (ApplyVerifiedVarPatch(kHavokSpinTtasPatches[i])) {
            g_spinTtasApplied[i].store(true, std::memory_order_release);
            ++ttasCount;
        }
    }
    if (ttasCount > 0u) {
        log::Info("HavokPhysicsFix: patched %u/6 HavokAsyncStepper lock-xadd spin polls to TTAS loads.", ttasCount);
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

    // Enable multi-threaded Client/Server Havok worlds ONLY if both contact-listener
    // serialization guards verify and install atomically.
    const uint32_t targetWorkers = ComputeTargetHavokWorkers();
    if (targetWorkers > 0u &&
        hooks::VerifyFunctionPdataContaining(kAddrClientWorkersReadMid, kAddrHavokWorldCtorBegin, kAddrHavokWorldCtorEnd, "HavokPhysicsWorld::ctor(Client)", true) &&
        hooks::VerifyFunctionPdataContaining(kAddrServerWorkersReadMid, kAddrHavokWorldCtorBegin, kAddrHavokWorldCtorEnd, "HavokPhysicsWorld::ctor(Server)", true)) {
        if (!g_contactCsInit.exchange(true, std::memory_order_acq_rel)) {
            InitializeCriticalSectionAndSpinCount(&g_contactListenerCs, 4000u);
        }

        ru::hooks::HookTransaction mtTx;
        mtTx.SetDrainCounter(&g_activeContactCalls, 200);
        const bool mtOk =
            mtTx.AddInlineVerified(
                g_massContactCbHook,
                kAddrMassContactCbBegin,
                kAddrMassContactCbEnd,
                kSigMassContactCb,
                sizeof(kSigMassContactCb),
                reinterpret_cast<void*>(&Hooked_MassThresholdContactCb),
                "MassThresholdContactListener::contactPointCallback",
                true) &&
            mtTx.AddInlineVerified(
                g_vehicleContactCbHook,
                kAddrVehicleContactCbBegin,
                kAddrVehicleContactCbEnd,
                kSigVehicleContactCb,
                sizeof(kSigVehicleContactCb),
                reinterpret_cast<void*>(&Hooked_RaceVehicleContactCb),
                "RaceVehicleContactListener::contactPointCallback",
                true) &&
            mtTx.AddMidVerified(
                g_clientWorkersHook,
                kAddrClientWorkersReadMid,
                kSigClientWorkersRead,
                sizeof(kSigClientWorkersRead),
                &OnHavokClientWorkersMid,
                "HavokPhysicsWorld::ClientWorkers") &&
            mtTx.AddMidVerified(
                g_serverWorkersHook,
                kAddrServerWorkersReadMid,
                kSigServerWorkersRead,
                sizeof(kSigServerWorkersRead),
                &OnHavokServerWorkersMid,
                "HavokPhysicsWorld::ServerWorkers");

        if (mtOk) {
            mtTx.Commit();
            log::Info("HavokPhysicsFix: armed MT Client/Server Havok world workers (target=%u) with serialized contact listeners.",
                      targetWorkers);
        } else {
            mtTx.Rollback();
            log::Warn("HavokPhysicsFix: MT Havok worker verification failed; keeping single-threaded Client/Server worlds.");
        }
    }
}

void ShutdownHavokPhysicsFixes() {
    if (*g_serverWorkersHook) {
        (void)g_serverWorkersHook->disable();
    }
    if (*g_clientWorkersHook) {
        (void)g_clientWorkersHook->disable();
    }
    if (*g_vehicleContactCbHook) {
        (void)g_vehicleContactCbHook->disable();
    }
    if (*g_massContactCbHook) {
        (void)g_massContactCbHook->disable();
    }
    if (*g_getSubtypeHook) {
        (void)g_getSubtypeHook->disable();
    }
    const bool drainedMain = hooks::DrainActiveCalls(g_activeHavokCalls, 250);
    const bool drainedContacts = hooks::DrainActiveCalls(g_activeContactCalls, 250);
    if (drainedMain) {
        if (*g_serverWorkersHook) {
            g_serverWorkersHook->reset();
        }
        if (*g_clientWorkersHook) {
            g_clientWorkersHook->reset();
        }
        if (*g_getSubtypeHook) {
            g_getSubtypeHook->reset();
        }
    }
    if (drainedContacts) {
        if (*g_vehicleContactCbHook) {
            g_vehicleContactCbHook->reset();
        }
        if (*g_massContactCbHook) {
            g_massContactCbHook->reset();
        }
        if (g_contactCsInit.exchange(false, std::memory_order_acq_rel)) {
            DeleteCriticalSection(&g_contactListenerCs);
        }
    }
    if (!drainedMain || !drainedContacts) {
        log::Warn("HavokPhysicsFix: shutdown drain timed out; retaining disabled trampolines.");
    }

    for (size_t i = 0u; i < 6u; ++i) {
        if (g_spinTtasApplied[i].exchange(false, std::memory_order_acq_rel)) {
            RevertVerifiedVarPatch(kHavokSpinTtasPatches[i]);
        }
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
