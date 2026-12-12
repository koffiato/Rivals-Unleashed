// SPDX-License-Identifier: MIT
#include "gameplay/EventSpawnerFix.h"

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

namespace ru::gameplay {
namespace {

// Verified Hot Pursuit launcher & linked immediate race/AI spawner addresses in NFS14.exe v1.4.0.0 x64:
// - ServerHotPursuitRacerGameModeLauncherEntity vtable: 0x14162F9C0
//   (slot[0]=0x140B611D0, vt[+0xE0]=0x140B658B0 onLaunchMsg, vt[+0x128]=0x140B68CE0 enterWaitingForAiSpawn;
//    embedded spawner listener @ +0x770 has vtable 0x14162FB90 with vt[+0x30]=0x140B64E10 abortLaunch & vt[+0x38]=0x140B636D0,
//    linked spawner ptr @ +0x778, state machine @ +0x380 with WaitingForAiSpawn @ +0x438 & WaitingForAiAlive @ +0x4D8)
// - ServerRaceGameModeImmediateLauncherEntity vtable: 0x141633AD0 ('Gameplay/GameModes/RaceGameModeForHotPursuitRacer')
//   (slot[0]=0x140B7B3B0, vt[+0x110] @ 0x141633BE0 = 0x140B77DA0 onAiSpawnFailed,
//    vt[+0x120] @ 0x141633BF0 = 0x140B779B0 onAiSpawnSucceeded)
// - AI spawner listeners registered in [spawner+0x320] across all 16 HP launchers (with [listener+0x10] == spawner):
//   * ServerAiWaypointRaceGameModeLauncherEntity+0x38 vtable: 0x1416241F0
//     (vt[+0x00]=0x140B1E2C0 canSpawnAi, vt[+0x08]=0x140B277F0 doSpawnAi — rejects esi==1 && eax==0 when Heat-4 AI budget is full)
//   * ServerAiHotPursuitRacerGameModeLauncherEntity+0x38 vtable: 0x141628210
//     (vt[+0x00]=0x140B3BF90 canSpawnAi, vt[+0x08]=0x140759840)
// - ServerRaceGameModeEntity vtable: 0x141633580
//   (slot[0]=0x140B7B3A0, vt[+0x200] @ 0x141633780 = 0x140B84AA0 initFromLaunchInfo — guard +0x640 against 0.0f/0.0f -NaN)
// - Empty participant-vector fallback inside spawner::launchGameMode (0x140B7D080..0x140B7E0F1):
//   window 0x140B7DE08..0x140B7DE2D (37B), mid-hook @ 0x140B7DE12 -> proceed to 0x140B7DE21 (0x140B6ED20)
constexpr uintptr_t kVtableHpLauncher                        = 0x14162F9C0ULL;
constexpr uintptr_t kVtableSlotHpOnLaunchMsg                 = 0x14162FAA0ULL;
constexpr uintptr_t kVtableSlotHpEnterWaitingForAiSpawn      = 0x14162FAE8ULL;
constexpr uintptr_t kExpectedHpGetType                       = 0x140B611D0ULL;
constexpr uintptr_t kExpectedHpOnLaunchMsg                   = 0x140B658B0ULL;
constexpr uintptr_t kExpectedHpEnterWaitingForAiSpawn        = 0x140B68CE0ULL;

constexpr uintptr_t kVtableHpSpawnerListener                 = 0x14162FB90ULL;
constexpr uintptr_t kVtableSlotHpListenerAbort               = 0x14162FBC0ULL;
constexpr uintptr_t kVtableSlotHpListenerAiReady             = 0x14162FBC8ULL;
constexpr uintptr_t kExpectedHpListenerApprove               = 0x140759840ULL;
constexpr uintptr_t kExpectedHpListenerAbort                 = 0x140B64E10ULL;
constexpr uintptr_t kExpectedHpListenerAiReady             = 0x140B636D0ULL;

constexpr uintptr_t kVtableCopSpawner                        = 0x141633AD0ULL;
constexpr uintptr_t kVtableSlotSpawnerOnAiSpawnFailed        = 0x141633BE0ULL;
constexpr uintptr_t kVtableSlotSpawnerOnAiSpawnSucceeded     = 0x141633BF0ULL;
constexpr uintptr_t kExpectedCopSpawnerGetType               = 0x140B7B3B0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnFailed              = 0x140B77DA0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnFailedEnd           = 0x140B781BAULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnSucceeded           = 0x140B779B0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnSucceededEnd        = 0x140B77B5AULL;
constexpr uintptr_t kAddrSpawnerWaitingForAiAlive            = 0x140B7A440ULL;
constexpr uintptr_t kAddrSpawnerWaitingForAiAliveEnd         = 0x140B7A587ULL;
constexpr uintptr_t kAddrSpawnerLaunchGameMode               = 0x140B7D080ULL;
constexpr uintptr_t kAddrSpawnerLaunchGameModeEnd            = 0x140B7E0F1ULL;

constexpr uintptr_t kVtableAiWaypointRacerListener           = 0x1416241F0ULL;
constexpr uintptr_t kVtableSlotAiRacerCanSpawn               = 0x1416241F0ULL;
constexpr uintptr_t kVtableSlotAiRacerDoSpawn                = 0x1416241F8ULL;
constexpr uintptr_t kAddrAiRacerCanSpawn                     = 0x140B1E2C0ULL;
constexpr uintptr_t kAddrAiRacerCanSpawnPdataEnd             = 0x140B1E330ULL;
constexpr uintptr_t kAddrAiRacerDoSpawn                      = 0x140B277F0ULL;
constexpr uintptr_t kAddrAiRacerDoSpawnEnd                   = 0x140B27A6FULL;

// ServerAiHotPursuitRacerGameModeLauncherEntity+0x38 AI-cop spawner listener (distinct from ServerAiHotPursuitGameModeLauncherEntity+0x38 at 0x141627F68)
constexpr uintptr_t kVtableAiHpCopListener                   = 0x141628210ULL;
constexpr uintptr_t kVtableSlotAiHpCopCanSpawn               = 0x141628210ULL;
constexpr uintptr_t kVtableSlotAiHpCopDoSpawn                = 0x141628218ULL;
constexpr uintptr_t kAddrAiHpCopCanSpawn                     = 0x140B3BF90ULL;
constexpr uintptr_t kAddrAiHpCopCanSpawnPdataEnd             = 0x140B3BFBEULL;

constexpr uintptr_t kVtableRaceGameMode                      = 0x141633580ULL;
constexpr uintptr_t kVtableSlotRaceGameModeInit              = 0x141633780ULL;
constexpr uintptr_t kExpectedRaceGameModeGetType             = 0x140B7B3A0ULL;
constexpr uintptr_t kAddrRaceGameModeInit                    = 0x140B84AA0ULL;
constexpr uintptr_t kAddrRaceGameModeInitEnd                 = 0x140B84CFDULL;

constexpr uintptr_t kAddrSpawnerEmptyCopWindow               = 0x140B7DE08ULL;
constexpr uintptr_t kAddrSpawnerEmptyCopMidHook              = 0x140B7DE12ULL;
constexpr uintptr_t kAddrSpawnerCreateCopGameMode            = 0x140B7DE21ULL;

constexpr uintptr_t kAddrStateMachineGetCurrent              = 0x1400A2EE0ULL;
constexpr uintptr_t kAddrStateMachineTransition              = 0x140A706B0ULL;
constexpr uintptr_t kAddrGetWorldSimTime                     = 0x140AFA760ULL;
constexpr uintptr_t kAddrSpawnerStartCountdownTimer          = 0x140B89490ULL;

using FnSpawnerOnAiSpawnFailed    = void(__fastcall*)(void* spawner);
using FnSpawnerOnAiSpawnSucceeded = void(__fastcall*)(void* spawner, void* spawnedAiVec);
using FnSpawnerListenerSpawnHook  = bool(__fastcall*)(void* listener, void* pendingPlayersSet, void* leaderPlayer);
using FnRaceGameModeInit          = void(__fastcall*)(void* raceGameMode, void* launchInfo);
using FnStateMachineGetCurrent    = uintptr_t(__fastcall*)(uintptr_t stateMachineAddr);
using FnStateMachineTransition    = void(__fastcall*)(uintptr_t stateMachineAddr, uintptr_t targetStateAddr);
using FnGetWorldSimTime           = double*(__fastcall*)(uintptr_t worldAddr, double* outSimSeconds);
// Verified @ 0x140B7A55A (`mov rdx, [rsp+0x58]`) & 0x140B89490 (`mov [rsp+0x10], rdx; ... addsd xmm0, [rsp+0x58]`):
// fb::Time (8-byte struct wrapping double) is passed by value in RDX, NOT XMM1!
using FnSpawnerStartCountdown     = void(__fastcall*)(void* spawner, uint64_t simTimeBits);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_hpSpawnerEmptyCopHook{};
std::atomic<FnSpawnerOnAiSpawnFailed>    g_origSpawnerOnAiSpawnFailed{nullptr};
std::atomic<FnSpawnerOnAiSpawnSucceeded> g_origSpawnerOnAiSpawnSucceeded{nullptr};
std::atomic<FnSpawnerListenerSpawnHook>  g_origAiWaypointRacerCanSpawn{nullptr};
std::atomic<FnSpawnerListenerSpawnHook>  g_origAiWaypointRacerDoSpawn{nullptr};
std::atomic<FnSpawnerListenerSpawnHook>  g_origAiHpCopCanSpawn{nullptr};
std::atomic<FnRaceGameModeInit>          g_origRaceGameModeInit{nullptr};
std::atomic<bool>                        g_hooksInstalled{false};
std::atomic<uint32_t>                    g_activeHookCalls{0};
alignas(16) float           g_lastHpFallbackStartPos[4]      = {0.0f, 0.0f, 0.0f, 0.0f};

ru::seh::FaultSite g_resolveLauncherFault{"EventSpawnerFix::ResolveLauncher"};
ru::seh::FaultSite g_readListenerFault{"EventSpawnerFix::ReadListener"};
ru::seh::FaultSite g_captureStartPosFault{"EventSpawnerFix::CaptureStartPos"};
ru::seh::FaultSite g_sanitizeCentroidFault{"EventSpawnerFix::SanitizeCentroid"};
ru::seh::FaultSite g_waitOverrideFault{"EventSpawnerFix::WaitOverride"};
ru::seh::FaultSite g_advanceCountdownFault{"EventSpawnerFix::AdvanceCountdown"};

// Note on ServerHotPursuitRacerGameModeLauncherEntity::onLaunchMsg (0x140B658B0):
// Erasing the player from m_forwardPromptPlayers (+0x290, sentinel +0x298) at 0x140B65968..0x140B659A7
// BEFORE the server-side canShowPrompt re-check (0x140B659D0 -> vt[+0xF0] 0x140B61C10) is intentional
// HUD protocol tracking: the client already closed its local prompt before sending LaunchMsg, so if
// canShowPrompt transiently fails and returns early in WaitingForParticipants, clearing +0x298 allows
// WaitingForParticipants::update (0x140B6C040..0x140B6C343) to re-send the start prompt on the next
// tick rather than leaving a stationary player permanently promptless.

uintptr_t ResolveActiveHotPursuitLauncherFromSpawnerSeh(
    uintptr_t spawnerAddr,
    uintptr_t& outSpawnerCurState) noexcept {
    outSpawnerCurState = 0;
    if (!ru::seh::IsPlausibleUserPtr(spawnerAddr)) {
        return 0;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(spawnerAddr) != kVtableCopSpawner) {
            return 0;
        }
        const uintptr_t listBegin = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x320ULL);
        const uintptr_t listEnd   = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x328ULL);
        if (listBegin < 0x10000ULL || listEnd < listBegin ||
            ((listEnd - listBegin) % sizeof(uintptr_t)) != 0 ||
            (listEnd - listBegin) > (64ULL * sizeof(uintptr_t))) {
            return 0;
        }

