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
#include <cmath>
#include <cstdint>
#include <cstring>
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
// 3. HavokAsyncStepper Bus-Locking `lock xadd ..., eax` (eax==0) Spin Polls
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
// 4. Multi-Threaded Client & Server Havok Worlds + Contact-Listener Guards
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

// ============================================================================
// 5. Effect-World Dynamic Model & Debris Shard Swept Collision
//    SimplePhysicsEntity::addToWorld (0x1405416D0..0x140541C60) puts both
//    colliding ClientDynamicModelEntity props (flags & 0x200000) and
//    DebrisCluster shards (flags & 0x10000, including InEffectWorldOnly
//    0x10000000 on layer 7) with motion == DYNAMIC (3) into quality slot 3
//    (HK_COLLIDABLE_QUALITY_DEBRIS_SIMPLE_TOI).
//    In stock Havok's 10x10 m_collisionQualityTable (dispatcher + 0x27D0),
//    quality 3 vs 0 (FIXED) uses DEBRIS_SIMPLE_TOI (2), while quality 3 vs
//    1 (KEYFRAMED) and 9 (KEYFRAMED_REPORTING) maps to DISCRETE (1), which
//    disables swept TOI against keyframed vehicle hulls.
//    Promoting all bodies or flipping (1,3)/(3,1)/(3,9)/(9,3) to MOVING (3)
//    causes DebrisCluster shard bursts to enter full recursive simulateToi
//    inside advanceToiEvents on the Main thread.
//    Instead, split the two classes on the Client EffectWorld at
//    HavokSecondaryWorld::ctor (0x14051F0CC) and SimplePhysicsEntity::addToWorld
//    (0x140541B11):
//    a) Keep DebrisCluster shards (flags & 0x10000) in slot 3 and patch
//       (1,3)/(3,1)/(3,9)/(9,3) from 1 (DISCRETE) to 2 (DEBRIS_SIMPLE_TOI,
//       m_useSimpleHandling = 1), keeping (0,3)/(3,0) at 2. Shards retain
//       swept detection and confirmToi deflection via non-recursive
//       handleSingleToiEvent (0x140E05630, which checks [body + 0x4A] == 3).
//    b) Promote whole colliding ClientDynamicModelEntity props
//       ((flags & 0x200000) && !(flags & 0x10000)) from slot 3 to unused
//       slot 8 (HK_COLLIDABLE_QUALITY_CHARACTER, unused across NFS14.exe).
//       Keep (1,8)/(8,1)/(9,8)/(8,9) at 3 (MOVING, full swept simulateToi
//       against keyframed vehicles), patch (0,8)/(8,0) from 6 (CHARACTER)
//       to 3 (MOVING), and patch (4,8)/(8,4)/(5,8)/(8,5)/(8,8) from 3 to 1
//       (DISCRETE) to match stock prop-vs-dynamic/prop-vs-prop pairs (leaving
//       (6,8)/(8,6)=3 and (2,8)/(3,8)/(7,8)=1 unchanged).
//    In addition, collision-response fixes are applied at 0x140541B11:
//    c) Zero vehicle secondaryBody (+0x38) friction (+0xCC) and restitution (+0xD0)
//       to match primaryBody (RaceVehicle::ctor and RemoteRaceVehicle::ctor zero
//       primaryBody only, leaving Effect-world shadow hulls bouncy and grippy).
//    d) Strictly on the Client Effect World (r15 != primaryHkpWorld), raise
//       colliding prop/shard m_maxAngularVelocity (+0x21B, hkUFloat8 LUT) from
//       0x44 (4.025 rad/s) to 0x6A (50.266 rad/s, matching RaceVehicle) so tall
//       signs and poles can tumble clear of the hood instead of eating stacked
//       TOI impulses, and apply light aerodynamic damping floors at +0x214
//       (m_linearDamping >= 0.5 /s) and +0x216 (m_angularDamping >= 1.5 /s).
// ============================================================================

