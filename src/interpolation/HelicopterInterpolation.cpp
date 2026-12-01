// SPDX-License-Identifier: MIT
#include "interpolation/HelicopterInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ru::interp {

namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Vtables, Addresses, Bounds & Prologues
// ============================================================================

constexpr uintptr_t kExeBase = 0x140000000ULL;

// Discovered & verified primary vtables
constexpr uintptr_t kVtableProjectileEntity = 0x141521110ULL; // fb::ClientVehicleWeaponProjectileEntity
constexpr uintptr_t kVtableAttackHeliEntity = 0x1415553B0ULL; // fb::ClientAttackHeliEntity

// Expected shared base methods
constexpr uintptr_t kFnReturnFalse                    = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue                     = 0x140759840ULL;
constexpr uintptr_t kFnEntityBase21                   = 0x14021DF50ULL;
constexpr uintptr_t kFnSpatialGetTransform            = 0x14044DB10ULL; // slot[23]: void getTransform(LinearTransform& out) (67B leaf)
constexpr uintptr_t kFnSpatialSetTransform            = 0x1403B15C0ULL; // slot[24]: void setTransform(const LinearTransform&) -> notifyPhysics=1
constexpr uintptr_t kFnProjOnTransformChanged         = 0x14077F430ULL; // slot[25]: void onTransformChanged(const LinearTransform&, bool)
constexpr uintptr_t kFnCompSetTransformImpl           = 0x1403B4880ULL; // void setTransformImpl(self, const LinearTransform&, bool notifyPhysics)
constexpr uintptr_t kFnCompSetTransformImplEnd        = 0x1403B4937ULL;
constexpr uintptr_t kFnPropNotify                     = 0x140150CB0ULL; // void PropNotify(void* propHandle, bool notifyFlag)
constexpr uintptr_t kFnPropNotifyEnd                  = 0x140150E4CULL;

// ClientVehicleWeaponProjectileEntity virtual methods
constexpr uintptr_t kAddrProjDtor                     = 0x140774E00ULL;
constexpr uintptr_t kAddrProjDtorEnd                  = 0x140774E2FULL;
constexpr uintptr_t kAddrProjOnDeinit                 = 0x1403AD820ULL;
constexpr uintptr_t kAddrProjOnDeinitEnd              = 0x1403AD875ULL;
constexpr uintptr_t kAddrProjPrePhysics               = 0x14077BEB0ULL; // leaf thunk `jmp 0x14077BEC0`
constexpr uintptr_t kAddrProjPostPhysics              = 0x14077B900ULL;
constexpr uintptr_t kAddrProjPostPhysicsEnd           = 0x14077B914ULL;
constexpr uintptr_t kAddrProjOnFrameInterp            = 0x1402BA9C0ULL;
constexpr uintptr_t kAddrProjOnFrameInterpEnd         = 0x1402BAA29ULL;

// ClientAttackHeliEntity virtual & updater methods
constexpr uintptr_t kAddrHeliDtor                     = 0x140881930ULL;
constexpr uintptr_t kAddrHeliDtorEnd                  = 0x14088195FULL;
constexpr uintptr_t kAddrHeliOnInit                   = 0x14088A0B0ULL;
constexpr uintptr_t kAddrHeliOnInitEnd                = 0x14088A2F9ULL;
constexpr uintptr_t kAddrHeliOnDeinit                 = 0x140889A20ULL;
constexpr uintptr_t kAddrHeliOnDeinitEnd              = 0x140889AA2ULL;
constexpr uintptr_t kAddrHeliUpdate                   = 0x14088D260ULL; // UpdatePass_PreSim (Pass 0)
constexpr uintptr_t kAddrHeliUpdateEnd                = 0x14088D2D7ULL;

// Vtable slot indices
constexpr size_t kSlotDeletingDtor                 = 8;  // +0x040
constexpr size_t kSlotOnInit                       = 14; // +0x070
constexpr size_t kSlotOnDeinit                     = 16; // +0x080
constexpr size_t kSlotEntityBase21                 = 21; // +0x0A8
constexpr size_t kSlotGetTransform                 = 23; // +0x0B8
constexpr size_t kSlotSetTransform                 = 24; // +0x0C0
constexpr size_t kSlotOnTransformChanged           = 25; // +0x0C8
constexpr size_t kSlotNeedPrePhysicsUpdate         = 31; // +0x0F8
constexpr size_t kSlotPrePhysicsUpdate             = 32; // +0x100
constexpr size_t kSlotNeedPostPhysicsUpdate        = 34; // +0x110
constexpr size_t kSlotPostPhysicsUpdate            = 35; // +0x118
constexpr size_t kSlotNeedFrameInterpolationUpdate = 40; // +0x140
constexpr size_t kSlotOnFrameInterpolationUpdate   = 41; // +0x148
constexpr size_t kMinProjVtableSlots               = 42;
constexpr size_t kMinHeliVtableSlots               = 17;

