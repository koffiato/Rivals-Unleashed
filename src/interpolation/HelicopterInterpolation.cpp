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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace ru::interp {

namespace {

static_assert(std::is_trivially_destructible_v<fb::LinearTransform>,
              "fb::LinearTransform must stay trivially destructible for SEH frames");

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Vtables, Addresses, Bounds & Prologues
// ============================================================================

constexpr uintptr_t kExeBase = 0x140000000ULL;

// Discovered & verified primary vtables
constexpr uintptr_t kVtableProjectileEntity = 0x141521110ULL; // fb::ClientVehicleWeaponProjectileEntity
constexpr uintptr_t kVtableAttackHeliEntity = 0x1415553B0ULL; // fb::ClientAttackHeliEntity

// Secondary multiple-inheritance sub-vtables whose slot[0] deleting-dtor adjustor thunks
// jump directly to the primary deleting destructor (bypassing patched primary slot[8]).
constexpr uintptr_t kVtableProjSub60 = 0x141521320ULL; // +0x60 adjustor sub-vtable
constexpr uintptr_t kVtableProjSub68 = 0x141521340ULL; // +0x68 (ClientGhost) sub-vtable
constexpr uintptr_t kVtableProjSubC0 = 0x141521398ULL; // +0xC0 adjustor sub-vtable
constexpr uintptr_t kVtableProjSubD8 = 0x1415213B8ULL; // +0xD8 adjustor sub-vtable
constexpr uintptr_t kVtableHeliSub30 = 0x141555460ULL; // +0x30 adjustor sub-vtable
constexpr uintptr_t kVtableHeliSub48 = 0x141555480ULL; // +0x48 adjustor sub-vtable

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

// ClientVehicleWeaponProjectileEntity virtual methods & secondary MI dtor adjustor thunks
constexpr uintptr_t kAddrProjDtor                     = 0x140774E00ULL;
constexpr uintptr_t kAddrProjDtorEnd                  = 0x140774E2FULL;
constexpr uintptr_t kAddrProjSubDtor60                = 0x140774AFCULL; // sub rcx, 0x60; jmp 0x140774E00
constexpr uintptr_t kAddrProjSubDtor68                = 0x140774B08ULL; // sub rcx, 0x68; jmp 0x140774E00
constexpr uintptr_t kAddrProjSubDtorC0                = 0x140774B14ULL; // sub rcx, 0xC0; jmp 0x140774E00
constexpr uintptr_t kAddrProjSubDtorD8                = 0x140774B20ULL; // sub rcx, 0xD8; jmp 0x140774E00
constexpr uintptr_t kAddrProjOnInit                   = 0x1402BD1F0ULL;
constexpr uintptr_t kAddrProjOnInitEnd                = 0x1402BD278ULL;
constexpr uintptr_t kAddrProjOnDeinit                 = 0x1403AD820ULL;
constexpr uintptr_t kAddrProjOnDeinitEnd              = 0x1403AD875ULL;
constexpr uintptr_t kAddrProjPrePhysics               = 0x14077BEB0ULL; // leaf thunk `jmp 0x14077BEC0`
constexpr uintptr_t kAddrProjPostPhysics              = 0x14077B900ULL;
constexpr uintptr_t kAddrProjPostPhysicsEnd           = 0x14077B914ULL;
constexpr uintptr_t kAddrProjOnFrameInterp            = 0x1402BA9C0ULL;
constexpr uintptr_t kAddrProjOnFrameInterpEnd         = 0x1402BAA29ULL;

// ClientAttackHeliEntity virtual, secondary MI dtor thunks & updater methods
constexpr uintptr_t kAddrHeliDtor                     = 0x140881930ULL;
constexpr uintptr_t kAddrHeliDtorEnd                  = 0x14088195FULL;
constexpr uintptr_t kAddrHeliSubDtor30                = 0x1408817F8ULL; // sub rcx, 0x30; jmp 0x140881930
constexpr uintptr_t kAddrHeliSubDtor48                = 0x140881804ULL; // sub rcx, 0x48; jmp 0x140881930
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
constexpr size_t kOffHeliSpotlightWorldTransform = 0x4E0ULL; // fb::LinearTransform (0x4E0..0x51F, world space)
constexpr size_t kOffHeliSpotlightLocalTransform = 0x520ULL; // fb::LinearTransform (0x520..0x55F, local gimbal space)
constexpr size_t kOffHeliSpotlightGimbalPart     = 0x568ULL; // PartComponent* (Inst#13 spotlight gimbal housing)
constexpr size_t kOffHeliSpotlightOutProp        = 0x5B0ULL; // CacheData* tagged output property handle
constexpr size_t kOffHeliProjectileWeakPtr       = 0x5E0ULL; // WeakPtr slot -> *(uintptr_t*)w - 8 == ClientVehicleWeaponProjectileEntity*

// Expected unpacked function prologues & MI adjustor thunk bytes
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
constexpr uint8_t kSigProjSubDtor60[9] = {
    0x48, 0x83, 0xE9, 0x60, 0xE9, 0xFB, 0x02, 0x00, 0x00,
};
constexpr uint8_t kSigProjSubDtor68[9] = {
    0x48, 0x83, 0xE9, 0x68, 0xE9, 0xEF, 0x02, 0x00, 0x00,
};
constexpr uint8_t kSigProjSubDtorC0[12] = {
    0x48, 0x81, 0xE9, 0xC0, 0x00, 0x00, 0x00, 0xE9, 0xE0, 0x02, 0x00, 0x00,
};
constexpr uint8_t kSigProjSubDtorD8[12] = {
    0x48, 0x81, 0xE9, 0xD8, 0x00, 0x00, 0x00, 0xE9, 0xD4, 0x02, 0x00, 0x00,
};
constexpr uint8_t kSigProjOnInit[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x50, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xFA,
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
constexpr uint8_t kSigHeliSubDtor30[9] = {
    0x48, 0x83, 0xE9, 0x30, 0xE9, 0x2F, 0x01, 0x00, 0x00,
};
constexpr uint8_t kSigHeliSubDtor48[9] = {
    0x48, 0x83, 0xE9, 0x48, 0xE9, 0x23, 0x01, 0x00, 0x00,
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

    // Linked ClientAttackHeliEntity local spotlight gimbal history ([heli + 0x520..0x55F]).
    // Interpolated in local space and composed against the interpolated gimbal parent world
    // transform so heli_spotlight has zero 1-tick lag in Cop/SP mode and zero visual
    // contamination in Remote Ghost mode.
    fb::Quat prevLocalSpotRot{};
    fb::Quat currLocalSpotRot{};
    fb::Vec3 prevLocalSpotPos{};
    fb::Vec3 currLocalSpotPos{};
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
OnInitFn       g_origProjOnInit      = nullptr;
OnDeinitFn     g_origProjOnDeinit    = nullptr;
EntityUpdateFn g_origProjPrePhysics  = nullptr;
EntityUpdateFn g_origProjPostPhysics = nullptr;
EntityUpdateFn g_origProjFrameInterp = nullptr;

DeletingDtorFn g_origHeliDtor        = nullptr;
OnInitFn       g_origHeliOnInit      = nullptr;
OnDeinitFn     g_origHeliOnDeinit    = nullptr;
EntityUpdateFn g_origHeliUpdate      = nullptr;

struct PatchedVtableSlot {
    uintptr_t slotAddr = 0;
    void*     origFunc = nullptr;
};

constexpr size_t  kMaxPatchedVtableSlots = 16;
PatchedVtableSlot g_patchedVtableSlots[kMaxPatchedVtableSlots]{};
size_t            g_patchedVtableSlotCount = 0;

std::atomic<bool> g_installed{false};

ru::SideTable<void, ProjectileInterpState> g_projectileStates;

// Bidirectional active helicopter & projectile tracker (typically 0..2 live helicopters in the world)
SRWLOCK            g_heliLinkLock = SRWLOCK_INIT;
std::vector<void*> g_activeHelis;
std::vector<void*> g_activeProjectiles;

struct HeliLinkPair {
    void* heli = nullptr;
    void* proj = nullptr;
};
std::vector<HeliLinkPair> g_heliLinks;

// ============================================================================
// Verification, Math Safety & SEH Helpers
// ============================================================================

constexpr bool IsValidUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

inline bool IsFiniteVec3(const fb::Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool IsFiniteQuat(const fb::Quat& q) noexcept {
    return std::isfinite(q.vec.x) && std::isfinite(q.vec.y) &&
           std::isfinite(q.vec.z) && std::isfinite(q.vec.w);
}

inline bool IsFiniteLinearTransform(const fb::LinearTransform& t) noexcept {
    return IsFiniteVec3(t.left) && IsFiniteVec3(t.up) &&
           IsFiniteVec3(t.forward) && IsFiniteVec3(t.trans);
}

inline bool IsVisualFrameInterpolationEnabled() {
    constexpr uintptr_t kSettingsManagerPtrAddr = 0x141CACD28ULL;
    auto* cachedClientSettings = reinterpret_cast<uintptr_t*>(0x141A4A8D0ULL);
    constexpr uintptr_t kClientSettingsTypeInfo = 0x141F717F0ULL;
    using GetContainerFn = char*(__fastcall*)(uintptr_t, uintptr_t);
    auto getContainer = reinterpret_cast<GetContainerFn>(0x14016FAC0ULL);

    char* container = reinterpret_cast<char*>(*cachedClientSettings);
    if (!container) {
        const uintptr_t settingsMgr = *reinterpret_cast<const uintptr_t*>(kSettingsManagerPtrAddr);
        if (IsValidUserPtr(settingsMgr)) {
            container = getContainer(settingsMgr, kClientSettingsTypeInfo);
            *cachedClientSettings = reinterpret_cast<uintptr_t>(container);
        }
    }
    return IsValidUserPtr(reinterpret_cast<uintptr_t>(container)) &&
           *reinterpret_cast<const bool*>(container + 0xCA);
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

// Reads local spotlight gimbal transform [heli + 0x520..0x55F] only after verifying that:
//   1. [heli + 0x568] (Inst#13 gimbal PartComponent*) is valid,
//   2. [heli + 0x5B0] CacheData has IsValueWritten (bit 0) set with a valid value buffer, and
//   3. [heli + 0x4E0..0x51F] world spotlight transform is no longer untouched ctor Identity (0,0,0).
bool ReadHeliSpotlightLocalTransformSeh(
    void* heli,
    fb::LinearTransform& outLocalGimbal,
    uint32_t& outWorldTransWTag) noexcept {
    outWorldTransWTag = 0;

    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!IsValidUserPtr(heliAddr)) {
        return false;
    }

    fb::LinearTransform worldSpot{};
    fb::LinearTransform localGimbal{};
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t gimbalPart = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightGimbalPart);
        if (!IsValidUserPtr(gimbalPart)) {
            return false;
        }
        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightOutProp);
        if (!IsValidUserPtr(propHandle)) {
            return false;
        }
        const uintptr_t raw = *reinterpret_cast<const uintptr_t*>(propHandle);
        if ((raw & 1ULL) == 0ULL || !IsValidUserPtr(raw & ~3ULL)) {
            return false;
        }
        std::memcpy(&worldSpot, reinterpret_cast<const void*>(heliAddr + kOffHeliSpotlightWorldTransform), sizeof(fb::LinearTransform));
        std::memcpy(&localGimbal, reinterpret_cast<const void*>(heliAddr + kOffHeliSpotlightLocalTransform), sizeof(fb::LinearTransform));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!IsFiniteLinearTransform(worldSpot) || !IsFiniteLinearTransform(localGimbal)) {
        return false;
    }

    const float worldOriginDistSq =
        worldSpot.trans.x * worldSpot.trans.x +
        worldSpot.trans.y * worldSpot.trans.y +
        worldSpot.trans.z * worldSpot.trans.z;
    if (worldOriginDistSq <= 1e-4f) {
        return false;
    }

    outLocalGimbal    = localGimbal;
    outWorldTransWTag = worldSpot.trans.simdValue.m128_u32[3];
    return true;
}

// Reads the world transform of [heli + 0x568]'s parent component inside its ComponentCollection,
// matching the exact traversal in HeliSpotlightInner (0x140884F1F..0x140884FD4) and
// HeliRepComp (0x140882611..0x1408826B2). Called right after SetTransformNoNotify(proj, interpT)
// so the parent transform already reflects the current render frame's interpolated chassis pose.
bool ReadHeliGimbalParentTransformSeh(void* heli, fb::LinearTransform& outParentWorld) noexcept {
    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!IsValidUserPtr(heliAddr)) {
        return false;
    }

    fb::LinearTransform parentWorld{};
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t partComp = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightGimbalPart);
        if (!IsValidUserPtr(partComp)) {
            return false;
        }
        const uintptr_t coll = *reinterpret_cast<const uintptr_t*>(partComp + 0x08ULL);
        if (!IsValidUserPtr(coll)) {
            return false;
        }
        const uint8_t compIdx   = *reinterpret_cast<const uint8_t*>(partComp + 0x18ULL);
        const uint8_t parentIdx = *reinterpret_cast<const uint8_t*>(coll + static_cast<size_t>(compIdx) * 16ULL + 0x12ULL);
        if (parentIdx == 0xFFu) {
            return false;
        }
        const uintptr_t parentComp = *reinterpret_cast<const uintptr_t*>(coll + static_cast<size_t>(parentIdx) * 16ULL + 0x18ULL);
        if (!IsValidUserPtr(parentComp)) {
            return false;
        }
        const uintptr_t parentColl = *reinterpret_cast<const uintptr_t*>(parentComp + 0x08ULL);
        if (!IsValidUserPtr(parentColl)) {
            return false;
        }
        const uint8_t  parentCompIdx = *reinterpret_cast<const uint8_t*>(parentComp + 0x18ULL);
        const uint8_t  count9        = *reinterpret_cast<const uint8_t*>(parentColl + 0x09ULL);
        const uint8_t  countA        = *reinterpret_cast<const uint8_t*>(parentColl + 0x0AULL);
        const uint32_t flags         = *reinterpret_cast<const uint32_t*>(parentColl + static_cast<size_t>(parentCompIdx) * 16ULL + 0x14ULL);
        const uint8_t  transIdx      = static_cast<uint8_t>((flags >> 18u) & 0xFFu);

        size_t vecIndex = 0;
        if (transIdx != 0xFFu) {
            vecIndex = (static_cast<size_t>(countA) + static_cast<size_t>(transIdx)) * 4ULL + 5ULL + static_cast<size_t>(count9);
        } else {
            vecIndex = static_cast<size_t>(countA) * 4ULL + 1ULL + static_cast<size_t>(count9);
        }
        const uintptr_t worldTransformAddr = parentColl + (vecIndex << 4u);
        if (!IsValidUserPtr(worldTransformAddr)) {
            return false;
        }
        std::memcpy(&parentWorld, reinterpret_cast<const void*>(worldTransformAddr), sizeof(fb::LinearTransform));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!IsFiniteLinearTransform(parentWorld)) {
        return false;
    }
    outParentWorld = parentWorld;
    return true;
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
        if ((raw & 1ULL) == 0ULL || !IsValidUserPtr(dstAddr)) {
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

bool IsHeliProjLinkRegistered(void* heli, void* proj) noexcept {
    if (!heli || !proj) {
        return false;
    }
    AcquireSRWLockShared(&g_heliLinkLock);
    bool heliActive = false;
    for (void* active : g_activeHelis) {
        if (active == heli) {
            heliActive = true;
            break;
        }
    }
    bool pairLinked = false;
    if (heliActive) {
        for (const HeliLinkPair& pair : g_heliLinks) {
            if (pair.heli == heli && pair.proj == proj) {
                pairLinked = true;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&g_heliLinkLock);
    return heliActive && pairLinked;
}

void RegisterActiveHeli(void* heli, void* proj) {
    if (!heli) {
        return;
    }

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
            if (st->linkedHeli != heli) {
                st->linkedHeli      = heli;
                st->spotInitialized = false;
            }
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

void TrackActiveProjectile(void* proj) {
    if (!proj) {
        return;
    }
    AcquireSRWLockExclusive(&g_heliLinkLock);
    if (std::find(g_activeProjectiles.begin(), g_activeProjectiles.end(), proj) == g_activeProjectiles.end()) {
        g_activeProjectiles.push_back(proj);
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);
}

void UnlinkProjectile(void* proj) {
    if (!proj) {
        return;
    }
    AcquireSRWLockExclusive(&g_heliLinkLock);
    g_activeProjectiles.erase(
        std::remove(g_activeProjectiles.begin(), g_activeProjectiles.end(), proj),
        g_activeProjectiles.end());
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

void RestoreSimTransformOnShutdownSeh(void* proj, const fb::LinearTransform& simTransform) noexcept {
    const auto projAddr = reinterpret_cast<uintptr_t>(proj);
    if (!IsValidUserPtr(projAddr)) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(projAddr) == kVtableProjectileEntity) {
            SetTransformNoNotify(proj, simTransform);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void PublishInterpolatedSpotlight(
    const ProjectileInterpState& st,
    const fb::LinearTransform& interpHeliWorld,
    float t) {
    if (!st.spotInitialized || !st.linkedHeli || !IsHeliStillActive(st.linkedHeli)) {
        return;
    }

    const fb::Vec3 interpLocalPos(fb::VecLerp(st.prevLocalSpotPos, st.currLocalSpotPos, t));
    const fb::Quat interpLocalRot = fb::slerp(st.prevLocalSpotRot, st.currLocalSpotRot, t);
    if (!IsFiniteVec3(interpLocalPos) || !IsFiniteQuat(interpLocalRot)) {
        return;
    }

    const fb::LinearTransform interpLocalGimbal(interpLocalRot, interpLocalPos);
    if (!IsFiniteLinearTransform(interpLocalGimbal)) {
        return;
    }

    fb::LinearTransform parentWorld = interpHeliWorld;
    fb::LinearTransform resolvedParent{};
    if (ReadHeliGimbalParentTransformSeh(st.linkedHeli, resolvedParent)) {
        parentWorld = resolvedParent;
    }

    // Frostbite LinearTransform::operator* is row-vector composition (local * parent == world),
    // matching HeliSpotlightInner (0x1408853F8..0x1408854A9) and HeliRepComp (0x14088268D..0x140882754).
    fb::LinearTransform interpSpotWorld = interpLocalGimbal * parentWorld;
    if (!IsFiniteLinearTransform(interpSpotWorld)) {
        return;
    }
    interpSpotWorld.trans.simdValue.m128_u32[3] = st.spotTransWTag;

    uintptr_t propHandle = 0;
    bool      notifyFlag = false;
    if (WriteHeliSpotlightOutPropSeh(st.linkedHeli, interpSpotWorld, propHandle, notifyFlag) && propHandle != 0ULL) {
        reinterpret_cast<PropNotifyFn>(kFnPropNotify)(reinterpret_cast<void*>(propHandle), notifyFlag);
    }
}

void ApplyProjectileVisualInterpolation(void* self, ProjectileInterpState& st, float rawFactor) {
    if (!std::isfinite(rawFactor)) {
        return;
    }

    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec3 interpPos(fb::VecLerp(st.prevPos, st.currPos, t));
    const fb::Quat interpRot = fb::slerp(st.prevRot, st.currRot, t);
    if (!IsFiniteVec3(interpPos) || !IsFiniteQuat(interpRot)) {
        return;
    }

    const fb::LinearTransform interpT(interpRot, interpPos);
    if (!IsFiniteLinearTransform(interpT)) {
        return;
    }

    SetTransformNoNotify(self, interpT);
    st.visualApplied = true;

    PublishInterpolatedSpotlight(st, interpT, t);
}

// ============================================================================
// ClientVehicleWeaponProjectileEntity Vtable Hooks (0x141521110 + MI Sub-Vtables)
// ============================================================================

void* __fastcall hkProjDeletingDtor(void* self, uintptr_t flags) {
    UnlinkProjectile(self);
    return g_origProjDtor(self, flags);
}

template <size_t SubOffset>
void* __fastcall hkProjSubDeletingDtor(void* subSelf, uintptr_t flags) {
    if (!subSelf) {
        return nullptr;
    }
    void* primarySelf = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    UnlinkProjectile(primarySelf);
    return g_origProjDtor(primarySelf, flags);
}

void __fastcall hkProjOnInit(void* self, void* initInfo) {
    // Clear any stale SideTable state if Frostbite's MemoryArena reused this entity address.
    UnlinkProjectile(self);
    g_origProjOnInit(self, initInfo);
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
    if (!IsFiniteLinearTransform(simT)) {
        return;
    }

    const fb::Vec3 newPos = simT.trans;
    const fb::Quat newRot = fb::normalize(fb::Quat(simT));
    if (!IsFiniteVec3(newPos) || !IsFiniteQuat(newRot)) {
        return;
    }

    ProjectileInterpState& st = g_projectileStates.GetOrCreate(self);
    if (!st.hasSimTransform) {
        TrackActiveProjectile(self);
    }
    st.currSimTransform = simT;
    st.hasSimTransform  = true;
    st.visualApplied    = false;

    const bool snapNow = !st.initialized ||
                         (newPos.distanceSq(st.currPos) > kProjectileTeleportDistSq);
    const bool newSimTick = (info.currentTick != st.lastTick);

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

    // Capture linked ClientAttackHeliEntity's local spotlight gimbal transform [heli + 0x520..0x55F]
    // (populated by HeliSpotlightInner in local/SP/Cop mode and HeliRepComp in Remote Ghost mode).
    if (void* heli = FindOrBindHeliForProjectile(self, st)) {
        fb::LinearTransform localSpotT(fb::LinearTransform::Identity);
        uint32_t spotWTag = 0;
        if (ReadHeliSpotlightLocalTransformSeh(heli, localSpotT, spotWTag)) {
            const fb::Vec3 newLocalPos = localSpotT.trans;
            const fb::Quat newLocalRot = fb::normalize(fb::Quat(localSpotT));
            if (IsFiniteVec3(newLocalPos) && IsFiniteQuat(newLocalRot)) {
                st.spotTransWTag = spotWTag;

                const bool snapSpot = !st.spotInitialized || snapNow ||
                                      (newLocalPos.distanceSq(st.currLocalSpotPos) > kProjectileTeleportDistSq);
                if (snapSpot) {
                    st.prevLocalSpotPos = newLocalPos;
                    st.currLocalSpotPos = newLocalPos;
                    st.prevLocalSpotRot = newLocalRot;
                    st.currLocalSpotRot = newLocalRot;
                    st.spotInitialized  = true;
                } else if (newSimTick) {
                    st.prevLocalSpotPos = st.currLocalSpotPos;
                    st.prevLocalSpotRot = st.currLocalSpotRot;
                    st.currLocalSpotPos = newLocalPos;
                    st.currLocalSpotRot = newLocalRot;
                }
            }
        }
    }

    // Do NOT apply visual interpolation here: during PostSim info.interpolationFactor is 0.0f
    // (before Client::calcInterpolationFactor runs at 0x140281AA0), so applying here would rewind
    // [proj + 0x38] and [heli + 0x5B0] by 1 full tick across ClientCameraManager::update.
    // Leave authoritative simT(N) intact until hkProjOnFrameInterpolationUpdate runs at 0x140281B85.
}

void __fastcall hkProjOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& info) {
    g_origProjFrameInterp(self, info);

    if (!IsVisualFrameInterpolationEnabled()) {
        RestoreSimTransformIfApplied(self);
        return;
    }

    // Freeze at exact t_pre_pause while Single-Player simulation pause is active.
    if (ru::engine::IsSimulationPaused()) {
        return;
    }

    ProjectileInterpState* st = g_projectileStates.Find(self);
    if (st == nullptr || !st->initialized) {
        fb::LinearTransform simT(fb::LinearTransform::Identity);
        QuerySpatialTransform(self, simT);
        if (!IsFiniteLinearTransform(simT)) {
            return;
        }
        const fb::Quat seedRot = fb::normalize(fb::Quat(simT));
        if (!IsFiniteQuat(seedRot)) {
            return;
        }

        ProjectileInterpState& seeded = g_projectileStates.GetOrCreate(self);
        if (!seeded.hasSimTransform) {
            TrackActiveProjectile(self);
        }
        seeded.currSimTransform = simT;
        seeded.hasSimTransform  = true;
        seeded.visualApplied    = false;
        seeded.prevPos          = simT.trans;
        seeded.currPos          = simT.trans;
        seeded.prevRot          = seedRot;
        seeded.currRot          = seedRot;
        seeded.lastTick         = info.currentTick;
        seeded.initialized      = true;
        return;
    }

    ApplyProjectileVisualInterpolation(self, *st, info.interpolationFactor);
}

// ============================================================================
// ClientAttackHeliEntity Vtable & PreSim Update Hooks (0x1415553B0 + MI Sub-Vtables)
// ============================================================================

void __fastcall hkHeliOnInit(void* self, void* initInfo) {
    g_origHeliOnInit(self, initInfo);
    RegisterActiveHeli(self, ResolveHeliProjectileWeakPtrSeh(self));
}

void __fastcall hkHeliOnDeinit(void* self, void* deinitInfo) {
    UnlinkHeli(self);
    g_origHeliOnDeinit(self, deinitInfo);
}

void* __fastcall hkHeliDeletingDtor(void* self, uintptr_t flags) {
    UnlinkHeli(self);
    return g_origHeliDtor(self, flags);
}

template <size_t SubOffset>
void* __fastcall hkHeliSubDeletingDtor(void* subSelf, uintptr_t flags) {
    if (!subSelf) {
        return nullptr;
    }
    void* primarySelf = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    UnlinkHeli(primarySelf);
    return g_origHeliDtor(primarySelf, flags);
}

void __fastcall hkHeliUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Ensure authoritative 30 Hz projectile transform is restored before PreSim flight AI
    // reads [proj + 0x38] at 0x14088D2F2, using a shared-lock fast path once (self, proj) is linked.
    if (void* proj = ResolveHeliProjectileWeakPtrSeh(self)) {
        if (!IsHeliProjLinkRegistered(self, proj)) {
            RegisterActiveHeli(self, proj);
        }
        RestoreSimTransformIfApplied(proj);
    }
    g_origHeliUpdate(self, info);
}

// ============================================================================
// Startup Binary Verification
// ============================================================================

bool VerifyBinaryTargets() {
    if (!ru::mem::IsMemoryReadable(kVtableProjectileEntity, kMinProjVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableAttackHeliEntity, kMinHeliVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSub60, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSub68, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSubC0, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSubD8, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableHeliSub30, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableHeliSub48, sizeof(uintptr_t))) {
        ru::log::Warn("HelicopterInterpolation: target vtables not readable; skipping.");
        return false;
    }

    const auto* projVt = reinterpret_cast<const uintptr_t*>(kVtableProjectileEntity);
    const auto* heliVt = reinterpret_cast<const uintptr_t*>(kVtableAttackHeliEntity);

    const bool projSlotsOk =
        projVt[kSlotDeletingDtor]                 == kAddrProjDtor &&
        projVt[kSlotOnInit]                       == kAddrProjOnInit &&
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
        projVt[kSlotOnFrameInterpolationUpdate]   == kAddrProjOnFrameInterp &&
        *reinterpret_cast<const uintptr_t*>(kVtableProjSub60) == kAddrProjSubDtor60 &&
        *reinterpret_cast<const uintptr_t*>(kVtableProjSub68) == kAddrProjSubDtor68 &&
        *reinterpret_cast<const uintptr_t*>(kVtableProjSubC0) == kAddrProjSubDtorC0 &&
        *reinterpret_cast<const uintptr_t*>(kVtableProjSubD8) == kAddrProjSubDtorD8;

    const bool heliSlotsOk =
        heliVt[kSlotDeletingDtor] == kAddrHeliDtor &&
        heliVt[kSlotOnInit]       == kAddrHeliOnInit &&
        heliVt[kSlotOnDeinit]     == kAddrHeliOnDeinit &&
        *reinterpret_cast<const uintptr_t*>(kVtableHeliSub30) == kAddrHeliSubDtor30 &&
        *reinterpret_cast<const uintptr_t*>(kVtableHeliSub48) == kAddrHeliSubDtor48;

    if (!projSlotsOk || !heliSlotsOk) {
        ru::log::Warn("HelicopterInterpolation: vtable slot signature mismatch (projOk=%d, heliOk=%d); skipping.",
                      projSlotsOk ? 1 : 0,
                      heliSlotsOk ? 1 : 0);
        return false;
    }

    if (!VerifyPdataFunctionBounds(kFnCompSetTransformImpl, kFnCompSetTransformImplEnd) ||
        !VerifyPdataFunctionBounds(kFnPropNotify, kFnPropNotifyEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjDtor, kAddrProjDtorEnd) ||
        !VerifyPdataFunctionBounds(kAddrProjOnInit, kAddrProjOnInitEnd) ||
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
        !VerifyBytes(kAddrProjSubDtor60, kSigProjSubDtor60, sizeof(kSigProjSubDtor60)) ||
        !VerifyBytes(kAddrProjSubDtor68, kSigProjSubDtor68, sizeof(kSigProjSubDtor68)) ||
        !VerifyBytes(kAddrProjSubDtorC0, kSigProjSubDtorC0, sizeof(kSigProjSubDtorC0)) ||
        !VerifyBytes(kAddrProjSubDtorD8, kSigProjSubDtorD8, sizeof(kSigProjSubDtorD8)) ||
        !VerifyBytes(kAddrProjOnInit, kSigProjOnInit, sizeof(kSigProjOnInit)) ||
        !VerifyBytes(kAddrProjOnDeinit, kSigProjOnDeinit, sizeof(kSigProjOnDeinit)) ||
        !VerifyBytes(kAddrProjPrePhysics, kSigProjPrePhysics, sizeof(kSigProjPrePhysics)) ||
        !VerifyBytes(kAddrProjPostPhysics, kSigProjPostPhysics, sizeof(kSigProjPostPhysics)) ||
        !VerifyBytes(kAddrProjOnFrameInterp, kSigProjOnFrameInterp, sizeof(kSigProjOnFrameInterp)) ||
        !VerifyBytes(kAddrHeliDtor, kSigHeliDtor, sizeof(kSigHeliDtor)) ||
        !VerifyBytes(kAddrHeliSubDtor30, kSigHeliSubDtor30, sizeof(kSigHeliSubDtor30)) ||
        !VerifyBytes(kAddrHeliSubDtor48, kSigHeliSubDtor48, sizeof(kSigHeliSubDtor48)) ||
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

    // 2. Atomically patch primary & secondary MI vtable slots on ClientVehicleWeaponProjectileEntity
    //    and ClientAttackHeliEntity with rollback on any failure.
    struct VtablePatchSpec {
        uintptr_t slotAddr;
        void*     detour;
        void**    origOut;
    };

    void* origProjDtor        = nullptr;
    void* origProjSubDtor60   = nullptr;
    void* origProjSubDtor68   = nullptr;
    void* origProjSubDtorC0   = nullptr;
    void* origProjSubDtorD8   = nullptr;
    void* origProjOnInit      = nullptr;
    void* origProjOnDeinit    = nullptr;
    void* origProjPrePhysics  = nullptr;
    void* origProjPostPhysics = nullptr;
    void* origProjNeedFI      = nullptr;
    void* origProjFrameInterp = nullptr;
    void* origHeliDtor        = nullptr;
    void* origHeliSubDtor30   = nullptr;
    void* origHeliSubDtor48   = nullptr;
    void* origHeliOnInit      = nullptr;
    void* origHeliOnDeinit    = nullptr;

    // Pre-populate original function pointers before publishing detours
    g_origProjDtor        = reinterpret_cast<DeletingDtorFn>(kAddrProjDtor);
    g_origProjOnInit      = reinterpret_cast<OnInitFn>(kAddrProjOnInit);
    g_origProjOnDeinit    = reinterpret_cast<OnDeinitFn>(kAddrProjOnDeinit);
    g_origProjPrePhysics  = reinterpret_cast<EntityUpdateFn>(kAddrProjPrePhysics);
    g_origProjPostPhysics = reinterpret_cast<EntityUpdateFn>(kAddrProjPostPhysics);
    g_origProjFrameInterp = reinterpret_cast<EntityUpdateFn>(kAddrProjOnFrameInterp);
    g_origHeliDtor        = reinterpret_cast<DeletingDtorFn>(kAddrHeliDtor);
    g_origHeliOnInit      = reinterpret_cast<OnInitFn>(kAddrHeliOnInit);
    g_origHeliOnDeinit    = reinterpret_cast<OnDeinitFn>(kAddrHeliOnDeinit);

    const VtablePatchSpec specs[kMaxPatchedVtableSlots] = {
        {kVtableProjectileEntity + kSlotDeletingDtor * sizeof(uintptr_t),                 reinterpret_cast<void*>(&hkProjDeletingDtor),               &origProjDtor},
        {kVtableProjSub60,                                                                reinterpret_cast<void*>(&hkProjSubDeletingDtor<0x60>),      &origProjSubDtor60},
        {kVtableProjSub68,                                                                reinterpret_cast<void*>(&hkProjSubDeletingDtor<0x68>),      &origProjSubDtor68},
        {kVtableProjSubC0,                                                                reinterpret_cast<void*>(&hkProjSubDeletingDtor<0xC0>),      &origProjSubDtorC0},
        {kVtableProjSubD8,                                                                reinterpret_cast<void*>(&hkProjSubDeletingDtor<0xD8>),      &origProjSubDtorD8},
        {kVtableProjectileEntity + kSlotOnInit * sizeof(uintptr_t),                       reinterpret_cast<void*>(&hkProjOnInit),                     &origProjOnInit},
        {kVtableProjectileEntity + kSlotOnDeinit * sizeof(uintptr_t),                     reinterpret_cast<void*>(&hkProjOnDeinit),                   &origProjOnDeinit},
        {kVtableProjectileEntity + kSlotPrePhysicsUpdate * sizeof(uintptr_t),             reinterpret_cast<void*>(&hkProjPrePhysicsUpdate),           &origProjPrePhysics},
        {kVtableProjectileEntity + kSlotPostPhysicsUpdate * sizeof(uintptr_t),            reinterpret_cast<void*>(&hkProjPostPhysicsUpdate),          &origProjPostPhysics},
        {kVtableProjectileEntity + kSlotNeedFrameInterpolationUpdate * sizeof(uintptr_t), reinterpret_cast<void*>(kFnReturnTrue),                     &origProjNeedFI},
        {kVtableProjectileEntity + kSlotOnFrameInterpolationUpdate * sizeof(uintptr_t),   reinterpret_cast<void*>(&hkProjOnFrameInterpolationUpdate), &origProjFrameInterp},
        {kVtableAttackHeliEntity + kSlotDeletingDtor * sizeof(uintptr_t),                 reinterpret_cast<void*>(&hkHeliDeletingDtor),               &origHeliDtor},
        {kVtableHeliSub30,                                                                reinterpret_cast<void*>(&hkHeliSubDeletingDtor<0x30>),      &origHeliSubDtor30},
        {kVtableHeliSub48,                                                                reinterpret_cast<void*>(&hkHeliSubDeletingDtor<0x48>),      &origHeliSubDtor48},
        {kVtableAttackHeliEntity + kSlotOnInit * sizeof(uintptr_t),                       reinterpret_cast<void*>(&hkHeliOnInit),                     &origHeliOnInit},
        {kVtableAttackHeliEntity + kSlotOnDeinit * sizeof(uintptr_t),                     reinterpret_cast<void*>(&hkHeliOnDeinit),                   &origHeliOnDeinit},
    };

    g_patchedVtableSlotCount = 0;
    for (size_t i = 0; i < kMaxPatchedVtableSlots; ++i) {
        if (!ru::mem::PatchVtableSlot(specs[i].slotAddr, specs[i].detour, specs[i].origOut)) {
            ru::log::Error("HelicopterInterpolation: failed to patch vtable slot 0x%llX; rolling back.",
                           static_cast<unsigned long long>(specs[i].slotAddr));
            while (i > 0u) {
                --i;
                ru::mem::PatchVtableSlot(specs[i].slotAddr, *specs[i].origOut, nullptr);
            }
            g_patchedVtableSlotCount = 0;
            MH_DisableHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
            MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
            g_origHeliUpdate = nullptr;
            g_installed.store(false, std::memory_order_release);
            return;
        }
        g_patchedVtableSlots[i] = PatchedVtableSlot{specs[i].slotAddr, *specs[i].origOut};
        g_patchedVtableSlotCount = i + 1u;
    }

    g_origProjDtor        = reinterpret_cast<DeletingDtorFn>(origProjDtor);
    g_origProjOnInit      = reinterpret_cast<OnInitFn>(origProjOnInit);
    g_origProjOnDeinit    = reinterpret_cast<OnDeinitFn>(origProjOnDeinit);
    g_origProjPrePhysics  = reinterpret_cast<EntityUpdateFn>(origProjPrePhysics);
    g_origProjPostPhysics = reinterpret_cast<EntityUpdateFn>(origProjPostPhysics);
    g_origProjFrameInterp = reinterpret_cast<EntityUpdateFn>(origProjFrameInterp);
    g_origHeliDtor        = reinterpret_cast<DeletingDtorFn>(origHeliDtor);
    g_origHeliOnInit      = reinterpret_cast<OnInitFn>(origHeliOnInit);
    g_origHeliOnDeinit    = reinterpret_cast<OnDeinitFn>(origHeliOnDeinit);

    ru::log::Info(
        "HelicopterInterpolation: enabled physics-isolated frame interpolation on "
        "ClientVehicleWeaponProjectileEntity (0x%llX) + ClientAttackHeliEntity local-gimbal spotlight/PreSim (0x%llX).",
        static_cast<unsigned long long>(kVtableProjectileEntity),
        static_cast<unsigned long long>(kVtableAttackHeliEntity));
}

void ShutdownHelicopterInterpolation() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    // Restore all patched .rdata vtable slots in reverse order before DLL unload.
    for (size_t i = g_patchedVtableSlotCount; i > 0u; --i) {
        const PatchedVtableSlot& entry = g_patchedVtableSlots[i - 1u];
        if (entry.slotAddr != 0ULL && entry.origFunc != nullptr) {
            ru::mem::PatchVtableSlot(entry.slotAddr, entry.origFunc, nullptr);
        }
        g_patchedVtableSlots[i - 1u] = PatchedVtableSlot{};
    }
    g_patchedVtableSlotCount = 0;

    MH_DisableHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
    MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHeliUpdate));
    g_origHeliUpdate = nullptr;

    std::vector<void*> projectilesToRestore;
    AcquireSRWLockExclusive(&g_heliLinkLock);
    projectilesToRestore.swap(g_activeProjectiles);
    g_activeHelis.clear();
    g_heliLinks.clear();
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    for (void* proj : projectilesToRestore) {
        if (ProjectileInterpState* st = g_projectileStates.Find(proj)) {
            if (st->hasSimTransform && st->visualApplied) {
                RestoreSimTransformOnShutdownSeh(proj, st->currSimTransform);
                st->visualApplied = false;
            }
        }
    }

    g_projectileStates.Clear();
}

} // namespace ru::interp