        auto getCurState = reinterpret_cast<FnStateMachineGetCurrent>(kAddrStateMachineGetCurrent);
        for (uintptr_t cur = listBegin; cur < listEnd; cur += sizeof(uintptr_t)) {
            const uintptr_t listener = *reinterpret_cast<const uintptr_t*>(cur);
            if (listener < (0x10000ULL + 0x770ULL) || listener > 0x00007FFFFFFEFFFFULL) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(listener) != kVtableHpSpawnerListener) {
                continue;
            }
            const uintptr_t hpAddr = listener - 0x770ULL;
            if (*reinterpret_cast<const uintptr_t*>(hpAddr) != kVtableHpLauncher) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(hpAddr + 0x778ULL) != spawnerAddr) {
                continue;
            }

            // Probe entity layouts before invoking state-machine getters:
            // spawner+0x6D0 lies inside state k4 (StateMachineState::enterFn @ +0x8, object size 0x7E0);
            // hp+0x780 is activeGameMode (object size 0x788).
            (void)*reinterpret_cast<const volatile uint8_t*>(spawnerAddr + 0x6D0ULL);
            (void)*reinterpret_cast<const volatile uint8_t*>(hpAddr + 0x780ULL);

            // HP launcher is actively awaiting cop-spawner readiness iff its state machine (+0x380)
            // is in m_waitingForAiSpawnState (+0x438) or m_waitingForAiAliveState (+0x4D8).
            const uintptr_t hpState = getCurState(hpAddr + 0x380ULL);
            if (hpState != (hpAddr + 0x438ULL) && hpState != (hpAddr + 0x4D8ULL)) {
                continue;
            }

            outSpawnerCurState = getCurState(spawnerAddr + 0x430ULL);
            return hpAddr;
        }
        return 0;
    } __except (ru::seh::RecordFaultFilter(g_resolveLauncherFault, GetExceptionCode())) {
        outSpawnerCurState = 0;
        return 0;
    }
}