// ClientAttackHeliEntity verified struct offsets
constexpr size_t kOffHeliSpotlightTransform = 0x4E0ULL; // fb::LinearTransform (0x4E0..0x51F, world space)
constexpr size_t kOffHeliSpotlightOutProp   = 0x5B0ULL; // void* tagged output property handle
constexpr size_t kOffHeliProjectileWeakPtr  = 0x5E0ULL; // WeakPtr slot -> *(uintptr_t*)w - 8 == ClientVehicleWeaponProjectileEntity*

// Expected unpacked 16-byte function prologues
constexpr uint8_t kSigSpatialGetTransform[16] = {
    0x4C, 0x8B, 0x41, 0x38, 0x41, 0x0F, 0xB6, 0x48,
    0x0A, 0x41, 0x0F, 0xB6, 0x40, 0x09, 0x4C, 0x8D,
};
constexpr uint8_t kSigCompSetTransformImpl[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x60, 0x4C, 0x8B, 0x59, 0x38, 0x48, 0x8B,
};
constexpr uint8_t kSigProjDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};
constexpr uint8_t kSigProjOnDeinit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0x41, 0x18, 0x48, 0x8B, 0xFA,
};
constexpr uint8_t kSigProjPrePhysics[16] = {
    0xE9, 0x0B, 0x00, 0x00, 0x00, 0xCC, 0xCC, 0xCC,
    0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};
constexpr uint8_t kSigProjPostPhysics[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x48, 0x8D, 0x68,
    0x98, 0x48, 0x81, 0xEC, 0x58, 0x01, 0x00, 0x00,
};
constexpr uint8_t kSigProjOnFrameInterp[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigHeliDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};
constexpr uint8_t kSigHeliOnInit[16] = {
    0x40, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41,
    0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44,
};
constexpr uint8_t kSigHeliOnDeinit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigHeliUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57,
    0x48, 0x8D, 0xAC, 0x24, 0x60, 0xFF, 0xFF, 0xFF,
};
constexpr uint8_t kSigPropNotify[16] = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x8D, 0xAC, 0x24,
    0x80, 0xF0, 0xFF, 0xFF, 0xB8, 0x80, 0x10, 0x00,
};

// > 25m jump in a single 30 Hz physics tick (> 750 m/s) indicates spawn/recycle/teleport.
constexpr float kProjectileTeleportDistSq = 625.0f;

// ============================================================================
// State & Function Pointer Types
// ============================================================================

struct alignas(16) ProjectileInterpState {
    fb::LinearTransform currSimTransform{fb::LinearTransform::Identity};
    fb::Quat prevRot{};
    fb::Quat currRot{};
    fb::Vec3 prevPos{};
    fb::Vec3 currPos{};

    // Linked ClientAttackHeliEntity spotlight transform history (world space, [heli + 0x4E0])
    fb::Quat prevSpotRot{};
    fb::Quat currSpotRot{};
    fb::Vec3 prevSpotPos{};
    fb::Vec3 currSpotPos{};
    uint32_t spotTransWTag = 0;

    void*    linkedHeli       = nullptr;
    fb::uint lastTick         = 0;
    bool     initialized      = false;
    bool     hasSimTransform  = false;
    bool     visualApplied    = false;
    bool     spotInitialized  = false;
};

using DeletingDtorFn     = void*(__fastcall*)(void* self, uintptr_t flags);
using OnInitFn           = void(__fastcall*)(void* self, void* initInfo);
using OnDeinitFn         = void(__fastcall*)(void* self, void* deinitInfo);
using EntityUpdateFn     = void(__fastcall*)(void* self, const fb::EntityUpdateInfo& info);
using GetTransformOutFn  = void(__fastcall*)(const void* self, fb::LinearTransform& outTransform);
using SetTransformImplFn = void(__fastcall*)(void* self, const fb::LinearTransform& inTransform, bool notifyPhysics);
using PropNotifyFn       = void(__fastcall*)(void* propHandle, bool notifyFlag);

DeletingDtorFn g_origProjDtor        = nullptr;
OnDeinitFn     g_origProjOnDeinit    = nullptr;
EntityUpdateFn g_origProjPrePhysics  = nullptr;
EntityUpdateFn g_origProjPostPhysics = nullptr;
EntityUpdateFn g_origProjFrameInterp = nullptr;

