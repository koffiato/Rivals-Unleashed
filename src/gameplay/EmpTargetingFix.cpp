// SPDX-License-Identifier: MIT
#include "gameplay/EmpTargetingFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::gameplay {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses (.pdata + raw instruction bytes verified):
//
// 1) ClientTargetingEntity::update (0x140902680..0x140902D39):
//    At 0x14090277C it calls sub_1408FD160(self), which only checks ClientRaceVehicleComponent+0x2FC
//    (isParentVehicleActive), never checking ClientRaceVehicleEntity::isOperational (0x1407B9A80)
//    for busted (lockdown > 0.999999f) or crashed/wrecked (health <= 0 || +0x2E8 != 0). Worse, when
//    sub_1408FD160 returns 0, 0x140902781 jumps straight to 0x140902D14 without calling
//    sub_1408FABE0(self) to cancel active slots and send RPC 3 (clearLock) to ServerTargetingEntity.
constexpr uintptr_t kAddrClientTargetingUpdateBegin  = 0x140902680ULL;
constexpr uintptr_t kAddrClientTargetingUpdateEnd    = 0x140902D39ULL;
constexpr uintptr_t kAddrClientTargetingUpdateMid    = 0x140902781ULL; // test al, al; je 0x140902d14
constexpr uintptr_t kAddrClientTargetingCancelAll    = 0x1408FABE0ULL; // .pdata 0x1408FABE0..0x1408FABFF
constexpr uintptr_t kAddrClientTargetingCancelAllEnd = 0x1408FABFFULL;
constexpr uintptr_t kAddrClientVehicleIsOperational  = 0x1407B9A80ULL; // .pdata 0x1407B9A80..0x1407B9B8E
constexpr uintptr_t kAddrClientVehicleIsOpEnd        = 0x1407B9B8EULL;
constexpr uintptr_t kAddrGetClientRaceVehComp        = 0x14075DAB0ULL;

// 2) ServerTargetingEntity::~ServerTargetingEntity (0x140AE8EA0..0x140AE8F15):
//    At 0x140AE8ED6..0x140AE8ED8 it executes `xor edx, edx; call 0x140AEA340`, passing param_2 = 0
//    and skipping ServerLockOnComponent::clearLock (0x140B08020) for all tracked victims on despawn.
constexpr uintptr_t kAddrServerTargetingDtorBegin    = 0x140AE8EA0ULL;
constexpr uintptr_t kAddrServerTargetingDtorEnd      = 0x140AE8F15ULL;
constexpr uintptr_t kAddrServerTargetingDtorSite     = 0x140AE8ED6ULL; // xor edx, edx; call 0x140aea340; nop
constexpr uintptr_t kAddrServerTargetingDtorCallMid  = 0x140AE8ED8ULL; // call 0x140aea340

// 3) ServerLockOnComponent::clearLock (0x140B08020..0x140B080E2):
//    Resolves attackerVeh -> ServerPlayer (0x140436A60) and compares against stored locking
//    ServerPlayer at [comp+0x1A0]. When attackerVeh is already destroyed/driverless (lVar1 == 0)
//    while [comp+0x1A0] still references the live ServerPlayer, clearLock skips clearing m_lockState.
constexpr uintptr_t kAddrServerLockOnClearLock       = 0x140B08020ULL;
constexpr uintptr_t kAddrServerLockOnClearLockEnd    = 0x140B080E2ULL;
constexpr uintptr_t kAddrServerVehicleGetDriver      = 0x140436A60ULL;
constexpr uintptr_t kAddrGhostSetDirty               = 0x1404E2AE0ULL;
constexpr uintptr_t kAddrWeakTokenRelease            = 0x14014B420ULL;