constexpr uintptr_t kAddrEffectWorldCtorBegin        = 0x14051F000ULL;
constexpr uintptr_t kAddrEffectWorldCtorEnd          = 0x14051F157ULL;
constexpr uintptr_t kAddrEffectWorldDispatcherInitMid = 0x14051F0CCULL;

constexpr uint8_t kSigEffectWorldDispatcherInit[15] = {
    0x48, 0x8B, 0x07,                         // mov rax, qword ptr [rdi]
    0x48, 0x8B, 0x88, 0xC8, 0x00, 0x00, 0x00, // mov rcx, qword ptr [rax + 0xC8]
    0xE8, 0x05, 0xDC, 0x03, 0x00,             // call 0x14055CCE0
};

constexpr uintptr_t kAddrSimplePhysicsAddToWorldBegin = 0x1405416D0ULL;
constexpr uintptr_t kAddrSimplePhysicsAddToWorldEnd   = 0x140541C60ULL;
constexpr uintptr_t kAddrSimplePhysicsQualityWriteMid = 0x140541B11ULL;

constexpr uint8_t kSigSimplePhysicsQualityWrite[14] = {
    0x41, 0x88, 0x4D, 0x4A, // mov byte ptr [r13 + 0x4a], cl
    0x48, 0x8B, 0x4F, 0x50, // mov rcx, qword ptr [rdi + 0x50]
    0x44, 0x8B, 0xCD,       // mov r9d, ebp
    0x4D, 0x8B, 0xC5,       // mov r8, r13
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookMid>    g_clientWorkersHook{};
ru::NoDestruct<SafetyHookMid>    g_serverWorkersHook{};
ru::NoDestruct<SafetyHookInline> g_massContactCbHook{};
ru::NoDestruct<SafetyHookInline> g_vehicleContactCbHook{};
ru::NoDestruct<SafetyHookMid>    g_effectWorldQualityTableMidHook{};
ru::NoDestruct<SafetyHookMid>    g_dynamicModelQualityMidHook{};
ru::hooks::StripedCallCounter    g_activeContactCalls{};
CRITICAL_SECTION                 g_contactListenerCs{};
std::atomic<bool>                g_contactCsInit{false};
std::atomic<bool>                g_dynamicModelSweptEnabled{false};
std::atomic<bool>                g_velZeroApplied[4]{};
std::atomic<bool>                g_toiSizeApplied{false};
std::atomic<bool>                g_spinTtasApplied[6]{};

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
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    PatchPhysicsSettingsWorkersField(ctx.rax, 0x30ULL, "Client");
}

void OnHavokServerWorkersMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    PatchPhysicsSettingsWorkersField(ctx.rax, 0x34ULL, "Server");
}

void OnEffectWorldQualityTableMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    uintptr_t effectWorld = 0ULL;
    uintptr_t dispatcher  = 0ULL;
    if (!ru::seh::IsPlausibleUserPtr(ctx.rdi) ||
        !ru::seh::SafeReadPtr(ctx.rdi, effectWorld) ||
        !ru::seh::IsPlausibleUserPtr(effectWorld) ||
        !ru::seh::SafeReadPtr(effectWorld + 0xC8ULL, dispatcher) ||
        !ru::seh::IsPlausibleUserPtr(dispatcher)) {
        return;
    }

    // hkpCollisionDispatcher::m_collisionQualityTable is a 10x10 row-major byte table
    // at dispatcher + 0x27D0. Verify all sentinels and pre-patch entries before writing.
    constexpr uint8_t kQualityDiscrete  = 1u;
    constexpr uint8_t kQualitySimpleToi = 2u;
    constexpr uint8_t kQualityMoving    = 3u;
    constexpr uint8_t kQualityCharacter = 6u;

    struct QualitySentinel {
        uintptr_t offset;
        uint8_t   expected;
    };
    struct QualityPatch {
        uintptr_t offset;
        uint8_t   expected;
        uint8_t   value;
    };

    constexpr QualitySentinel kSentinels[] = {
        {0x27D3ULL, kQualitySimpleToi}, // (0, 3) FIXED vs DEBRIS_SIMPLE_TOI
        {0x27EEULL, kQualitySimpleToi}, // (3, 0) DEBRIS_SIMPLE_TOI vs FIXED
        {0x27E2ULL, kQualityMoving},    // (1, 8) KEYFRAMED vs whole-prop slot 8
        {0x2821ULL, kQualityMoving},    // (8, 1) whole-prop slot 8 vs KEYFRAMED
        {0x2832ULL, kQualityMoving},    // (9, 8) KEYFRAMED_REPORTING vs slot 8
        {0x2829ULL, kQualityMoving},    // (8, 9) slot 8 vs KEYFRAMED_REPORTING
    };

    constexpr QualityPatch kPatches[] = {
        // Row/Col 3 (DebrisCluster shards): vehicle pairs 1 (DISCRETE) -> 2 (DEBRIS_SIMPLE_TOI).
        {0x27DDULL, kQualityDiscrete,  kQualitySimpleToi}, // (1, 3)
        {0x27EFULL, kQualityDiscrete,  kQualitySimpleToi}, // (3, 1)
        {0x27F7ULL, kQualityDiscrete,  kQualitySimpleToi}, // (3, 9)
        {0x282DULL, kQualityDiscrete,  kQualitySimpleToi}, // (9, 3)
        // Row/Col 8 (whole ClientDynamicModelEntity props): static pairs 6 (CHARACTER) -> 3 (MOVING).
        {0x27D8ULL, kQualityCharacter, kQualityMoving},    // (0, 8)
        {0x2820ULL, kQualityCharacter, kQualityMoving},    // (8, 0)
        // Row/Col 8: dynamic/self pairs 3 (MOVING) -> 1 (DISCRETE) to match stock prop pairs.
        {0x2800ULL, kQualityMoving,    kQualityDiscrete},  // (4, 8)
        {0x2824ULL, kQualityMoving,    kQualityDiscrete},  // (8, 4)
        {0x280AULL, kQualityMoving,    kQualityDiscrete},  // (5, 8)
        {0x2825ULL, kQualityMoving,    kQualityDiscrete},  // (8, 5)
        {0x2828ULL, kQualityMoving,    kQualityDiscrete},  // (8, 8)
    };

    for (const auto& s : kSentinels) {
        uint8_t cur = 0u;
        if (!ru::seh::SafeReadU8(dispatcher + s.offset, cur)) {
            log::Warn("HavokPhysicsFix: failed reading Client EffectWorld quality sentinel at +0x%llX; skipping patch.",
                      static_cast<unsigned long long>(s.offset));
            return;
        }
        if (cur != s.expected) {
            log::Warn("HavokPhysicsFix: unexpected Client EffectWorld quality sentinel at +0x%llX (%u, expected %u); skipping patch.",
                      static_cast<unsigned long long>(s.offset),
                      static_cast<unsigned>(cur),
                      static_cast<unsigned>(s.expected));
            return;
        }
    }

    for (const auto& p : kPatches) {
        uint8_t cur = 0u;
        if (!ru::seh::SafeReadU8(dispatcher + p.offset, cur)) {
            log::Warn("HavokPhysicsFix: failed reading Client EffectWorld quality entry at +0x%llX; skipping patch.",
                      static_cast<unsigned long long>(p.offset));
            return;
        }
        if (cur != p.expected) {
            log::Warn("HavokPhysicsFix: unexpected Client EffectWorld quality entry at +0x%llX (%u, expected %u); skipping patch.",
                      static_cast<unsigned long long>(p.offset),
                      static_cast<unsigned>(cur),
                      static_cast<unsigned>(p.expected));
            return;
        }
    }

    bool ok = true;
    for (const auto& p : kPatches) {
        ok = ru::seh::WriteFieldSafeNoProtect<uint8_t>(dispatcher + p.offset, p.value) && ok;
    }
    if (ok) {
        log::Info("HavokPhysicsFix: patched Client EffectWorld m_collisionQualityTable "
                  "((3,1)/(1,3)/(3,9)/(9,3) -> 2 (DEBRIS_SIMPLE_TOI) for shards; "
                  "slot 8 (8,0)/(0,8) -> 3 (MOVING), (8,4)/(8,5)/(8,8) -> 1 (DISCRETE) for whole props).");
    } else {
        log::Warn("HavokPhysicsFix: failed writing Client EffectWorld m_collisionQualityTable.");
    }
}