DeletingDtorFn g_origHeliDtor        = nullptr;
OnInitFn       g_origHeliOnInit      = nullptr;
OnDeinitFn     g_origHeliOnDeinit    = nullptr;
EntityUpdateFn g_origHeliUpdate      = nullptr;

std::atomic<bool> g_installed{false};

ru::SideTable<void, ProjectileInterpState> g_projectileStates;

// Bidirectional active helicopter tracker (typically 0..2 live helicopters in the world)
SRWLOCK            g_heliLinkLock = SRWLOCK_INIT;
std::vector<void*> g_activeHelis;

struct HeliLinkPair {
    void* heli = nullptr;
    void* proj = nullptr;
};
std::vector<HeliLinkPair> g_heliLinks;

// ============================================================================
// Verification & SEH Helpers
// ============================================================================

constexpr bool IsValidUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

bool VerifyPdataFunctionBounds(uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(
        static_cast<DWORD64>(expectedBegin),
        &imageBase,
        nullptr);
    if (!rf || imageBase != kExeBase) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

bool VerifyBytes(uintptr_t addr, const uint8_t* expected, size_t size) noexcept {
    if (!ru::mem::IsMemoryReadable(addr, size)) {
        return false;
    }
    return std::memcmp(reinterpret_cast<const void*>(addr), expected, size) == 0;
}

// Resolves ClientAttackHeliEntity's linked ClientVehicleWeaponProjectileEntity* via WeakPtr at [heli + 0x5E0].
void* ResolveHeliProjectileWeakPtrSeh(void* heli) noexcept {
    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!IsValidUserPtr(heliAddr)) {
        return nullptr;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliProjectileWeakPtr);
        if (!IsValidUserPtr(weakSlot)) {
            return nullptr;
        }
        const uintptr_t token = *reinterpret_cast<const uintptr_t*>(weakSlot);
        if (!IsValidUserPtr(token) || token < 8ULL) {
            return nullptr;
        }
        const uintptr_t projAddr = token - 8ULL;
        if (!IsValidUserPtr(projAddr)) {
            return nullptr;
        }
        if (*reinterpret_cast<const uintptr_t*>(projAddr) != kVtableProjectileEntity) {
            return nullptr;
        }
        return reinterpret_cast<void*>(projAddr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool ReadHeliSpotlightTransformSeh(void* heli, fb::LinearTransform& outTransform) noexcept {
    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!IsValidUserPtr(heliAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        std::memcpy(&outTransform, reinterpret_cast<const void*>(heliAddr + kOffHeliSpotlightTransform), sizeof(fb::LinearTransform));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteHeliSpotlightOutPropSeh(
    void* heli,
    const fb::LinearTransform& transform,
    uintptr_t& outPropHandle,
    bool& outNotify) noexcept {
    outPropHandle = 0;
    outNotify     = false;

    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!IsValidUserPtr(heliAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightOutProp);
        if (!IsValidUserPtr(propHandle)) {
            return false;
        }
        const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
        const uintptr_t dstAddr = raw & ~3ULL;
        if (!IsValidUserPtr(dstAddr)) {
            return false;
        }
        *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
        std::memcpy(reinterpret_cast<void*>(dstAddr), &transform, sizeof(fb::LinearTransform));
        outPropHandle = propHandle;
        outNotify     = (((~raw) & 1ULL) != 0ULL);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outPropHandle = 0;
        outNotify     = false;
        return false;
    }
}

// ============================================================================
// Bidirectional Heli <-> Projectile Link Maintenance (Zero Dangling Pointers)
// ============================================================================

void RegisterActiveHeli(void* heli) {
    if (!heli) {
        return;
    }
    void* proj = ResolveHeliProjectileWeakPtrSeh(heli);

    AcquireSRWLockExclusive(&g_heliLinkLock);
    if (std::find(g_activeHelis.begin(), g_activeHelis.end(), heli) == g_activeHelis.end()) {
        g_activeHelis.push_back(heli);
    }
    if (proj) {
        bool updated = false;
        for (HeliLinkPair& pair : g_heliLinks) {
            if (pair.heli == heli) {
                pair.proj = proj;
                updated = true;
                break;
            }
        }
        if (!updated) {
            g_heliLinks.push_back(HeliLinkPair{heli, proj});
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (proj) {
        if (ProjectileInterpState* st = g_projectileStates.Find(proj)) {
            st->linkedHeli = heli;
        }
    }
}

void UnlinkHeli(void* heli) {
    if (!heli) {
        return;
    }

    void* oldProj = nullptr;
    AcquireSRWLockExclusive(&g_heliLinkLock);
    g_activeHelis.erase(std::remove(g_activeHelis.begin(), g_activeHelis.end(), heli), g_activeHelis.end());
    for (auto it = g_heliLinks.begin(); it != g_heliLinks.end();) {
        if (it->heli == heli) {
            oldProj = it->proj;
            it = g_heliLinks.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (oldProj) {
        if (ProjectileInterpState* st = g_projectileStates.Find(oldProj)) {
            if (st->linkedHeli == heli) {
                st->linkedHeli      = nullptr;
                st->spotInitialized = false;
            }
        }
    }
}

void UnlinkProjectile(void* proj) {
    if (!proj) {
        return;
    }
    AcquireSRWLockExclusive(&g_heliLinkLock);
    for (auto it = g_heliLinks.begin(); it != g_heliLinks.end();) {
        if (it->proj == proj) {
            it = g_heliLinks.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);
    g_projectileStates.Erase(proj);
}

void* FindOrBindHeliForProjectile(void* proj, ProjectileInterpState& st) {
    void* matchedHeli = nullptr;

    AcquireSRWLockExclusive(&g_heliLinkLock);
    // 1. Check existing verified link
    for (const HeliLinkPair& pair : g_heliLinks) {
        if (pair.proj == proj) {
            matchedHeli = pair.heli;
            break;
        }
    }
    // 2. If not linked yet, probe active helicopters (typically 0..2 entries) in case
    //    ClientAttackHeliEntity::onInit ran before the projectile weak-ptr was populated.
    if (!matchedHeli) {
        for (void* heli : g_activeHelis) {
            if (ResolveHeliProjectileWeakPtrSeh(heli) == proj) {
                matchedHeli = heli;
                bool updated = false;
                for (HeliLinkPair& pair : g_heliLinks) {
                    if (pair.heli == heli) {
                        pair.proj = proj;
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    g_heliLinks.push_back(HeliLinkPair{heli, proj});
                }
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (st.linkedHeli != matchedHeli) {
        st.linkedHeli      = matchedHeli;
        st.spotInitialized = false;
    }
    return matchedHeli;
}

bool IsHeliStillActive(void* heli) noexcept {
    if (!heli) {
        return false;
    }
    AcquireSRWLockShared(&g_heliLinkLock);
    const bool found = std::find(g_activeHelis.begin(), g_activeHelis.end(), heli) != g_activeHelis.end();
    ReleaseSRWLockShared(&g_heliLinkLock);
    return found;
}

// ============================================================================
// Physics-Isolated Spatial Transform & Spotlight Interpolation Helpers
// ============================================================================

inline void QuerySpatialTransform(const void* self, fb::LinearTransform& outTransform) {
    reinterpret_cast<GetTransformOutFn>(kFnSpatialGetTransform)(self, outTransform);
}

inline void SetTransformNoNotify(void* self, const fb::LinearTransform& inTransform) {
    // Calls ComponentEntity::setTransformImpl(self, inTransform, /*notifyPhysics=*/false) (0x1403B4880):
    // updates [this+0x38], child PartComponents (chassis, main/tail rotors, spotlight gimbal,
    // EffectComponent, heli_body_lightrig), Transform property, culling, and audio proxy while
    // skipping Havok physicsBody->vt[+0xA0] so 30 Hz simulation physics stay 100% untouched.
    reinterpret_cast<SetTransformImplFn>(kFnCompSetTransformImpl)(self, inTransform, false);
}

inline void RestoreSimTransformIfApplied(void* proj) {
    if (ProjectileInterpState* st = g_projectileStates.Find(proj)) {
        if (st->hasSimTransform && st->visualApplied) {
            SetTransformNoNotify(proj, st->currSimTransform);
            st->visualApplied = false;
        }
    }
}

void PublishInterpolatedSpotlight(const ProjectileInterpState& st, float t) {
    if (!st.spotInitialized || !st.linkedHeli || !IsHeliStillActive(st.linkedHeli)) {
        return;
    }

    const fb::Vec  interpPos = fb::VecLerp(st.prevSpotPos, st.currSpotPos, t);
    const fb::Quat interpRot = fb::slerp(st.prevSpotRot, st.currSpotRot, t);
    fb::LinearTransform interpSpot(interpRot, fb::Vec3(interpPos));
    interpSpot.trans.simdValue.m128_u32[3] = st.spotTransWTag;

    uintptr_t propHandle = 0;
    bool      notifyFlag = false;
    if (WriteHeliSpotlightOutPropSeh(st.linkedHeli, interpSpot, propHandle, notifyFlag) && propHandle != 0ULL) {
        reinterpret_cast<PropNotifyFn>(kFnPropNotify)(reinterpret_cast<void*>(propHandle), notifyFlag);
    }
}

void ApplyProjectileVisualInterpolation(void* self, ProjectileInterpState& st, float rawFactor) {
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec  interpPos = fb::VecLerp(st.prevPos, st.currPos, t);
    const fb::Quat interpRot = fb::slerp(st.prevRot, st.currRot, t);
    const fb::LinearTransform interpT(interpRot, fb::Vec3(interpPos));
    SetTransformNoNotify(self, interpT);
    st.visualApplied = true;

    PublishInterpolatedSpotlight(st, t);
}

// ============================================================================
// ClientVehicleWeaponProjectileEntity Vtable Hooks (0x141521110)
// ============================================================================

void* __fastcall hkProjDeletingDtor(void* self, uintptr_t flags) {
    UnlinkProjectile(self);
    return g_origProjDtor(self, flags);
}

void __fastcall hkProjOnDeinit(void* self, void* deinitInfo) {
    UnlinkProjectile(self);
    g_origProjOnDeinit(self, deinitInfo);
}

void __fastcall hkProjPrePhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Restore authoritative 30 Hz sim transform before PrePhysics components step.
    RestoreSimTransformIfApplied(self);
    g_origProjPrePhysics(self, info);
}

void __fastcall hkProjPostPhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Belt-and-suspenders restore in case prePhysicsUpdate did not run for this tick.
    RestoreSimTransformIfApplied(self);

    g_origProjPostPhysics(self, info);

    fb::LinearTransform simT(fb::LinearTransform::Identity);
    QuerySpatialTransform(self, simT);

    ProjectileInterpState& st = g_projectileStates.GetOrCreate(self);
    st.currSimTransform = simT;
    st.hasSimTransform  = true;
    st.visualApplied    = false;

    const fb::Vec3 newPos = simT.trans;
    const fb::Quat newRot(simT);

    const bool snapNow = !st.initialized ||
                         (newPos.distanceSq(st.currPos) > kProjectileTeleportDistSq);
    const bool newSimTick = (info.currentTick != st.lastTick || info.ticks > 0);

    if (snapNow) {
        st.prevPos     = newPos;
        st.currPos     = newPos;
        st.prevRot     = newRot;
        st.currRot     = newRot;
        st.lastTick    = info.currentTick;
        st.initialized = true;
    } else if (newSimTick) {
        st.prevPos  = st.currPos;
        st.prevRot  = st.currRot;
        st.currPos  = newPos;
        st.currRot  = newRot;
        st.lastTick = info.currentTick;
    }

    // Capture linked ClientAttackHeliEntity's authoritative 30 Hz world spotlight transform
    // (updated by ClientAttackHeliEntity::update in Cop career and HeliRepComp in Racer career).
    if (void* heli = FindOrBindHeliForProjectile(self, st)) {
        fb::LinearTransform spotT(fb::LinearTransform::Identity);
        if (ReadHeliSpotlightTransformSeh(heli, spotT)) {
            const fb::Vec3 newSpotPos = spotT.trans;
            const fb::Quat newSpotRot(spotT);
            st.spotTransWTag = spotT.trans.simdValue.m128_u32[3];

            const bool snapSpot = !st.spotInitialized || snapNow ||
                                  (newSpotPos.distanceSq(st.currSpotPos) > kProjectileTeleportDistSq);
            if (snapSpot) {
                st.prevSpotPos     = newSpotPos;
                st.currSpotPos     = newSpotPos;
                st.prevSpotRot     = newSpotRot;
                st.currSpotRot     = newSpotRot;
                st.spotInitialized = true;
            } else if (newSimTick) {
                st.prevSpotPos = st.currSpotPos;
                st.prevSpotRot = st.currSpotRot;
                st.currSpotPos = newSpotPos;
                st.currSpotRot = newSpotRot;
            }
        }
    }

    if (!ru::engine::IsSimulationPaused()) {
        ApplyProjectileVisualInterpolation(self, st, info.interpolationFactor);
    }
}

void __fastcall hkProjOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& info) {
    g_origProjFrameInterp(self, info);

    // Freeze at exact t_pre_pause while Single-Player simulation pause is active.
    if (ru::engine::IsSimulationPaused()) {
        return;
    }

    ProjectileInterpState* st = g_projectileStates.Find(self);
    if (st == nullptr || !st->initialized) {
        fb::LinearTransform simT(fb::LinearTransform::Identity);
        QuerySpatialTransform(self, simT);

        ProjectileInterpState& seeded = g_projectileStates.GetOrCreate(self);
        seeded.currSimTransform = simT;
        seeded.hasSimTransform  = true;
        seeded.visualApplied    = false;
        seeded.prevPos          = simT.trans;
        seeded.currPos          = simT.trans;
        seeded.prevRot          = fb::Quat(simT);
        seeded.currRot          = seeded.prevRot;
        seeded.lastTick         = info.currentTick;
        seeded.initialized      = true;
        return;
    }

    ApplyProjectileVisualInterpolation(self, *st, info.interpolationFactor);
}

// ============================================================================
// ClientAttackHeliEntity Vtable & PreSim Update Hooks (0x1415553B0)
// ============================================================================

void __fastcall hkHeliOnInit(void* self, void* initInfo) {
    g_origHeliOnInit(self, initInfo);
    RegisterActiveHeli(self);
}

void __fastcall hkHeliOnDeinit(void* self, void* deinitInfo) {
    UnlinkHeli(self);
    g_origHeliOnDeinit(self, deinitInfo);
}

void* __fastcall hkHeliDeletingDtor(void* self, uintptr_t flags) {
    UnlinkHeli(self);
    return g_origHeliDtor(self, flags);
}

void __fastcall hkHeliUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Ensure authoritative 30 Hz projectile transform is restored before PreSim flight AI
    // reads [proj + 0x38] at 0x14088D2F2, and keep heli <-> proj link populated.
    if (void* proj = ResolveHeliProjectileWeakPtrSeh(self)) {
        RegisterActiveHeli(self);
        RestoreSimTransformIfApplied(proj);
    }
    g_origHeliUpdate(self, info);
}

// ============================================================================
// Startup Binary Verification
// ============================================================================

bool VerifyBinaryTargets() {
    if (!ru::mem::IsMemoryReadable(kVtableProjectileEntity, kMinProjVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableAttackHeliEntity, kMinHeliVtableSlots * sizeof(uintptr_t))) {
        ru::log::Warn("HelicopterInterpolation: target vtables not readable; skipping.");
        return false;
    }

    const auto* projVt = reinterpret_cast<const uintptr_t*>(kVtableProjectileEntity);
    const auto* heliVt = reinterpret_cast<const uintptr_t*>(kVtableAttackHeliEntity);

    const bool projSlotsOk =
        projVt[kSlotDeletingDtor]                 == kAddrProjDtor &&
        projVt[kSlotOnDeinit]                     == kAddrProjOnDeinit &&
        projVt[kSlotEntityBase21]                 == kFnEntityBase21 &&
        projVt[kSlotGetTransform]                 == kFnSpatialGetTransform &&
        projVt[kSlotSetTransform]                 == kFnSpatialSetTransform &&
        projVt[kSlotOnTransformChanged]           == kFnProjOnTransformChanged &&
        projVt[kSlotNeedPrePhysicsUpdate]         == kFnReturnTrue &&
        projVt[kSlotPrePhysicsUpdate]             == kAddrProjPrePhysics &&
        projVt[kSlotNeedPostPhysicsUpdate]        == kFnReturnTrue &&
        projVt[kSlotPostPhysicsUpdate]            == kAddrProjPostPhysics &&
        projVt[kSlotNeedFrameInterpolationUpdate] == kFnReturnFalse &&
        projVt[kSlotOnFrameInterpolationUpdate]   == kAddrProjOnFrameInterp;

    const bool heliSlotsOk =
        heliVt[kSlotDeletingDtor] == kAddrHeliDtor &&
        heliVt[kSlotOnInit]       == kAddrHeliOnInit &&
        heliVt[kSlotOnDeinit]     == kAddrHeliOnDeinit;

    if (!projSlotsOk || !heliSlotsOk) {
        ru::log::Warn("HelicopterInterpolation: vtable slot signature mismatch (projOk=%d, heliOk=%d); skipping.",
                      projSlotsOk ? 1 : 0,
                      heliSlotsOk ? 1 : 0);
        return false;
    }

    if (!VerifyPdataFunctionBounds(kFnCompSetTransformImpl, kFnCompSetTransformImplEnd) ||
        !VerifyPdataFunctionBounds(kFnPropNotify, kFnPropNotifyEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjDtor, kAddrProjDtorEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjOnDeinit, kAddrProjOnDeinitEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjPostPhysics, kAddrProjPostPhysicsEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjOnFrameInterp, kAddrProjOnFrameInterpEnd) ||
        !VerifyPdataFunctionBounds(kAddrHeliDtor, kAddrHeliDtorEnd) ||
        !VerifyPdataFunctionBounds(kAddrHeliOnInit, kAddrHeliOnInitEnd) ||
        !VerifyPdataFunctionBounds(kAddrHeliOnDeinit, kAddrHeliOnDeinitEnd) ||
        !VerifyPdataFunctionBounds(kAddrHeliUpdate, kAddrHeliUpdateEnd)) {
        ru::log::Warn("HelicopterInterpolation: .pdata RUNTIME_FUNCTION bounds mismatch; skipping.");
        return false;
    }

    if (!VerifyBytes(kFnSpatialGetTransform, kSigSpatialGetTransform, sizeof(kSigSpatialGetTransform)) ||
        !VerifyBytes(kFnCompSetTransformImpl, kSigCompSetTransformImpl, sizeof(kSigCompSetTransformImpl)) ||
        !VerifyBytes(kFnPropNotify, kSigPropNotify, sizeof(kSigPropNotify)) ||
        !VerifyBytes(kAddrProjDtor, kSigProjDtor, sizeof(kSigProjDtor)) ||
        !VerifyBytes(kAddrProjOnDeinit, kSigProjOnDeinit, sizeof(kSigProjOnDeinit)) ||
        !VerifyBytes(kAddrProjPrePhysics, kSigProjPrePhysics, sizeof(kSigProjPrePhysics)) ||
        !VerifyBytes(kAddrProjPostPhysics, kSigProjPostPhysics, sizeof(kSigProjPostPhysics)) ||
        !VerifyBytes(kAddrProjOnFrameInterp, kSigProjOnFrameInterp, sizeof(kSigProjOnFrameInterp)) ||
        !VerifyBytes(kAddrHeliDtor, kSigHeliDtor, sizeof(kSigHeliDtor)) ||
        !VerifyBytes(kAddrHeliOnInit, kSigHeliOnInit, sizeof(kSigHeliOnInit)) ||
        !VerifyBytes(kAddrHeliOnDeinit, kSigHeliOnDeinit, sizeof(kSigHeliOnDeinit)) ||
        !VerifyBytes(kAddrHeliUpdate, kSigHeliUpdate, sizeof(kSigHeliUpdate))) {
        ru::log::Warn("HelicopterInterpolation: function prologue byte signature mismatch; skipping.");
        return false;
    }

    return true;
}

} // namespace

void ApplyHelicopterInterpolation() {
    if (!ru::Config::Get().enableHelicoptersAndProjectiles) {
        ru::log::Info("HelicopterInterpolation: skipped (EnableHelicoptersAndProjectiles=false).");
        return;
    }

    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!VerifyBinaryTargets()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // 1. Install MinHook detour on ClientAttackHeliEntity::update (Pass 0 PreSim @ 0x14088D260)
    void* origHeliUpdate = nullptr;
    const MH_STATUS createStatus = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrHeliUpdate),
        reinterpret_cast<LPVOID>(&hkHeliUpdate),
        &origHeliUpdate);
    if (createStatus != MH_OK) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("HelicopterInterpolation: MH_CreateHook(ClientAttackHeliEntity::update) failed (%d).",
                       static_cast<int>(createStatus));
        return;
    }
    g_origHeliUpdate = reinterpret_cast<EntityUpdateFn>(origHeliUpdate);

    const MH_STATUS enableStatus = MH_EnableHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
    if (enableStatus != MH_OK) {
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
        g_origHeliUpdate = nullptr;
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("HelicopterInterpolation: MH_EnableHook(ClientAttackHeliEntity::update) failed (%d).",
                       static_cast<int>(enableStatus));
        return;
    }

    // 2. Atomically patch vtable slots on ClientVehicleWeaponProjectileEntity (0x141521110)
    //    and ClientAttackHeliEntity (0x1415553B0) with rollback on any failure.
    struct VtablePatchSpec {
        uintptr_t slotAddr;
        void*     detour;
        void**    origOut;
    };

    void* origProjDtor        = nullptr;
    void* origProjOnDeinit    = nullptr;
    void* origProjPrePhysics  = nullptr;
    void* origProjPostPhysics = nullptr;
    void* origProjNeedFI      = nullptr;
    void* origProjFrameInterp = nullptr;
    void* origHeliDtor        = nullptr;
    void* origHeliOnInit      = nullptr;
    void* origHeliOnDeinit    = nullptr;

    // Pre-populate original function pointers before publishing detours
    g_origProjDtor        = reinterpret_cast<DeletingDtorFn>(kAddrProjDtor);
    g_origProjOnDeinit    = reinterpret_cast<OnDeinitFn>(kAddrProjOnDeinit);
    g_origProjPrePhysics  = reinterpret_cast<EntityUpdateFn>(kAddrProjPrePhysics);
    g_origProjPostPhysics = reinterpret_cast<EntityUpdateFn>(kAddrProjPostPhysics);
    g_origProjFrameInterp = reinterpret_cast<EntityUpdateFn>(kAddrProjOnFrameInterp);
    g_origHeliDtor        = reinterpret_cast<DeletingDtorFn>(kAddrHeliDtor);
    g_origHeliOnInit      = reinterpret_cast<OnInitFn>(kAddrHeliOnInit);
    g_origHeliOnDeinit    = reinterpret_cast<OnDeinitFn>(kAddrHeliOnDeinit);

    const VtablePatchSpec specs[9] = {
        {kVtableProjectileEntity + kSlotDeletingDtor * sizeof(uintptr_t),                 reinterpret_cast<void*>(&hkProjDeletingDtor),               &origProjDtor},
        {kVtableProjectileEntity + kSlotOnDeinit * sizeof(uintptr_t),                     reinterpret_cast<void*>(&hkProjOnDeinit),                   &origProjOnDeinit},
        {kVtableProjectileEntity + kSlotPrePhysicsUpdate * sizeof(uintptr_t),             reinterpret_cast<void*>(&hkProjPrePhysicsUpdate),           &origProjPrePhysics},
        {kVtableProjectileEntity + kSlotPostPhysicsUpdate * sizeof(uintptr_t),            reinterpret_cast<void*>(&hkProjPostPhysicsUpdate),          &origProjPostPhysics},
        {kVtableProjectileEntity + kSlotNeedFrameInterpolationUpdate * sizeof(uintptr_t), reinterpret_cast<void*>(kFnReturnTrue),                     &origProjNeedFI},
        {kVtableProjectileEntity + kSlotOnFrameInterpolationUpdate * sizeof(uintptr_t),   reinterpret_cast<void*>(&hkProjOnFrameInterpolationUpdate), &origProjFrameInterp},
        {kVtableAttackHeliEntity + kSlotDeletingDtor * sizeof(uintptr_t),                 reinterpret_cast<void*>(&hkHeliDeletingDtor),               &origHeliDtor},
        {kVtableAttackHeliEntity + kSlotOnInit * sizeof(uintptr_t),                       reinterpret_cast<void*>(&hkHeliOnInit),                     &origHeliOnInit},
        {kVtableAttackHeliEntity + kSlotOnDeinit * sizeof(uintptr_t),                     reinterpret_cast<void*>(&hkHeliOnDeinit),                   &origHeliOnDeinit},
    };

    for (size_t i = 0; i < 9u; ++i) {
        if (!ru::mem::PatchVtableSlot(specs[i].slotAddr, specs[i].detour, specs[i].origOut)) {
            ru::log::Error("HelicopterInterpolation: failed to patch vtable slot 0x%llX; rolling back.",
                           static_cast<unsigned long long>(specs[i].slotAddr));
            while (i > 0u) {
                --i;
                ru::mem::PatchVtableSlot(specs[i].slotAddr, *specs[i].origOut, nullptr);
            }
            MH_DisableHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
            MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
            g_origHeliUpdate = nullptr;
            g_installed.store(false, std::memory_order_release);
            return;
        }
    }

    g_origProjDtor        = reinterpret_cast<DeletingDtorFn>(origProjDtor);
    g_origProjOnDeinit    = reinterpret_cast<OnDeinitFn>(origProjOnDeinit);
    g_origProjPrePhysics  = reinterpret_cast<EntityUpdateFn>(origProjPrePhysics);
    g_origProjPostPhysics = reinterpret_cast<EntityUpdateFn>(origProjPostPhysics);
    g_origProjFrameInterp = reinterpret_cast<EntityUpdateFn>(origProjFrameInterp);
    g_origHeliDtor        = reinterpret_cast<DeletingDtorFn>(origHeliDtor);
    g_origHeliOnInit      = reinterpret_cast<OnInitFn>(origHeliOnInit);
    g_origHeliOnDeinit    = reinterpret_cast<OnDeinitFn>(origHeliOnDeinit);

    ru::log::Info(
        "HelicopterInterpolation: enabled physics-isolated frame interpolation on "
        "ClientVehicleWeaponProjectileEntity (0x%llX) + ClientAttackHeliEntity spotlight/PreSim (0x%llX).",
        static_cast<unsigned long long>(kVtableProjectileEntity),
        static_cast<unsigned long long>(kVtableAttackHeliEntity));
}

} // namespace ru::interp