// 4) ClientLockOnComponent (victim side, MP resilience against unmodified vanilla peers/hosts):
//    Primary object offsets verified from 0x14086D470 & 0x14086B360:
//      +0x2C4: int32_t m_lockState (0=none, 3=locking, 4=locked, 5=losing, 6=lost)
//      +0x2E8: WeakPtr<ClientPlayer> m_lockTargetWeak (*tok - 8 -> ClientPlayer*, +0xA18 -> vehicle)
//    sub_1407789E0(self, 0x041AD64B) fires LockCleared on self and all subcomponents.
constexpr uintptr_t kAddrClientLockOnPostPhysics     = 0x14086D470ULL;
constexpr uintptr_t kAddrClientLockOnPostPhysicsEnd  = 0x14086D605ULL;
constexpr uintptr_t kAddrClientLockOnOnDeinit        = 0x14086BE80ULL;
constexpr uintptr_t kAddrClientLockOnOnDeinitEnd     = 0x14086BEE3ULL;
constexpr uintptr_t kAddrClientLockOnDtorBody        = 0x140865E60ULL;
constexpr uintptr_t kAddrClientLockOnDtorBodyEnd     = 0x140865EFDULL;
constexpr uintptr_t kAddrClientLockOnFireEvent       = 0x1407789E0ULL;
constexpr uintptr_t kAddrClientLockOnFireEventEnd    = 0x140778A39ULL;

constexpr uint32_t  kEventHashLockCleared            = 0x041AD64Bu;
constexpr uint32_t  kStaleLockDebounceTicks          = 15u; // 0.5 s at 30 Hz (normal RPC 3 clears on tick 0)

constexpr uint8_t kSigClientTargetingUpdateMid[8] = {
    0x84, 0xC0, 0x0F, 0x84, 0x8B, 0x05, 0x00, 0x00,
};
constexpr uint8_t kSigClientTargetingCancelAll[12] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x80, 0xB9, 0x6A, 0x01, 0x00, 0x00,
};
constexpr uint8_t kSigClientVehicleIsOperational[12] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x41, 0x38, 0x44, 0x0F,
};
constexpr uint8_t kSigGetClientRaceVehComp[12] = {
    0x48, 0x8B, 0x49, 0x38, 0x44, 0x0F, 0xB7, 0x15, 0x6C, 0xC4, 0x84, 0x01,
};
constexpr uint8_t kSigServerTargetingDtorSite[8] = {
    0x33, 0xD2, 0xE8, 0x63, 0x14, 0x00, 0x00, 0x90,
};
constexpr uint8_t kSigServerLockOnClearLock[15] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr uint8_t kSigServerVehicleGetDriver[12] = {
    0x48, 0x8B, 0x81, 0x78, 0x01, 0x00, 0x00, 0x4C, 0x8B, 0x81, 0x80, 0x01,
};
constexpr uint8_t kSigGhostSetDirty[12] = {
    0x48, 0x8B, 0x41, 0x18, 0x48, 0x85, 0xC0, 0x74, 0x14, 0x44, 0x8B, 0x41,
};
constexpr uint8_t kSigWeakTokenRelease[12] = {
    0xF0, 0xFF, 0x49, 0x08, 0x75, 0x09, 0x48, 0x85, 0xC9, 0x0F, 0x85, 0xD1,
};
constexpr uint8_t kSigClientLockOnPostPhysics[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9,
};
constexpr uint8_t kSigClientLockOnOnDeinit[12] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48,
};
constexpr uint8_t kSigClientLockOnDtorBody[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
};
constexpr uint8_t kSigClientLockOnFireEvent[12] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48,
};

using ClientTargetingCancelAllFn   = void(__fastcall*)(void* targetingEntity);
using ClientVehicleIsOperationalFn = uint8_t(__fastcall*)(void* vehicleEntity);
using GetClientRaceVehCompFn       = uintptr_t(__fastcall*)(void* vehicleEntity);
using ServerVehicleGetDriverFn     = uintptr_t(__fastcall*)(void* serverVehicle);
using GhostSetDirtyFn              = void(__fastcall*)(void* ghostSubobj, int32_t mask);
using WeakTokenReleaseFn           = void(__fastcall*)(void* weakToken);
using ClientLockOnFireEventFn      = void(__fastcall*)(void* lockOnComp, uint64_t eventHash);

struct ClientLockWatchState {
    uint32_t invalidTicks = 0u;
};

ru::NoDestruct<ru::SideTable<void, ClientLockWatchState>> s_clientLockWatchStates{};
static_assert(std::is_trivially_destructible_v<decltype(s_clientLockWatchStates)>);