bool IsVehicleShadowChassisAtAddToWorld(uintptr_t entityAddr, uintptr_t primaryBody) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(primaryBody)) {
        return false;
    }

    float primaryFriction    = -1.0f;
    float primaryRestitution = -1.0f;
    if (!ru::seh::SafeReadF32(primaryBody + 0xCCULL, primaryFriction) ||
        !ru::seh::SafeReadF32(primaryBody + 0xD0ULL, primaryRestitution) ||
        primaryFriction != 0.0f ||
        primaryRestitution != 0.0f) {
        return false;
    }

    uint32_t primaryFilter = 0u;
    if (!ru::seh::SafeReadU32(primaryBody + 0x4CULL, primaryFilter)) {
        return false;
    }
    const uint32_t primaryLayer = primaryFilter & 0x1Fu;
    if (primaryLayer != 0x10u && primaryLayer != 5u && primaryLayer != 0x17u) {
        return false;
    }

    uintptr_t entityData = 0ULL;
    uintptr_t rbArray    = 0ULL;
    uint32_t  rbCount    = 0u;
    if (!ru::seh::SafeReadPtr(entityAddr + 0xC0ULL, entityData) ||
        !ru::seh::IsPlausibleUserPtr(entityData) ||
        !ru::seh::SafeReadPtr(entityData + 0x30ULL, rbArray) ||
        !ru::seh::IsPlausibleUserPtr(rbArray) ||
        !ru::seh::SafeReadU32(rbArray - sizeof(uint32_t), rbCount) ||
        rbCount == 0u ||
        rbCount > 64u) {
        return false;
    }
    for (uint32_t i = 0u; i < rbCount; ++i) {
        uintptr_t rbData = 0ULL;
        if (!ru::seh::SafeReadPtr(rbArray + static_cast<size_t>(i) * sizeof(uintptr_t), rbData) ||
            !ru::seh::IsPlausibleUserPtr(rbData)) {
            continue;
        }
        int32_t rbType = -1;
        if (ru::seh::SafeReadI32(rbData + 0x18ULL, rbType) && rbType == 0) {
            uint32_t collisionLayer = 0u;
            return ru::seh::SafeReadU32(rbData + 0xD0ULL, collisionLayer) &&
                   collisionLayer == 0x10u;
        }
    }
    return false;
}

void OnDynamicModelQualityMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeContactCalls);
    uint32_t entityFlags = 0u;
    if (!ru::seh::IsPlausibleUserPtr(ctx.rdi) ||
        !ru::seh::SafeReadU32(ctx.rdi + 0x38ULL, entityFlags)) {
        return;
    }

    // Vehicle chassis (flags & 0xF0 == 0x10, primaryBody layer 0x10/5/0x17, CollisionLayer 0x10,
    // and primaryBody friction/restitution already 0.0f): sync Effect-world secondaryBody
    // friction (+0xCC) and restitution (+0xD0) to 0.0f to match primaryBody. Runs before the
    // motion/quality check because vehicles do not use quality 3.
    if ((entityFlags & 0xF0u) == 0x10u) {
        if (IsVehicleShadowChassisAtAddToWorld(ctx.rdi, ctx.r13)) {
            uintptr_t wrapperPtr = 0ULL;
            uintptr_t secondaryBody = 0ULL;
            if (ru::seh::SafeReadPtr(ctx.rdi + 0xF8ULL, wrapperPtr) &&
                ru::seh::IsPlausibleUserPtr(wrapperPtr) &&
                ru::seh::SafeReadPtr(wrapperPtr + 0x38ULL, secondaryBody) &&
                ru::seh::IsPlausibleUserPtr(secondaryBody)) {
                (void)ru::seh::WriteFieldSafeNoProtect<float>(secondaryBody + 0xCCULL, 0.0f);
                (void)ru::seh::WriteFieldSafeNoProtect<float>(secondaryBody + 0xD0ULL, 0.0f);
            }
        }
        return;
    }

    // Keep colliding Effect-world ClientDynamicModelEntity (0x200000) and DebrisCluster
    // shards (0x10000) with motion == DYNAMIC (3) at HK_COLLIDABLE_QUALITY_DEBRIS_SIMPLE_TOI (3)
    // so static-world hits stay on DEBRIS_SIMPLE_TOI (2) while the EffectWorld quality table
    // patch restores swept TOI against keyframed vehicles.
    if ((ctx.rsi & 0xFFFFFFFFULL) != 3ULL || (ctx.rcx & 0xFFULL) != 3ULL) {
        return;
    }

    // Restrict prop/shard motion adjustments strictly to the Client Effect World.
    // On the Server (HavokPhysicsManager::vfunc_3() == 1), r15 remains the primary hkpWorld*.
    uintptr_t physMgr = 0ULL;
    uintptr_t innerMgr = 0ULL;
    uintptr_t primaryWorld = 0ULL;
    if (!ru::seh::SafeReadPtr(ctx.rdi + 0x50ULL, physMgr) ||
        !ru::seh::IsPlausibleUserPtr(physMgr) ||
        !ru::seh::SafeReadPtr(physMgr + 0x50ULL, innerMgr) ||
        !ru::seh::IsPlausibleUserPtr(innerMgr) ||
        !ru::seh::SafeReadPtr(innerMgr + 0x38ULL, primaryWorld) ||
        !ru::seh::IsPlausibleUserPtr(primaryWorld) ||
        ctx.r15 == primaryWorld) {
        return;
    }

    // Split EffectWorld quality slots: whole colliding ClientDynamicModelEntity props
    // (0x200000 && !0x10000) move to unused slot 8 (MOVING against vehicles/static,
    // DISCRETE against dynamic/self), while DebrisCluster shards (0x10000) stay at slot 3
    // (DEBRIS_SIMPLE_TOI against vehicles/static via non-recursive handleSingleToiEvent).
    if ((entityFlags & 0xF0u) == 0x30u &&
        (entityFlags & 0x210000u) != 0u &&
        (entityFlags & 0x400000u) == 0u) {
        if ((entityFlags & 0x200000u) != 0u && (entityFlags & 0x10000u) == 0u) {
            constexpr uintptr_t kQualityWholePropSlot = 8ULL;
            ctx.rcx = (ctx.rcx & ~0xFFULL) | kQualityWholePropSlot;
        }
        if (ru::seh::IsPlausibleUserPtr(ctx.r13)) {
            // Raise m_maxAngularVelocity (hkUFloat8 at hkpRigidBody + 0x21B) from 0x44 (4.025 rad/s)
            // to 0x6A (50.266 rad/s) so tall props can absorb impacts into spin instead of stacked TOIs.
            constexpr uint8_t kPropMaxAngVelU8 = 0x6Au;
            uint8_t maxAngVelU8 = 0u;
            if (ru::seh::SafeReadU8(ctx.r13 + 0x21BULL, maxAngVelU8) &&
                maxAngVelU8 < kPropMaxAngVelU8) {
                (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(ctx.r13 + 0x21BULL, kPropMaxAngVelU8);
            }

            // Apply aerodynamic damping floors (hkHalf = upper 16 bits of IEEE-754 float)
            // at hkpRigidBody + 0x214 (m_linearDamping) and + 0x216 (m_angularDamping).
            constexpr float    kMinLinearDamping     = 0.5f;
            constexpr uint16_t kMinLinearDampHalf    = 0x3F00u;
            constexpr float    kMinAngularDamping    = 1.5f;
            constexpr uint16_t kMinAngularDampHalf   = 0x3FC0u;
            uint32_t dampingPacked = 0u;
            if (ru::seh::SafeReadU32(ctx.r13 + 0x214ULL, dampingPacked)) {
                const uint16_t linDampHalf = static_cast<uint16_t>(dampingPacked & 0xFFFFu);
                const uint16_t angDampHalf = static_cast<uint16_t>(dampingPacked >> 16);
                const uint32_t linBits = static_cast<uint32_t>(linDampHalf) << 16;
                const uint32_t angBits = static_cast<uint32_t>(angDampHalf) << 16;
                float linDamp = 0.0f;
                float angDamp = 0.0f;
                std::memcpy(&linDamp, &linBits, sizeof(linDamp));
                std::memcpy(&angDamp, &angBits, sizeof(angDamp));
                if (std::isfinite(linDamp) && linDamp < kMinLinearDamping) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint16_t>(ctx.r13 + 0x214ULL, kMinLinearDampHalf);
                }
                if (std::isfinite(angDamp) && angDamp < kMinAngularDamping) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint16_t>(ctx.r13 + 0x216ULL, kMinAngularDampHalf);
                }
            }
        }
    }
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


} // namespace