uintptr_t ReadSpawnerFromAiListenerSeh(uintptr_t listenerAddr, uintptr_t expectedVtable) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(listenerAddr)) {
        return 0;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(listenerAddr) != expectedVtable) {
            return 0;
        }
        // Verified @ 0x140B279F2 (`mov rcx, [r13 + 0x10]`) & across all 16 live HP launchers:
        // [listener + 0x10] holds the linked ServerRaceGameModeImmediateLauncherEntity*.
        return *reinterpret_cast<const uintptr_t*>(listenerAddr + 0x10ULL);
    } __except (ru::seh::RecordFaultFilter(g_readListenerFault, GetExceptionCode())) {
        return 0;
    }
}

void CaptureSpawnerFallbackStartPosSeh(uintptr_t spawnerAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(spawnerAddr)) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(spawnerAddr) != kVtableCopSpawner) {
            return;
        }
        // Verified @ 0x140B7CB75 (`movdqa xmmword ptr [rcx + 0x420], xmm0`):
        // [spawner + 0x420] stores the launching player's world position captured in 0x140B68D4A.
        const auto* pos = reinterpret_cast<const float*>(spawnerAddr + 0x420ULL);
        for (int i = 0; i < 3; ++i) {
            const float v              = pos[i];
            g_lastHpFallbackStartPos[i] = std::isfinite(v) ? v : 0.0f;
        }
        g_lastHpFallbackStartPos[3] = 0.0f;
    } __except (ru::seh::RecordFaultFilter(g_captureStartPosFault, GetExceptionCode())) {
    }
}