ru::NoDestruct<SafetyHookMid>    s_clientTargetingUpdateMid{};
ru::NoDestruct<SafetyHookMid>    s_serverTargetingDtorMid{};
ru::NoDestruct<SafetyHookInline> s_serverClearLockHook{};
ru::NoDestruct<SafetyHookInline> s_clientLockOnPostPhysicsHook{};
ru::NoDestruct<SafetyHookInline> s_clientLockOnOnDeinitHook{};
ru::NoDestruct<SafetyHookInline> s_clientLockOnDtorHook{};

std::atomic<uint32_t> g_activeCalls{0};
std::atomic<bool>     g_installed{false};

uintptr_t ResolveWeakPtrSeh(uintptr_t weakTokSlotAddr) noexcept {
    uintptr_t weakTok = 0ULL;
    uintptr_t rawPtr  = 0ULL;
    if (!ru::seh::SafeReadPtr(weakTokSlotAddr, weakTok) ||
        !ru::seh::IsPlausibleUserPtr(weakTok) ||
        !ru::seh::SafeReadPtr(weakTok, rawPtr) ||
        !ru::seh::IsPlausibleUserPtr(rawPtr) ||
        rawPtr < 8ULL) {
        return 0ULL;
    }
    return rawPtr - 8ULL;
}

bool IsClientVehicleOperational(uintptr_t vehAddr) noexcept {
    uintptr_t compTable = 0ULL;
    if (!ru::seh::IsPlausibleUserPtr(vehAddr) ||
        !ru::seh::SafeReadPtr(vehAddr + 0x38ULL, compTable) ||
        !ru::seh::IsPlausibleUserPtr(compTable)) {
        return false;
    }
    auto isOperational = reinterpret_cast<ClientVehicleIsOperationalFn>(kAddrClientVehicleIsOperational);
    return isOperational(reinterpret_cast<void*>(vehAddr)) != 0u;
}

bool IsClientVehicleOperationalAndActive(uintptr_t vehAddr) noexcept {
    uintptr_t compTable = 0ULL;
    if (!ru::seh::IsPlausibleUserPtr(vehAddr) ||
        !ru::seh::SafeReadPtr(vehAddr + 0x38ULL, compTable) ||
        !ru::seh::IsPlausibleUserPtr(compTable)) {
        return false;
    }

    auto getRaceVehComp = reinterpret_cast<GetClientRaceVehCompFn>(kAddrGetClientRaceVehComp);
    const uintptr_t raceVehComp = getRaceVehComp(reinterpret_cast<void*>(vehAddr));
    if (raceVehComp != 0ULL) {
        uint8_t isActive = 0u;
        if (ru::seh::SafeReadU8(raceVehComp + 0x2FCULL, isActive) && isActive == 0u) {
            return false;
        }
    }

    auto isOperational = reinterpret_cast<ClientVehicleIsOperationalFn>(kAddrClientVehicleIsOperational);
    return isOperational(reinterpret_cast<void*>(vehAddr)) != 0u;
}

void OnClientTargetingUpdateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const uintptr_t selfAddr = ctx.rsi;
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }

    bool operational = (ctx.rax & 0xFFULL) != 0ULL;
    if (operational) {
        const uintptr_t weaponAddr = ResolveWeakPtrSeh(selfAddr + 0x1F8ULL);
        const uintptr_t ownerVeh   = (weaponAddr != 0ULL) ? ResolveWeakPtrSeh(weaponAddr + 0x3A0ULL) : 0ULL;
        if (ownerVeh != 0ULL && !IsClientVehicleOperational(ownerVeh)) {
            operational = false;
            ctx.rax = 0ULL;
        }
    }

    if (!operational) {
        uint8_t activeA = 0u;
        uint8_t activeB = 0u;
        const bool hasActive =
            (ru::seh::SafeReadU8(selfAddr + 0x169ULL, activeA) && activeA != 0u) ||
            (ru::seh::SafeReadU8(selfAddr + 0x16AULL, activeB) && activeB != 0u);
        if (hasActive) {
            auto cancelAll = reinterpret_cast<ClientTargetingCancelAllFn>(kAddrClientTargetingCancelAll);
            cancelAll(reinterpret_cast<void*>(selfAddr));
        }
    }
}

void OnServerTargetingDtorCallMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    // Original `xor edx, edx` passed param_2 = 0 to sub_140AEA340, skipping ServerLockOnComponent::clearLock.
    // Setting param_2 = 1 cleanly releases every still-live victim's lock-on state on attacker despawn.
    ctx.rdx = 1ULL;
}