void InstallHavokPhysicsFix() {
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

    // Install the EffectWorld m_collisionQualityTable patch and SimplePhysicsEntity::addToWorld
    // response hook atomically so IsDynamicModelSweptCollisionEnabled() only activates when
    // swept car-vs-prop TOI is actually restored.
    if (hooks::VerifyFunctionPdataContaining(
            kAddrEffectWorldDispatcherInitMid,
            kAddrEffectWorldCtorBegin,
            kAddrEffectWorldCtorEnd,
            "HavokSecondaryWorld::ctor(QualityTable)",
            true) &&
        hooks::VerifyFunctionPdataContaining(
            kAddrSimplePhysicsQualityWriteMid,
            kAddrSimplePhysicsAddToWorldBegin,
            kAddrSimplePhysicsAddToWorldEnd,
            "SimplePhysicsEntity::addToWorld(Quality)",
            true)) {
        ru::hooks::HookTransaction qualityTx;
        qualityTx.SetDrainCounter(&g_activeContactCalls, 200);
        const bool qualityOk =
            qualityTx.AddMidVerified(
                g_effectWorldQualityTableMidHook,
                kAddrEffectWorldDispatcherInitMid,
                kSigEffectWorldDispatcherInit,
                sizeof(kSigEffectWorldDispatcherInit),
                &OnEffectWorldQualityTableMid,
                "HavokSecondaryWorld::ctor(QualityTable)") &&
            qualityTx.AddMidVerified(
                g_dynamicModelQualityMidHook,
                kAddrSimplePhysicsQualityWriteMid,
                kSigSimplePhysicsQualityWrite,
                sizeof(kSigSimplePhysicsQualityWrite),
                &OnDynamicModelQualityMid,
                "SimplePhysicsEntity::addToWorld(Quality)");
        if (qualityOk) {
            qualityTx.Commit();
            g_dynamicModelSweptEnabled.store(true, std::memory_order_release);
            log::Info("HavokPhysicsFix: armed Client EffectWorld split quality table "
                      "((3,1)/(1,3)/(3,9)/(9,3) -> 2 (DEBRIS_SIMPLE_TOI) for shards; "
                      "slot 8 (8,0)/(8,1)/(8,9) = 3 (MOVING), (8,4)/(8,5)/(8,8) = 1 (DISCRETE) for whole ClientDynamicModelEntity props), "
                      "50.3 rad/s spin cap, 0.5/1.5 damping floors, and zeroed vehicle secondaryBody friction/restitution.");
        } else {
            qualityTx.Rollback();
            log::Warn("HavokPhysicsFix: failed to install EffectWorld swept TOI hooks; keeping default quality table and response.");
        }
    }
}

bool IsDynamicModelSweptCollisionEnabled() noexcept {
    return g_dynamicModelSweptEnabled.load(std::memory_order_acquire);
}

} // namespace ru::frostbite