bool SanitizeRaceGameModeCentroidSeh(uintptr_t raceGmAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(raceGmAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(raceGmAddr) != kVtableRaceGameMode) {
            return false;
        }
        // Verified @ 0x140B84CBC..0x140B84CC7 (`divps xmm6, xmm1; movdqa [r14 + 0x640], xmm6`):
        // if 0 initial participants were passed to initFromLaunchInfo (0x140B84AA0), 0.0f / 0.0f
        // writes -NaN into +0x640, which is serialized raw via writeVec3 (0x140168380 @ 0x140B8687F).
        auto* centroid = reinterpret_cast<float*>(raceGmAddr + 0x640ULL);
        if (!std::isfinite(centroid[0]) || !std::isfinite(centroid[1]) || !std::isfinite(centroid[2])) {
            centroid[0] = g_lastHpFallbackStartPos[0];
            centroid[1] = g_lastHpFallbackStartPos[1];
            centroid[2] = g_lastHpFallbackStartPos[2];
            centroid[3] = 0.0f;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_sanitizeCentroidFault, GetExceptionCode())) {
        return false;
    }
}

bool ApplySpawnerFreeRoamWaitOverrideSeh(uintptr_t spawnerAddr, bool& outSpawnedEmpty) noexcept {
    outSpawnedEmpty = false;
    __try {
        // Allow WaitingForAiAliveState::update (0x140B7A551: cmp byte ptr [rsi+0x405], 0) to
        // advance after the 3.0s spawn window even if Heat-4 pursuit aggroed spawned AI cops
        // out of FreeRoam (player+0x4F8), avoiding the 15.0s deadline (+0x3F8) abort @ 0x140B7A488.
        *reinterpret_cast<uint8_t*>(spawnerAddr + 0x405ULL) = 1u;

        // m_spawnedAiPlayers RB-tree sentinel is at +0x2F8 and begin node is at +0x300
        // (verified @ 0x140B7A499: mov rbx, [rsi+0x300]; lea rbp, [rsi+0x2f8]; cmp rbx, rbp).
        const bool empty = (*reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x300ULL) ==
                            (spawnerAddr + 0x2F8ULL));
        if (empty) {
            // Fast-forward the 3.0s minimum wait when 0 new AI vehicles were spawned (full Heat-4 AI budget).
            double& minReadyTime = *reinterpret_cast<double*>(spawnerAddr + 0x3F0ULL);
            minReadyTime -= 3.0;
        }
        outSpawnedEmpty = empty;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_waitOverrideFault, GetExceptionCode())) {
        return false;
    }
}

bool AdvanceSpawnerToCountdownSeh(void* spawner, uintptr_t spawnerAddr) noexcept {
    __try {
        const uintptr_t worldAddr = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x1C0ULL);
        if (!ru::seh::IsPlausibleUserPtr(worldAddr)) {
            return false;
        }
        auto getWorldSimTime     = reinterpret_cast<FnGetWorldSimTime>(kAddrGetWorldSimTime);
        auto startCountdownTimer = reinterpret_cast<FnSpawnerStartCountdown>(kAddrSpawnerStartCountdownTimer);
        auto transitionState     = reinterpret_cast<FnStateMachineTransition>(kAddrStateMachineTransition);

        double nowSeconds = 0.0;
        getWorldSimTime(worldAddr, &nowSeconds);
        uint64_t nowBits = 0;
        std::memcpy(&nowBits, &nowSeconds, sizeof(nowBits));

        // Exact sequence from 0x140B7A55A..0x140B7A575 (fb::Time passed in RDX):
        startCountdownTimer(spawner, nowBits);
        transitionState(spawnerAddr + 0x430ULL, spawnerAddr + 0x628ULL);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_advanceCountdownFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_SpawnerOnAiSpawnSucceeded(void* spawner, void* spawnedAiVec) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (const FnSpawnerOnAiSpawnSucceeded orig = g_origSpawnerOnAiSpawnSucceeded.load(std::memory_order_acquire)) {
        orig(spawner, spawnedAiVec);
    }

    const auto spawnerAddr = reinterpret_cast<uintptr_t>(spawner);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0) {
        CaptureSpawnerFallbackStartPosSeh(spawnerAddr);
        bool spawnedEmpty = false;
        if (ApplySpawnerFreeRoamWaitOverrideSeh(spawnerAddr, spawnedEmpty)) {
            log::Info(
                "HotPursuitFix: armed FreeRoam-independent AI wait on spawner 0x%llX for HP launcher 0x%llX (spawnedAiEmpty=%d).",
                static_cast<unsigned long long>(spawnerAddr),
                static_cast<unsigned long long>(hpAddr),
                spawnedEmpty ? 1 : 0);
        }
    }
}