void __fastcall Hook_ServerLockOn_ClearLock(void* comp, void* attackerVeh) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (*s_serverClearLockHook) {
        s_serverClearLockHook->call<void, void*, void*>(comp, attackerVeh);
    }

    const uintptr_t compAddr = reinterpret_cast<uintptr_t>(comp);
    if (!ru::seh::IsPlausibleUserPtr(compAddr)) {
        return;
    }

    int32_t lockState = 0;
    if (!ru::seh::SafeReadI32(compAddr + 0x184ULL, lockState) || lockState == 0) {
        return;
    }

    // Original clearLock only leaves m_lockState non-zero when lVar2 != lVar1.
    // Only force-clear when the caller's attackerVeh is already null/driverless (lVar1 == 0)
    // AND the stored locking ServerPlayer no longer controls a different live vehicle.
    const uintptr_t attackerVehAddr = reinterpret_cast<uintptr_t>(attackerVeh);
    if (attackerVehAddr != 0ULL) {
        if (!ru::seh::IsPlausibleUserPtr(attackerVehAddr)) {
            return;
        }
        auto getDriver = reinterpret_cast<ServerVehicleGetDriverFn>(kAddrServerVehicleGetDriver);
        if (getDriver(attackerVeh) != 0ULL) {
            return;
        }
    }

    uintptr_t lockTok = 0ULL;
    if (!ru::seh::SafeReadPtr(compAddr + 0x1A0ULL, lockTok)) {
        return;
    }

    const uintptr_t lockingPlayer = ResolveWeakPtrSeh(compAddr + 0x1A0ULL);
    if (lockingPlayer != 0ULL) {
        uintptr_t controlledVeh = 0ULL;
        if (!ru::seh::SafeReadPtr(lockingPlayer + 0xA30ULL, controlledVeh)) {
            return;
        }
        if (controlledVeh != 0ULL && controlledVeh != attackerVehAddr) {
            return;
        }
    }

    if (!ru::seh::WriteFieldSafeNoProtect<int32_t>(compAddr + 0x184ULL, 0)) {
        return;
    }
    if (lockTok != 0ULL && ru::seh::IsPlausibleUserPtr(lockTok)) {
        if (ru::seh::WriteFieldSafeNoProtect<uintptr_t>(compAddr + 0x1A0ULL, 0ULL)) {
            auto releaseWeak = reinterpret_cast<WeakTokenReleaseFn>(kAddrWeakTokenRelease);
            releaseWeak(reinterpret_cast<void*>(lockTok));
        }
    }
    auto setDirty = reinterpret_cast<GhostSetDirtyFn>(kAddrGhostSetDirty);
    setDirty(reinterpret_cast<void*>(compAddr + 0x30ULL), 1);
}