void __fastcall Hooked_SpawnerOnAiSpawnFailed(void* spawner) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const auto spawnerAddr = reinterpret_cast<uintptr_t>(spawner);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);

    const FnSpawnerOnAiSpawnSucceeded origSucceeded = g_origSpawnerOnAiSpawnSucceeded.load(std::memory_order_acquire);
    if (hpAddr != 0 && origSucceeded != nullptr) {
        // Gate A (async fallback): AI budget / slot reclamation (ServerAiDirectorEntity ->
        // ServerWorldInstancingEntity 0x140B509D0) rejected spawn in WaitingForAiSpawnState (+0x4E8)
        // due to full Heat-4 ambient cop AI budget -> promote cleanly via empty-vector onAiSpawnSucceeded
        // so HP transitions WaitingForAiSpawn (+0x438) -> WaitingForAiAlive (+0x4D8) -> Countdown (+0x578).
        if (spawnerState == (spawnerAddr + 0x4E8ULL)) {
            CaptureSpawnerFallbackStartPosSeh(spawnerAddr);
            uintptr_t emptyAiVec[4] = {0, 0, 0, 0};
            origSucceeded(spawner, emptyAiVec);
            bool spawnedEmpty = false;
            ApplySpawnerFreeRoamWaitOverrideSeh(spawnerAddr, spawnedEmpty);
            log::Info(
                "HotPursuitFix: bypassed AI-budget spawn failure in WaitingForAiSpawnState (HP=0x%llX, spawner=0x%llX).",
                static_cast<unsigned long long>(hpAddr),
                static_cast<unsigned long long>(spawnerAddr));
            return;
        }

        // Gate B fallback: WaitingForAiAliveState (+0x588) 15.0s timeout @ 0x140B7A488 -> advance to Countdown (+0x628).
        if (spawnerState == (spawnerAddr + 0x588ULL) && AdvanceSpawnerToCountdownSeh(spawner, spawnerAddr)) {
            log::Info(
                "HotPursuitFix: advanced spawner 0x%llX past WaitingForAiAlive timeout for HP launcher 0x%llX.",
                static_cast<unsigned long long>(spawnerAddr),
                static_cast<unsigned long long>(hpAddr));
            return;
        }
    }

    if (const FnSpawnerOnAiSpawnFailed origFailed = g_origSpawnerOnAiSpawnFailed.load(std::memory_order_acquire)) {
        origFailed(spawner);
    }
}

bool __fastcall Hooked_AiWaypointRacerCanSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const FnSpawnerListenerSpawnHook origCan = g_origAiWaypointRacerCanSpawn.load(std::memory_order_acquire);
    const bool ok = origCan ? origCan(listener, pendingPlayersSet, leaderPlayer) : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiWaypointRacerListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL)) {
        log::Info(
            "HotPursuitFix: overrode singleplayer AI-racer pre-check veto under full AI budget (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

bool __fastcall Hooked_AiHpCopCanSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const FnSpawnerListenerSpawnHook origCan = g_origAiHpCopCanSpawn.load(std::memory_order_acquire);
    const bool ok = origCan ? origCan(listener, pendingPlayersSet, leaderPlayer) : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiHpCopListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL)) {
        log::Info(
            "HotPursuitFix: overrode HP AI-cop pre-check veto under full AI budget (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

bool __fastcall Hooked_AiWaypointRacerDoSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const FnSpawnerListenerSpawnHook origDo = g_origAiWaypointRacerDoSpawn.load(std::memory_order_acquire);
    const bool ok = origDo ? origDo(listener, pendingPlayersSet, leaderPlayer) : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiWaypointRacerListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL) &&
        g_origSpawnerOnAiSpawnSucceeded.load(std::memory_order_acquire) != nullptr) {
        // Mirror Frostbite's multiplayer 0-AI-slot path @ 0x140B27978..0x140B27A03 so 0x140B7CB30
        // creates [spawner+0x3B0] via fb::spawnAiGroupEntity (0x140B58790) and returns true to
        // 0x140B7A735, registering the human Racer in spawner->m_pendingPlayers (+0x2C0, lea @
        // 0x140B7A794, insert @ 0x140B7A7A9) instead of launching with 0 participants!
        uintptr_t emptyAiVec[4] = {0, 0, 0, 0};
        Hooked_SpawnerOnAiSpawnSucceeded(reinterpret_cast<void*>(spawnerAddr), emptyAiVec);
        log::Info(
            "HotPursuitFix: promoted synchronous 0-slot AI-racer spawn to solo HP launch (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

void __fastcall Hooked_RaceGameModeInitFromLaunchInfo(void* raceGameMode, void* launchInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (const FnRaceGameModeInit origInit = g_origRaceGameModeInit.load(std::memory_order_acquire)) {
        origInit(raceGameMode, launchInfo);
    }
    if (SanitizeRaceGameModeCentroidSeh(reinterpret_cast<uintptr_t>(raceGameMode))) {
        log::Warn(
            "HotPursuitFix: sanitized non-finite start centroid on ServerRaceGameModeEntity 0x%llX.",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(raceGameMode)));
    }
}

void OnHpSpawnerEmptyCopList(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(ctx.r13, spawnerState);
    if (hpAddr == 0) {
        return;
    }

    // Gate C: 0 participants in 0x140B7D080 @ 0x140B7DE12. Capture [spawner+0x420] for centroid fallback
    // and redirect to 0x140B7DE21 (fb::findFirstClearBit(&[r13+0x3C0]) -> createGameMode 0x140B6ED20;
    // registers ebx=1 & r13=spawner match 0x140B7DE10: jne 0x140B7DE21).
    CaptureSpawnerFallbackStartPosSeh(ctx.r13);
    ctx.rip = kAddrSpawnerCreateCopGameMode;
    log::Info(
        "HotPursuitFix: proceeding with Hot Pursuit launch (HP=0x%llX, spawner=0x%llX) with 0 initial AI participants; ambient pursuit & LateJoin active.",
        static_cast<unsigned long long>(hpAddr),
        static_cast<unsigned long long>(ctx.r13));
}

} // namespace

void InstallEventSpawnerFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        log::Warn("HotPursuitFix: host executable is not NFS14.exe v1.4.0.0 x64; skipping hook.");
        return;
    }

    if (g_hooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    if (!ru::hooks::VerifyFunctionPdata(kAddrSpawnerOnAiSpawnSucceeded, kAddrSpawnerOnAiSpawnSucceededEnd, "HotPursuitFix::OnAiSpawnSucceeded", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrSpawnerOnAiSpawnFailed, kAddrSpawnerOnAiSpawnFailedEnd, "HotPursuitFix::OnAiSpawnFailed", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrSpawnerWaitingForAiAlive, kAddrSpawnerWaitingForAiAliveEnd, "HotPursuitFix::WaitingForAiAlive", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrSpawnerLaunchGameMode, kAddrSpawnerLaunchGameModeEnd, "HotPursuitFix::LaunchGameMode", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAiRacerCanSpawn, kAddrAiRacerCanSpawnPdataEnd, "HotPursuitFix::AiRacerCanSpawn", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAiRacerDoSpawn, kAddrAiRacerDoSpawnEnd, "HotPursuitFix::AiRacerDoSpawn", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAiHpCopCanSpawn, kAddrAiHpCopCanSpawnPdataEnd, "HotPursuitFix::AiHpCopCanSpawn", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRaceGameModeInit, kAddrRaceGameModeInitEnd, "HotPursuitFix::RaceGameModeInit", true)) {
        log::Warn("HotPursuitFix: .pdata RUNTIME_FUNCTION bounds mismatch on spawner/listener methods; skipping hook.");
        return;
    }

    // 37-byte verified code window @ 0x140B7DE08..0x140B7DE2D inside spawner::launchGameMode (0x140B7D080):
    //   0x140B7DE08: 48 8B 45 98             mov rax, qword ptr [rbp - 0x68]
    //   0x140B7DE0C: 48 39 45 90             cmp qword ptr [rbp - 0x70], rax
    //   0x140B7DE10: 75 0F                   jne 0x140B7DE21
    //   0x140B7DE12: 49 8B 45 00             mov rax, qword ptr [r13]
    //   0x140B7DE16: 49 8B CD (or 4C 89 E9)  mov rcx, r13
    //   0x140B7DE19: FF 90 10 01 00 00       call qword ptr [rax + 0x110]
    //   0x140B7DE1F: EB 61                   jmp 0x140B7DE82
    //   0x140B7DE21: 49 8D 8D C0 03 00 00    lea rcx, [r13 + 0x3C0]
    //   0x140B7DE28: E8 53 15 5F FF          call 0x14016F380
    static constexpr uint8_t kExpectedEmptyCopPrefix[14] = {
        0x48, 0x8B, 0x45, 0x98,
        0x48, 0x39, 0x45, 0x90,
        0x75, 0x0F,
        0x49, 0x8B, 0x45, 0x00,
    };
    static constexpr uint8_t kExpectedMovRcxR13Msvc[3] = {0x49, 0x8B, 0xCD};
    static constexpr uint8_t kExpectedMovRcxR13Alt[3]  = {0x4C, 0x89, 0xE9};
    static constexpr uint8_t kExpectedEmptyCopSuffix[20] = {
        0xFF, 0x90, 0x10, 0x01, 0x00, 0x00,
        0xEB, 0x61,
        0x49, 0x8D, 0x8D, 0xC0, 0x03, 0x00, 0x00,
        0xE8, 0x53, 0x15, 0x5F, 0xFF,
    };

    // Verified singleplayer AI-slot veto & RaceGameMode centroid signatures:
    //   0x140B1E3C7: cmp esi, 1; mov rsi, [rsp+0x70]; jne +4; test eax, eax; je +2; mov al, 1
    //   0x140B27918: cmp esi, 1; jne +0x5B; test eax, eax; jne +0x57
    //   0x140B84CBC: divps xmm6, xmm1; movdqa xmmword ptr [r14 + 0x640], xmm6
    static constexpr uintptr_t kAddrAiRacerCanSpawnCheck = 0x140B1E3C7ULL;
    static constexpr uint8_t kExpectedAiRacerCanSpawnCheck[16] = {
        0x83, 0xFE, 0x01,
        0x48, 0x8B, 0x74, 0x24, 0x70,
        0x75, 0x04,
        0x85, 0xC0,
        0x74, 0x02,
        0xB0, 0x01,
    };
    static constexpr uintptr_t kAddrAiRacerDoSpawnCheck = 0x140B27918ULL;
    static constexpr uint8_t kExpectedAiRacerDoSpawnCheck[9] = {
        0x83, 0xFE, 0x01,
        0x75, 0x5B,
        0x85, 0xC0,
        0x75, 0x57,
    };
    static constexpr uintptr_t kAddrRaceCentroidStore = 0x140B84CBCULL;
    static constexpr uint8_t kExpectedRaceCentroidStore[12] = {
        0x0F, 0x5E, 0xF1,
        0x66, 0x41, 0x0F, 0x7F, 0xB6, 0x40, 0x06, 0x00, 0x00,
    };

    if (!mem::IsMemoryReadable(kVtableHpLauncher, 0x130) ||
        !mem::IsMemoryReadable(kVtableHpSpawnerListener, 0x40) ||
        !mem::IsMemoryReadable(kVtableCopSpawner, 0x128) ||
        !mem::IsMemoryReadable(kVtableAiWaypointRacerListener, 0x10) ||
        !mem::IsMemoryReadable(kVtableAiHpCopListener, 0x10) ||
        !mem::IsMemoryReadable(kVtableRaceGameMode, 0x208) ||
        !mem::IsMemoryReadable(kAddrSpawnerEmptyCopWindow, 37) ||
        !mem::IsMemoryReadable(kAddrAiRacerCanSpawnCheck, sizeof(kExpectedAiRacerCanSpawnCheck)) ||
        !mem::IsMemoryReadable(kAddrAiRacerDoSpawnCheck, sizeof(kExpectedAiRacerDoSpawnCheck)) ||
        !mem::IsMemoryReadable(kAddrRaceCentroidStore, sizeof(kExpectedRaceCentroidStore))) {
        log::Warn("HotPursuitFix: vtable or code window is not readable; skipping hook.");
        return;
    }

    if (*reinterpret_cast<const uintptr_t*>(kVtableHpLauncher) != kExpectedHpGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpOnLaunchMsg) != kExpectedHpOnLaunchMsg ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpEnterWaitingForAiSpawn) != kExpectedHpEnterWaitingForAiSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableHpSpawnerListener) != kExpectedHpListenerApprove ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpListenerAbort) != kExpectedHpListenerAbort ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpListenerAiReady) != kExpectedHpListenerAiReady ||
        *reinterpret_cast<const uintptr_t*>(kVtableCopSpawner) != kExpectedCopSpawnerGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotSpawnerOnAiSpawnFailed) != kAddrSpawnerOnAiSpawnFailed ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotSpawnerOnAiSpawnSucceeded) != kAddrSpawnerOnAiSpawnSucceeded ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiRacerCanSpawn) != kAddrAiRacerCanSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiRacerDoSpawn) != kAddrAiRacerDoSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiHpCopCanSpawn) != kAddrAiHpCopCanSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiHpCopDoSpawn) != kExpectedHpListenerApprove ||
        *reinterpret_cast<const uintptr_t*>(kVtableRaceGameMode) != kExpectedRaceGameModeGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceGameModeInit) != kAddrRaceGameModeInit) {
        log::Warn("HotPursuitFix: Hot Pursuit launcher, spawner, listener, or game-mode vtable signature mismatch; skipping hook.");
        return;
    }

    const auto* windowBytes = reinterpret_cast<const uint8_t*>(kAddrSpawnerEmptyCopWindow);
    const bool movRcxR13Match =
        (std::memcmp(windowBytes + 14, kExpectedMovRcxR13Msvc, sizeof(kExpectedMovRcxR13Msvc)) == 0) ||
        (std::memcmp(windowBytes + 14, kExpectedMovRcxR13Alt, sizeof(kExpectedMovRcxR13Alt)) == 0);
    if (std::memcmp(windowBytes, kExpectedEmptyCopPrefix, sizeof(kExpectedEmptyCopPrefix)) != 0 ||
        !movRcxR13Match ||
        std::memcmp(windowBytes + 17, kExpectedEmptyCopSuffix, sizeof(kExpectedEmptyCopSuffix)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrAiRacerCanSpawnCheck),
            kExpectedAiRacerCanSpawnCheck,
            sizeof(kExpectedAiRacerCanSpawnCheck)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrAiRacerDoSpawnCheck),
            kExpectedAiRacerDoSpawnCheck,
            sizeof(kExpectedAiRacerDoSpawnCheck)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRaceCentroidStore),
            kExpectedRaceCentroidStore,
            sizeof(kExpectedRaceCentroidStore)) != 0) {
        log::Warn("HotPursuitFix: target instruction signature mismatch; skipping hook.");
        return;
    }

    void* origSpawnOk   = *reinterpret_cast<void* const*>(kVtableSlotSpawnerOnAiSpawnSucceeded);
    void* origSpawnFail = *reinterpret_cast<void* const*>(kVtableSlotSpawnerOnAiSpawnFailed);
    void* origRacerCan  = *reinterpret_cast<void* const*>(kVtableSlotAiRacerCanSpawn);
    void* origRacerDo   = *reinterpret_cast<void* const*>(kVtableSlotAiRacerDoSpawn);
    void* origHpCopCan  = *reinterpret_cast<void* const*>(kVtableSlotAiHpCopCanSpawn);
    void* origRaceInit  = *reinterpret_cast<void* const*>(kVtableSlotRaceGameModeInit);

    // Pre-populate original pointers before publishing vtable entries so concurrent calls never see nullptr.
    g_origSpawnerOnAiSpawnSucceeded.store(reinterpret_cast<FnSpawnerOnAiSpawnSucceeded>(origSpawnOk), std::memory_order_release);
    g_origSpawnerOnAiSpawnFailed.store(reinterpret_cast<FnSpawnerOnAiSpawnFailed>(origSpawnFail), std::memory_order_release);
    g_origAiWaypointRacerCanSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerCan), std::memory_order_release);
    g_origAiWaypointRacerDoSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerDo), std::memory_order_release);
    g_origAiHpCopCanSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origHpCopCan), std::memory_order_release);
    g_origRaceGameModeInit.store(reinterpret_cast<FnRaceGameModeInit>(origRaceInit), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMid(g_hpSpawnerEmptyCopHook, kAddrSpawnerEmptyCopMidHook, &OnHpSpawnerEmptyCopList, "HotPursuitFix::EmptyCopList") ||
        !tx.AddVtablePatch(kVtableSlotSpawnerOnAiSpawnSucceeded, reinterpret_cast<void*>(&Hooked_SpawnerOnAiSpawnSucceeded), &origSpawnOk, "HotPursuitFix::vtSpawnOk") ||
        !tx.AddVtablePatch(kVtableSlotSpawnerOnAiSpawnFailed, reinterpret_cast<void*>(&Hooked_SpawnerOnAiSpawnFailed), &origSpawnFail, "HotPursuitFix::vtSpawnFail") ||
        !tx.AddVtablePatch(kVtableSlotAiRacerCanSpawn, reinterpret_cast<void*>(&Hooked_AiWaypointRacerCanSpawn), &origRacerCan, "HotPursuitFix::vtRacerCan") ||
        !tx.AddVtablePatch(kVtableSlotAiRacerDoSpawn, reinterpret_cast<void*>(&Hooked_AiWaypointRacerDoSpawn), &origRacerDo, "HotPursuitFix::vtRacerDo") ||
        !tx.AddVtablePatch(kVtableSlotAiHpCopCanSpawn, reinterpret_cast<void*>(&Hooked_AiHpCopCanSpawn), &origHpCopCan, "HotPursuitFix::vtHpCopCan") ||
        !tx.AddVtablePatch(kVtableSlotRaceGameModeInit, reinterpret_cast<void*>(&Hooked_RaceGameModeInitFromLaunchInfo), &origRaceInit, "HotPursuitFix::vtRaceInit")) {
        tx.Rollback();
        g_origSpawnerOnAiSpawnSucceeded.store(nullptr, std::memory_order_release);
        g_origSpawnerOnAiSpawnFailed.store(nullptr, std::memory_order_release);
        g_origAiWaypointRacerCanSpawn.store(nullptr, std::memory_order_release);
        g_origAiWaypointRacerDoSpawn.store(nullptr, std::memory_order_release);
        g_origAiHpCopCanSpawn.store(nullptr, std::memory_order_release);
        g_origRaceGameModeInit.store(nullptr, std::memory_order_release);
        return;
    }

    tx.Commit();

    g_origSpawnerOnAiSpawnSucceeded.store(reinterpret_cast<FnSpawnerOnAiSpawnSucceeded>(origSpawnOk), std::memory_order_release);
    g_origSpawnerOnAiSpawnFailed.store(reinterpret_cast<FnSpawnerOnAiSpawnFailed>(origSpawnFail), std::memory_order_release);
    g_origAiWaypointRacerCanSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerCan), std::memory_order_release);
    g_origAiWaypointRacerDoSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerDo), std::memory_order_release);
    g_origAiHpCopCanSpawn.store(reinterpret_cast<FnSpawnerListenerSpawnHook>(origHpCopCan), std::memory_order_release);
    g_origRaceGameModeInit.store(reinterpret_cast<FnRaceGameModeInit>(origRaceInit), std::memory_order_release);
    g_hooksInstalled.store(true, std::memory_order_release);

    log::Info(
        "HotPursuitFix: armed Hot Pursuit launcher hooks (vtSpawnOk=0x%llX, vtSpawnFail=0x%llX, vtRacerAi=0x%llX/0x%llX, vtCopAi=0x%llX, vtRaceInit=0x%llX, emptyCopMid=0x%llX -> 0x%llX).",
        static_cast<unsigned long long>(kVtableSlotSpawnerOnAiSpawnSucceeded),
        static_cast<unsigned long long>(kVtableSlotSpawnerOnAiSpawnFailed),
        static_cast<unsigned long long>(kVtableSlotAiRacerCanSpawn),
        static_cast<unsigned long long>(kVtableSlotAiRacerDoSpawn),
        static_cast<unsigned long long>(kVtableSlotAiHpCopCanSpawn),
        static_cast<unsigned long long>(kVtableSlotRaceGameModeInit),
        static_cast<unsigned long long>(kAddrSpawnerEmptyCopMidHook),
        static_cast<unsigned long long>(kAddrSpawnerCreateCopGameMode));
}

void ShutdownEventSpawnerFix() {
    if (!g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_hpSpawnerEmptyCopHook) {
        g_hpSpawnerEmptyCopHook->disable();
    }
    if (const auto orig = g_origRaceGameModeInit.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotRaceGameModeInit, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origAiHpCopCanSpawn.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotAiHpCopCanSpawn, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origAiWaypointRacerDoSpawn.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotAiRacerDoSpawn, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origAiWaypointRacerCanSpawn.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotAiRacerCanSpawn, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origSpawnerOnAiSpawnFailed.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotSpawnerOnAiSpawnFailed, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origSpawnerOnAiSpawnSucceeded.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotSpawnerOnAiSpawnSucceeded, reinterpret_cast<void*>(orig), nullptr);
    }

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        g_hpSpawnerEmptyCopHook->reset();
        g_origRaceGameModeInit.store(nullptr, std::memory_order_release);
        g_origAiHpCopCanSpawn.store(nullptr, std::memory_order_release);
        g_origAiWaypointRacerDoSpawn.store(nullptr, std::memory_order_release);
        g_origAiWaypointRacerCanSpawn.store(nullptr, std::memory_order_release);
        g_origSpawnerOnAiSpawnFailed.store(nullptr, std::memory_order_release);
        g_origSpawnerOnAiSpawnSucceeded.store(nullptr, std::memory_order_release);
    } else {
        log::Warn("HotPursuitFix: active calls did not drain during shutdown; retaining hook trampolines.");
    }
}

} // namespace ru::gameplay