void __fastcall Hook_ClientLockOn_PostPhysicsUpdateSync(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (*s_clientLockOnPostPhysicsHook) {
        s_clientLockOnPostPhysicsHook->call<void, void*>(self);
    }

    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr) || ru::engine::IsSimulationPaused()) {
        return;
    }

    int32_t lockState = 0;
    if (!ru::seh::SafeReadI32(selfAddr + 0x2C4ULL, lockState)) {
        return;
    }

    // Active pre-fire lock states: 3 = Locking, 4 = Locked, 5 = Losing.
    if (lockState != 3 && lockState != 4 && lockState != 5) {
        (void)s_clientLockWatchStates->WithFoundMut(self, [](ClientLockWatchState& st) {
            st.invalidTicks = 0u;
        });
        return;
    }

    uintptr_t weakTok = 0ULL;
    if (!ru::seh::SafeReadPtr(selfAddr + 0x2E8ULL, weakTok) || weakTok == 0ULL) {
        return;
    }

    uintptr_t rawPlayer = 0ULL;
    if (!ru::seh::IsPlausibleUserPtr(weakTok) || !ru::seh::SafeReadPtr(weakTok, rawPlayer)) {
        return;
    }

    bool attackerInvalid = false;
    if (rawPlayer == 0ULL) {
        attackerInvalid = true;
    } else if (rawPlayer >= 8ULL && ru::seh::IsPlausibleUserPtr(rawPlayer - 8ULL)) {
        const uintptr_t attackerPlayer = rawPlayer - 8ULL;
        uintptr_t attackerVeh = 0ULL;
        if (ru::seh::SafeReadPtr(attackerPlayer + 0xA18ULL, attackerVeh)) {
            if (attackerVeh == 0ULL || !IsClientVehicleOperationalAndActive(attackerVeh)) {
                attackerInvalid = true;
            }
        }
    }

    if (!attackerInvalid) {
        (void)s_clientLockWatchStates->WithFoundMut(self, [](ClientLockWatchState& st) {
            st.invalidTicks = 0u;
        });
        return;
    }

    bool shouldClear = false;
    s_clientLockWatchStates->WithOrCreateMut(self, [&](ClientLockWatchState& st) {
        ++st.invalidTicks;
        if (st.invalidTicks >= kStaleLockDebounceTicks) {
            st.invalidTicks = 0u;
            shouldClear = true;
        }
    });

    if (shouldClear) {
        if (ru::seh::WriteFieldSafeNoProtect<int32_t>(selfAddr + 0x2C4ULL, 0)) {
            auto fireEvent = reinterpret_cast<ClientLockOnFireEventFn>(kAddrClientLockOnFireEvent);
            fireEvent(self, kEventHashLockCleared);
            ru::log::Info("EmpTargetingFix: cleared stale ClientLockOnComponent lock (prevState=%d).", lockState);
        }
    }
}

void __fastcall Hook_ClientLockOn_OnDeinit(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    s_clientLockWatchStates->Erase(self);
    if (*s_clientLockOnOnDeinitHook) {
        s_clientLockOnOnDeinitHook->call<void, void*>(self);
    }
}

void __fastcall Hook_ClientLockOn_DtorBody(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    s_clientLockWatchStates->Erase(self);
    if (*s_clientLockOnDtorHook) {
        s_clientLockOnDtorHook->call<void, void*>(self);
    }
}

} // namespace

void InstallEmpTargetingFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const bool helpersOk =
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrClientTargetingCancelAll, kAddrClientTargetingCancelAllEnd,
            kSigClientTargetingCancelAll, sizeof(kSigClientTargetingCancelAll),
            "ClientTargetingEntity::cancelAll", true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrClientVehicleIsOperational, kAddrClientVehicleIsOpEnd,
            kSigClientVehicleIsOperational, sizeof(kSigClientVehicleIsOperational),
            "ClientRaceVehicleEntity::isOperational", true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrGetClientRaceVehComp, kSigGetClientRaceVehComp, sizeof(kSigGetClientRaceVehComp),
            "ClientRaceVehicleEntity::getRaceVehicleComponent") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrServerVehicleGetDriver, kSigServerVehicleGetDriver, sizeof(kSigServerVehicleGetDriver),
            "ServerVehicleEntity::getDriverPlayer") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrGhostSetDirty, kSigGhostSetDirty, sizeof(kSigGhostSetDirty),
            "Ghost::setDirty") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrWeakTokenRelease, kSigWeakTokenRelease, sizeof(kSigWeakTokenRelease),
            "WeakToken::release") &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrClientLockOnFireEvent, kAddrClientLockOnFireEventEnd,
            kSigClientLockOnFireEvent, sizeof(kSigClientLockOnFireEvent),
            "ClientLockOnComponent::fireEventWithSubComps", true);

    if (!helpersOk) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("EmpTargetingFix: helper signature verification failed; skipping.");
        return;
    }

    const bool midBoundsOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrClientTargetingUpdateMid, kAddrClientTargetingUpdateBegin, kAddrClientTargetingUpdateEnd,
            "ClientTargetingEntity::update", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrServerTargetingDtorCallMid, kAddrServerTargetingDtorBegin, kAddrServerTargetingDtorEnd,
            "ServerTargetingEntity::~ServerTargetingEntity", true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrServerTargetingDtorSite, kSigServerTargetingDtorSite, sizeof(kSigServerTargetingDtorSite),
            "ServerTargetingEntity::~ServerTargetingEntity(clearLockArg)");

    if (!midBoundsOk) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("EmpTargetingFix: mid-hook .pdata/bytes verification failed; skipping.");
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200);

    const bool ok =
        tx.AddMidVerified(
            s_clientTargetingUpdateMid,
            kAddrClientTargetingUpdateMid,
            kSigClientTargetingUpdateMid,
            sizeof(kSigClientTargetingUpdateMid),
            &OnClientTargetingUpdateMid,
            "ClientTargetingEntity::update(attackerOperational)") &&
        tx.AddMid(
            s_serverTargetingDtorMid,
            kAddrServerTargetingDtorCallMid,
            &OnServerTargetingDtorCallMid,
            "ServerTargetingEntity::~ServerTargetingEntity(clearLock)") &&
        tx.AddInlineVerified(
            s_serverClearLockHook,
            kAddrServerLockOnClearLock,
            kAddrServerLockOnClearLockEnd,
            kSigServerLockOnClearLock,
            sizeof(kSigServerLockOnClearLock),
            reinterpret_cast<void*>(&Hook_ServerLockOn_ClearLock),
            "ServerLockOnComponent::clearLock",
            true) &&
        tx.AddInlineVerified(
            s_clientLockOnPostPhysicsHook,
            kAddrClientLockOnPostPhysics,
            kAddrClientLockOnPostPhysicsEnd,
            kSigClientLockOnPostPhysics,
            sizeof(kSigClientLockOnPostPhysics),
            reinterpret_cast<void*>(&Hook_ClientLockOn_PostPhysicsUpdateSync),
            "ClientLockOnComponent::onPostPhysicsUpdateSync",
            true) &&
        tx.AddInlineVerified(
            s_clientLockOnOnDeinitHook,
            kAddrClientLockOnOnDeinit,
            kAddrClientLockOnOnDeinitEnd,
            kSigClientLockOnOnDeinit,
            sizeof(kSigClientLockOnOnDeinit),
            reinterpret_cast<void*>(&Hook_ClientLockOn_OnDeinit),
            "ClientLockOnComponent::onDeinit",
            true) &&
        tx.AddInlineVerified(
            s_clientLockOnDtorHook,
            kAddrClientLockOnDtorBody,
            kAddrClientLockOnDtorBodyEnd,
            kSigClientLockOnDtorBody,
            sizeof(kSigClientLockOnDtorBody),
            reinterpret_cast<void*>(&Hook_ClientLockOn_DtorBody),
            "ClientLockOnComponent::~ClientLockOnComponent",
            true);

    if (!ok) {
        tx.Rollback();
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("EmpTargetingFix: hook installation failed; rolled back all hooks.");
        return;
    }

    tx.Commit();
    ru::log::Info("EmpTargetingFix installed (ClientTargeting, ServerTargeting dtor, ServerLockOn::clearLock, ClientLockOn watchdog).");
}

void ShutdownEmpTargetingFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*s_clientLockOnDtorHook)        { (void)s_clientLockOnDtorHook->disable(); }
    if (*s_clientLockOnOnDeinitHook)    { (void)s_clientLockOnOnDeinitHook->disable(); }
    if (*s_clientLockOnPostPhysicsHook) { (void)s_clientLockOnPostPhysicsHook->disable(); }
    if (*s_serverClearLockHook)         { (void)s_serverClearLockHook->disable(); }
    if (*s_serverTargetingDtorMid)      { (void)s_serverTargetingDtorMid->disable(); }
    if (*s_clientTargetingUpdateMid)    { (void)s_clientTargetingUpdateMid->disable(); }

    if (ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        if (*s_clientLockOnDtorHook)        { s_clientLockOnDtorHook->reset(); }
        if (*s_clientLockOnOnDeinitHook)    { s_clientLockOnOnDeinitHook->reset(); }
        if (*s_clientLockOnPostPhysicsHook) { s_clientLockOnPostPhysicsHook->reset(); }
        if (*s_serverClearLockHook)         { s_serverClearLockHook->reset(); }
        if (*s_serverTargetingDtorMid)      { s_serverTargetingDtorMid->reset(); }
        if (*s_clientTargetingUpdateMid)    { s_clientTargetingUpdateMid->reset(); }
        s_clientLockWatchStates->Clear();
    } else {
        ru::log::Warn("EmpTargetingFix: shutdown drain timed out; retaining disabled hook stubs.");
    }
}

} // namespace ru::gameplay
