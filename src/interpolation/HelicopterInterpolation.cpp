// SPDX-License-Identifier: MIT
#include "interpolation/HelicopterInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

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
constexpr uintptr_t kVtableHeliRepComp      = 0x141572070ULL; // fb::ClientVehicleHeliProjectileReplicationComponent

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

// ClientVehicleHeliProjectileReplicationComponent virtual method (vt[42] @ 0x1415721C0)
constexpr uintptr_t kAddrHeliRepApplyState            = 0x1408FF5F0ULL;
constexpr uintptr_t kAddrHeliRepApplyStateEnd         = 0x1408FF660ULL;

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
constexpr size_t kSlotHeliRepApplyState            = 42; // +0x150 on ClientVehicleHeliProjectileReplicationComponent
constexpr size_t kMinProjVtableSlots               = 42;
constexpr size_t kMinHeliVtableSlots               = 17;
constexpr size_t kMinHeliRepVtableSlots            = 43;

// ClientVehicleWeaponProjectileEntity verified struct offsets
constexpr size_t kOffProjIsLocalOwner = 0x80CULL; // uint8_t (1 = local player owned, 0 = AI pursuit / remote ghost)

// ClientVehicleHeliProjectileReplicationComponent verified struct offsets
constexpr size_t kOffRepOwnerProjectile     = 0x60ULL;  // ClientVehicleWeaponProjectileEntity*
constexpr size_t kOffRepHeliWeakPtr         = 0xE0ULL;  // WeakPtr slot -> *(uintptr_t*)w - 8 == ClientAttackHeliEntity*
constexpr size_t kOffRepGroundWashTransform = 0x130ULL; // fb::LinearTransform (0x130..0x16F, world-space ground wash)

// ClientAttackHeliEntity verified struct offsets
constexpr size_t kOffHeliSpotlightWorldTransform = 0x4E0ULL; // fb::LinearTransform (0x4E0..0x51F, world space)
constexpr size_t kOffHeliSpotlightGimbalPart     = 0x568ULL; // PartComponent* (Inst#13 spotlight gimbal housing)
constexpr size_t kOffHeliSpotlightOutProp        = 0x5B0ULL; // CacheData* tagged output property handle (heli_spotlight)
constexpr size_t kOffHeliGroundWashOutProp       = 0x5B8ULL; // CacheData* tagged output property handle (ground rotor wash)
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
constexpr uint8_t kSigHeliRepApplyState[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0xE8, 0xB2, 0xB6, 0xE7, 0xFF, 0x48, 0x8B,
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

    // Linked ClientAttackHeliEntity mount-relative spotlight gimbal history:
    //   mountRelGimbal = worldSpot_at_0x4E0 * InverseRigid(projAuthSimT)
    // Captures both local gimbal motion AND PartComponentData[13] ([heli + 0x568]) nose-mount
    // offset identically for local player ([proj+0x80c]==1) and AI pursuit ([proj+0x80c]==0) helis.
    fb::Quat prevMountRelSpotRot{};
    fb::Quat currMountRelSpotRot{};
    fb::Vec3 prevMountRelSpotPos{};
    fb::Vec3 currMountRelSpotPos{};
    fb::Quat stagedMountRelSpotRot{};
    fb::Vec3 stagedMountRelSpotPos{};
    uint32_t spotTransWTag = 0;

    // Linked ClientAttackHeliEntity world-space ground rotor-wash transform history ([heli + 0x5B8]).
    fb::Quat prevGroundWashRot{};
    fb::Quat currGroundWashRot{};
    fb::Vec3 prevGroundWashPos{};
    fb::Vec3 currGroundWashPos{};
    fb::Quat stagedGroundWashRot{};
    fb::Vec3 stagedGroundWashPos{};
    uint32_t washTransWTag = 0;

    void*    linkedHeli            = nullptr;
    fb::uint lastTick              = 0;
    bool     initialized           = false;
    bool     hasSimTransform       = false;
    bool     visualApplied         = false;
    bool     spotInitialized       = false;
    bool     hasStagedSpot         = false;
    bool     groundWashInitialized = false;
    bool     hasStagedGroundWash   = false;
};

using DeletingDtorFn       = void*(__fastcall*)(void* self, uintptr_t flags);
using OnInitFn             = void(__fastcall*)(void* self, void* initInfo);
using OnDeinitFn           = void(__fastcall*)(void* self, void* deinitInfo);
using EntityUpdateFn       = void(__fastcall*)(void* self, const fb::EntityUpdateInfo& info);
using HeliRepApplyStateFn  = void(__fastcall*)(void* repComp);
using GetTransformOutFn    = void(__fastcall*)(const void* self, fb::LinearTransform& outTransform);
using SetTransformImplFn   = void(__fastcall*)(void* self, const fb::LinearTransform& inTransform, bool notifyPhysics);
using PropNotifyFn         = void(__fastcall*)(void* propHandle, bool notifyFlag);

std::atomic<DeletingDtorFn>      g_origProjDtor{nullptr};
std::atomic<OnInitFn>            g_origProjOnInit{nullptr};
std::atomic<OnDeinitFn>          g_origProjOnDeinit{nullptr};
std::atomic<EntityUpdateFn>      g_origProjPrePhysics{nullptr};
std::atomic<EntityUpdateFn>      g_origProjPostPhysics{nullptr};
std::atomic<EntityUpdateFn>      g_origProjFrameInterp{nullptr};

std::atomic<DeletingDtorFn>      g_origHeliDtor{nullptr};
std::atomic<OnInitFn>            g_origHeliOnInit{nullptr};
std::atomic<OnDeinitFn>          g_origHeliOnDeinit{nullptr};
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookInline> g_heliUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_heliPidAlphaClampHook{};
std::atomic<HeliRepApplyStateFn> g_origHeliRepApplyState{nullptr};

// AIW-01: Attack Helicopter flight PID (sub_140883CB0, .pdata 0x140883CB0..0x140884EE4):
// 0x1408845D4 multiplies dt by 30.0f and 0x1408845E7 computes 1.0f - (dt * 30.0f) without clamping,
// flipping the PID smoothing weight negative on any hitch > 33.3 ms.
constexpr uintptr_t kAddrHeliPidStart         = 0x140883CB0ULL;
constexpr uintptr_t kAddrHeliPidEnd           = 0x140884EE4ULL;
constexpr uintptr_t kAddrHeliPidAlphaSite     = 0x1408845DCULL;
constexpr uint8_t   kSigHeliPidAlpha[8]       = {
    0x0F, 0x5D, 0xE3,                         // minps xmm4, xmm3
    0x0F, 0x29, 0x64, 0x24, 0x40,             // movaps [rsp + 0x40], xmm4
};

std::atomic<uint32_t> g_activeHookCalls{0};
struct ScopedHeliHookCall {
    ScopedHeliHookCall() noexcept { g_activeHookCalls.fetch_add(1U, std::memory_order_acq_rel); }
    ~ScopedHeliHookCall() noexcept { g_activeHookCalls.fetch_sub(1U, std::memory_order_acq_rel); }
};

struct PatchedVtableSlot {
    uintptr_t slotAddr = 0;
    void*     origFunc = nullptr;
};

constexpr size_t  kMaxPatchedVtableSlots = 17;
PatchedVtableSlot g_patchedVtableSlots[kMaxPatchedVtableSlots]{};
size_t            g_patchedVtableSlotCount = 0;

std::atomic<bool> g_installed{false};

ru::NoDestruct<ru::SideTable<void, ProjectileInterpState>> g_projectileStates{};

// Bidirectional active helicopter & projectile tracker (typically 0..2 live helicopters in the world)
SRWLOCK g_heliLinkLock = SRWLOCK_INIT;
ru::NoDestruct<std::vector<void*>> g_activeHelis{};
ru::NoDestruct<std::vector<void*>> g_activeProjectiles{};

struct HeliLinkPair {
    void* heli = nullptr;
    void* proj = nullptr;
};
ru::NoDestruct<std::vector<HeliLinkPair>> g_heliLinks{};
static_assert(std::is_trivially_destructible_v<decltype(g_projectileStates)>);
static_assert(std::is_trivially_destructible_v<decltype(g_activeHelis)>);
static_assert(std::is_trivially_destructible_v<decltype(g_activeProjectiles)>);
static_assert(std::is_trivially_destructible_v<decltype(g_heliLinks)>);

// ============================================================================
// Verification, Math Safety & SEH Helpers
// ============================================================================

inline bool IsVisualFrameInterpolationEnabled() {
    constexpr uintptr_t kSettingsManagerPtrAddr = 0x141CACD28ULL;
    auto* cachedClientSettings = reinterpret_cast<uintptr_t*>(0x141A4A8D0ULL);
    constexpr uintptr_t kClientSettingsTypeInfo = 0x141F717F0ULL;
    using GetContainerFn = char*(__fastcall*)(uintptr_t, uintptr_t);
    auto getContainer = reinterpret_cast<GetContainerFn>(0x14016FAC0ULL);

    char* container = reinterpret_cast<char*>(*cachedClientSettings);
    if (!container) {
        const uintptr_t settingsMgr = *reinterpret_cast<const uintptr_t*>(kSettingsManagerPtrAddr);
        if (ru::seh::IsPlausibleUserPtr(settingsMgr)) {
            container = getContainer(settingsMgr, kClientSettingsTypeInfo);
            *cachedClientSettings = reinterpret_cast<uintptr_t>(container);
        }
    }
    return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(container)) &&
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

inline bool IsOrthonormalBasis(const fb::LinearTransform& t) noexcept {
    const float l2 = t.left.lengthSq();
    const float u2 = t.up.lengthSq();
    const float f2 = t.forward.lengthSq();
    return std::isfinite(l2) && std::isfinite(u2) && std::isfinite(f2) &&
           l2 > 0.5f && l2 < 2.0f &&
           u2 > 0.5f && u2 < 2.0f &&
           f2 > 0.5f && f2 < 2.0f;
}

inline fb::LinearTransform InverseRigidTransform(const fb::LinearTransform& t) noexcept {
    const fb::Vec3 invLeft(t.left.x, t.up.x, t.forward.x);
    const fb::Vec3 invUp(t.left.y, t.up.y, t.forward.y);
    const fb::Vec3 invFwd(t.left.z, t.up.z, t.forward.z);
    const float tx = -(t.trans.x * t.left.x + t.trans.y * t.left.y + t.trans.z * t.left.z);
    const float ty = -(t.trans.x * t.up.x + t.trans.y * t.up.y + t.trans.z * t.up.z);
    const float tz = -(t.trans.x * t.forward.x + t.trans.y * t.forward.y + t.trans.z * t.forward.z);
    return fb::LinearTransform(invLeft, invUp, invFwd, fb::Vec3(tx, ty, tz));
}

inline bool IsNonZeroOriginTransform(const fb::LinearTransform& t) noexcept {
    const float distSq =
        t.trans.x * t.trans.x +
        t.trans.y * t.trans.y +
        t.trans.z * t.trans.z;
    return std::isfinite(distSq) && distSq > 1e-4f;
}

// Pure-POD SEH read of [proj + 0x80C] (m_isLocalOwner).
bool ReadProjIsLocalOwnerSeh(const void* proj, uint8_t& outIsLocalOwner) noexcept {
    outIsLocalOwner = 0;
    const auto projAddr = reinterpret_cast<uintptr_t>(proj);
    if (!ru::seh::IsPlausibleUserPtr(projAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(projAddr) != kVtableProjectileEntity) {
            return false;
        }
        outIsLocalOwner = *reinterpret_cast<const uint8_t*>(projAddr + kOffProjIsLocalOwner);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outIsLocalOwner = 0;
        return false;
    }
}

// Resolves ClientAttackHeliEntity's linked ClientVehicleWeaponProjectileEntity* via WeakPtr at [heli + 0x5E0].
void* ResolveHeliProjectileWeakPtrSeh(void* heli) noexcept {
    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!ru::seh::IsPlausibleUserPtr(heliAddr)) {
        return nullptr;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliProjectileWeakPtr);
        if (!ru::seh::IsPlausibleUserPtr(weakSlot)) {
            return nullptr;
        }
        const uintptr_t token = *reinterpret_cast<const uintptr_t*>(weakSlot);
        if (!ru::seh::IsPlausibleUserPtr(token) || token < 8ULL) {
            return nullptr;
        }
        const uintptr_t projAddr = token - 8ULL;
        if (!ru::seh::IsPlausibleUserPtr(projAddr)) {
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

// Pure-POD SEH read of replicated police pursuit helicopter context inside
// ClientVehicleHeliProjectileReplicationComponent::vt[42] (0x1408FF5F0):
//   - Owner projectile [repComp + 0x60] with [proj + 0x80C] == 0
//   - Linked ClientAttackHeliEntity via weak ptr [repComp + 0xE0] -> (*weakSlot) - 8
//   - World spotlight transform [heli + 0x4E0..0x51F] (when [heli + 0x568] & [heli + 0x5B0] are active)
//   - World ground rotor-wash transform [repComp + 0x130..0x16F] (when [heli + 0x5B8] is active)
bool ReadHeliRepApplyContextSeh(
    const void* repComp,
    void*& outProj,
    void*& outHeli,
    fb::LinearTransform& outWorldSpot,
    bool& outHasSpot,
    uint32_t& outSpotWTag,
    fb::LinearTransform& outGroundWash,
    bool& outHasGroundWash,
    uint32_t& outWashWTag) noexcept {
    outProj          = nullptr;
    outHeli          = nullptr;
    outHasSpot       = false;
    outSpotWTag      = 0;
    outHasGroundWash = false;
    outWashWTag      = 0;

    const auto repAddr = reinterpret_cast<uintptr_t>(repComp);
    if (!ru::seh::IsPlausibleUserPtr(repAddr)) {
        return false;
    }

    uintptr_t projAddr     = 0;
    uintptr_t heliAddr     = 0;
    bool      rawHasSpot   = false;
    bool      rawHasWash   = false;
    fb::LinearTransform worldSpot{};
    fb::LinearTransform groundWash{};

    __try {
        if (*reinterpret_cast<const uintptr_t*>(repAddr) != kVtableHeliRepComp) {
            return false;
        }
        projAddr = *reinterpret_cast<const uintptr_t*>(repAddr + kOffRepOwnerProjectile);
        if (!ru::seh::IsPlausibleUserPtr(projAddr) ||
            *reinterpret_cast<const uintptr_t*>(projAddr) != kVtableProjectileEntity) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(projAddr + kOffProjIsLocalOwner) != 0u) {
            return false;
        }
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(repAddr + kOffRepHeliWeakPtr);
        if (!ru::seh::IsPlausibleUserPtr(weakSlot)) {
            return false;
        }
        const uintptr_t token = *reinterpret_cast<const uintptr_t*>(weakSlot);
        if (!ru::seh::IsPlausibleUserPtr(token) || token < 8ULL) {
            return false;
        }
        heliAddr = token - 8ULL;
        if (!ru::seh::IsPlausibleUserPtr(heliAddr) ||
            *reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }

        const uintptr_t gimbalPart = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightGimbalPart);
        const uintptr_t spotProp   = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightOutProp);
        if (ru::seh::IsPlausibleUserPtr(gimbalPart) && ru::seh::IsPlausibleUserPtr(spotProp)) {
            const uintptr_t rawSpot = *reinterpret_cast<const uintptr_t*>(spotProp);
            if ((rawSpot & 1ULL) != 0ULL && ru::seh::IsPlausibleUserPtr(rawSpot & ~3ULL)) {
                std::memcpy(&worldSpot,
                            reinterpret_cast<const void*>(heliAddr + kOffHeliSpotlightWorldTransform),
                            sizeof(fb::LinearTransform));
                rawHasSpot = true;
            }
        }

        const uintptr_t washProp = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliGroundWashOutProp);
        if (ru::seh::IsPlausibleUserPtr(washProp)) {
            const uintptr_t rawWash = *reinterpret_cast<const uintptr_t*>(washProp);
            if ((rawWash & 1ULL) != 0ULL && ru::seh::IsPlausibleUserPtr(rawWash & ~3ULL)) {
                std::memcpy(&groundWash,
                            reinterpret_cast<const void*>(repAddr + kOffRepGroundWashTransform),
                            sizeof(fb::LinearTransform));
                rawHasWash = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    outProj = reinterpret_cast<void*>(projAddr);
    outHeli = reinterpret_cast<void*>(heliAddr);

    if (rawHasSpot && fb::IsFiniteLinearTransform(worldSpot) && IsNonZeroOriginTransform(worldSpot)) {
        outWorldSpot = worldSpot;
        outSpotWTag  = worldSpot.trans.simdValue.m128_u32[3];
        outHasSpot   = true;
    }
    if (rawHasWash && fb::IsFiniteLinearTransform(groundWash) && IsNonZeroOriginTransform(groundWash)) {
        outGroundWash    = groundWash;
        outWashWTag      = groundWash.trans.simdValue.m128_u32[3];
        outHasGroundWash = true;
    }
    return true;
}

// Pure-POD SEH read of world spotlight [heli + 0x4E0..0x51F] and ground wash [heli + 0x5B8]
// immediately after local ClientAttackHeliEntity::update (0x14088D260) runs.
bool ReadHeliWorldSpotlightAndWashSeh(
    const void* heli,
    fb::LinearTransform& outWorldSpot,
    bool& outHasSpot,
    uint32_t& outSpotWTag,
    fb::LinearTransform& outGroundWash,
    bool& outHasGroundWash,
    uint32_t& outWashWTag) noexcept {
    outHasSpot       = false;
    outSpotWTag      = 0;
    outHasGroundWash = false;
    outWashWTag      = 0;

    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!ru::seh::IsPlausibleUserPtr(heliAddr)) {
        return false;
    }

    bool rawHasSpot = false;
    bool rawHasWash = false;
    fb::LinearTransform worldSpot{};
    fb::LinearTransform groundWash{};

    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t gimbalPart = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightGimbalPart);
        const uintptr_t spotProp   = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightOutProp);
        if (ru::seh::IsPlausibleUserPtr(gimbalPart) && ru::seh::IsPlausibleUserPtr(spotProp)) {
            const uintptr_t rawSpot = *reinterpret_cast<const uintptr_t*>(spotProp);
            if ((rawSpot & 1ULL) != 0ULL && ru::seh::IsPlausibleUserPtr(rawSpot & ~3ULL)) {
                std::memcpy(&worldSpot,
                            reinterpret_cast<const void*>(heliAddr + kOffHeliSpotlightWorldTransform),
                            sizeof(fb::LinearTransform));
                rawHasSpot = true;
            }
        }

        const uintptr_t washProp = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliGroundWashOutProp);
        if (ru::seh::IsPlausibleUserPtr(washProp)) {
            const uintptr_t rawWash = *reinterpret_cast<const uintptr_t*>(washProp);
            const uintptr_t washDst = rawWash & ~3ULL;
            if ((rawWash & 1ULL) != 0ULL && ru::seh::IsPlausibleUserPtr(washDst)) {
                std::memcpy(&groundWash,
                            reinterpret_cast<const void*>(washDst),
                            sizeof(fb::LinearTransform));
                rawHasWash = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (rawHasSpot && fb::IsFiniteLinearTransform(worldSpot) && IsNonZeroOriginTransform(worldSpot)) {
        outWorldSpot = worldSpot;
        outSpotWTag  = worldSpot.trans.simdValue.m128_u32[3];
        outHasSpot   = true;
    }
    if (rawHasWash && fb::IsFiniteLinearTransform(groundWash) && IsNonZeroOriginTransform(groundWash)) {
        outGroundWash    = groundWash;
        outWashWTag      = groundWash.trans.simdValue.m128_u32[3];
        outHasGroundWash = true;
    }
    return outHasSpot || outHasGroundWash;
}

bool WriteHeliSpotlightWorldAndPropSeh(
    void* heli,
    const fb::LinearTransform& transform,
    uintptr_t& outPropHandle,
    bool& outNotify) noexcept {
    outPropHandle = 0;
    outNotify     = false;

    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!ru::seh::IsPlausibleUserPtr(heliAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliSpotlightOutProp);
        if (!ru::seh::IsPlausibleUserPtr(propHandle)) {
            return false;
        }
        const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
        const uintptr_t dstAddr = raw & ~3ULL;
        if ((raw & 1ULL) == 0ULL || !ru::seh::IsPlausibleUserPtr(dstAddr)) {
            return false;
        }
        std::memcpy(reinterpret_cast<void*>(heliAddr + kOffHeliSpotlightWorldTransform),
                    &transform,
                    sizeof(fb::LinearTransform));
        *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
        std::memcpy(reinterpret_cast<void*>(dstAddr), &transform, sizeof(fb::LinearTransform));
        outPropHandle = propHandle;
        outNotify     = false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outPropHandle = 0;
        outNotify     = false;
        return false;
    }
}

bool WriteHeliGroundWashOutPropSeh(
    void* heli,
    const fb::LinearTransform& transform,
    uintptr_t& outPropHandle,
    bool& outNotify) noexcept {
    outPropHandle = 0;
    outNotify     = false;

    const auto heliAddr = reinterpret_cast<uintptr_t>(heli);
    if (!ru::seh::IsPlausibleUserPtr(heliAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(heliAddr) != kVtableAttackHeliEntity) {
            return false;
        }
        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(heliAddr + kOffHeliGroundWashOutProp);
        if (!ru::seh::IsPlausibleUserPtr(propHandle)) {
            return false;
        }
        const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
        const uintptr_t dstAddr = raw & ~3ULL;
        if ((raw & 1ULL) == 0ULL || !ru::seh::IsPlausibleUserPtr(dstAddr)) {
            return false;
        }
        *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
        std::memcpy(reinterpret_cast<void*>(dstAddr), &transform, sizeof(fb::LinearTransform));
        outPropHandle = propHandle;
        outNotify     = false;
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
    for (void* active : *g_activeHelis) {
        if (active == heli) {
            heliActive = true;
            break;
        }
    }
    bool pairLinked = false;
    if (heliActive) {
        for (const HeliLinkPair& pair : *g_heliLinks) {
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
    if (std::find(g_activeHelis->begin(), g_activeHelis->end(), heli) == g_activeHelis->end()) {
        g_activeHelis->push_back(heli);
    }
    if (proj) {
        bool updated = false;
        for (HeliLinkPair& pair : *g_heliLinks) {
            if (pair.heli == heli) {
                pair.proj = proj;
                updated = true;
                break;
            }
        }
        if (!updated) {
            g_heliLinks->push_back(HeliLinkPair{heli, proj});
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (proj) {
        g_projectileStates->WithFoundMut(proj, [heli](ProjectileInterpState& st) {
            if (st.linkedHeli != heli) {
                st.linkedHeli            = heli;
                st.spotInitialized       = false;
                st.hasStagedSpot         = false;
                st.groundWashInitialized = false;
                st.hasStagedGroundWash   = false;
            }
        });
    }
}

void UnlinkHeli(void* heli) {
    if (!heli) {
        return;
    }

    void* oldProj = nullptr;
    AcquireSRWLockExclusive(&g_heliLinkLock);
    g_activeHelis->erase(std::remove(g_activeHelis->begin(), g_activeHelis->end(), heli), g_activeHelis->end());
    for (auto it = g_heliLinks->begin(); it != g_heliLinks->end();) {
        if (it->heli == heli) {
            oldProj = it->proj;
            it = g_heliLinks->erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (oldProj) {
        g_projectileStates->WithFoundMut(oldProj, [heli](ProjectileInterpState& st) {
            if (st.linkedHeli == heli) {
                st.linkedHeli            = nullptr;
                st.spotInitialized       = false;
                st.hasStagedSpot         = false;
                st.groundWashInitialized = false;
                st.hasStagedGroundWash   = false;
            }
        });
    }
}

void TrackActiveProjectile(void* proj) {
    if (!proj) {
        return;
    }
    AcquireSRWLockExclusive(&g_heliLinkLock);
    if (std::find(g_activeProjectiles->begin(), g_activeProjectiles->end(), proj) == g_activeProjectiles->end()) {
        g_activeProjectiles->push_back(proj);
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);
}

void UnlinkProjectile(void* proj) {
    if (!proj) {
        return;
    }
    AcquireSRWLockExclusive(&g_heliLinkLock);
    g_activeProjectiles->erase(
        std::remove(g_activeProjectiles->begin(), g_activeProjectiles->end(), proj),
        g_activeProjectiles->end());
    for (auto it = g_heliLinks->begin(); it != g_heliLinks->end();) {
        if (it->proj == proj) {
            it = g_heliLinks->erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);
    g_projectileStates->Erase(proj);
}

void* FindOrBindHeliForProjectile(void* proj, ProjectileInterpState& st) {
    void* matchedHeli = nullptr;

    AcquireSRWLockExclusive(&g_heliLinkLock);
    // 1. Check existing verified link
    for (const HeliLinkPair& pair : *g_heliLinks) {
        if (pair.proj == proj) {
            matchedHeli = pair.heli;
            break;
        }
    }
    // 2. If not linked yet, probe active helicopters (typically 0..2 entries) in case
    //    ClientAttackHeliEntity::onInit ran before the projectile weak-ptr was populated.
    if (!matchedHeli) {
        for (void* heli : *g_activeHelis) {
            if (ResolveHeliProjectileWeakPtrSeh(heli) == proj) {
                matchedHeli = heli;
                bool updated = false;
                for (HeliLinkPair& pair : *g_heliLinks) {
                    if (pair.heli == heli) {
                        pair.proj = proj;
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    g_heliLinks->push_back(HeliLinkPair{heli, proj});
                }
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (st.linkedHeli != matchedHeli) {
        st.linkedHeli            = matchedHeli;
        st.spotInitialized       = false;
        st.hasStagedSpot         = false;
        st.groundWashInitialized = false;
        st.hasStagedGroundWash   = false;
    }
    return matchedHeli;
}

bool IsHeliStillActive(void* heli) noexcept {
    if (!heli) {
        return false;
    }
    AcquireSRWLockShared(&g_heliLinkLock);
    const bool found = std::find(g_activeHelis->begin(), g_activeHelis->end(), heli) != g_activeHelis->end();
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
    bool needRestore = false;
    fb::LinearTransform restoreT(fb::LinearTransform::Identity);
    g_projectileStates->WithFoundMut(proj, [&](ProjectileInterpState& st) {
        if (st.hasSimTransform && st.visualApplied) {
            restoreT = st.currSimTransform;
            st.visualApplied = false;
            needRestore = true;
        }
    });
    if (needRestore) {
        SetTransformNoNotify(proj, restoreT);
    }
}

// Stages mount-offset-exact relative spotlight gimbal + world-space ground rotor-wash samples
// while [proj + 0x38] is at the exact authoritative transform that produced worldSpot:
//   - Local player heli ([proj+0x80c]==1): called immediately after g_origHeliUpdate (PreSim).
//   - AI police pursuit heli ([proj+0x80c]==0): called immediately after g_origHeliRepApplyState (PostPhysics).
void StageHeliSpotlightAndWash(
    void* proj,
    void* heli,
    const fb::LinearTransform& projAuthSimT,
    bool hasSpot,
    const fb::LinearTransform& worldSpot,
    uint32_t spotWTag,
    bool hasGroundWash,
    const fb::LinearTransform& groundWash,
    uint32_t washWTag) {
    if (!proj || !heli || !fb::IsFiniteLinearTransform(projAuthSimT) || !IsOrthonormalBasis(projAuthSimT)) {
        return;
    }

    g_projectileStates->WithOrCreateMut(proj, [&](ProjectileInterpState& st) {
        if (st.linkedHeli != heli) {
            st.linkedHeli            = heli;
            st.spotInitialized       = false;
            st.hasStagedSpot         = false;
            st.groundWashInitialized = false;
            st.hasStagedGroundWash   = false;
        }

        if (hasSpot) {
            // Row-vector composition: worldSpot == mountRelGimbal * projAuthSimT
            // => mountRelGimbal == worldSpot * InverseRigid(projAuthSimT).
            // Preserves PartComponentData[13] ([heli + 0x568]) nose-gimbal mount offset identically
            // for both player-deployed and AI police pursuit helicopters.
            const fb::LinearTransform invProj = InverseRigidTransform(projAuthSimT);
            const fb::LinearTransform mountRelGimbal = worldSpot * invProj;
            if (fb::IsFiniteLinearTransform(mountRelGimbal)) {
                const fb::Vec3 relPos = mountRelGimbal.trans;
                const fb::Quat relRot = fb::normalize(fb::Quat(mountRelGimbal));
                if (fb::IsFiniteVec3(relPos) && fb::IsFiniteQuat(relRot)) {
                    st.stagedMountRelSpotPos = relPos;
                    st.stagedMountRelSpotRot = relRot;
                    st.spotTransWTag         = spotWTag;
                    st.hasStagedSpot         = true;
                }
            }
        }

        if (hasGroundWash) {
            const fb::Vec3 washPos = groundWash.trans;
            const fb::Quat washRot = fb::normalize(fb::Quat(groundWash));
            if (fb::IsFiniteVec3(washPos) && fb::IsFiniteQuat(washRot)) {
                st.stagedGroundWashPos = washPos;
                st.stagedGroundWashRot = washRot;
                st.washTransWTag       = washWTag;
                st.hasStagedGroundWash = true;
            }
        } else {
            st.hasStagedGroundWash   = false;
            st.groundWashInitialized = false;
        }
    });
}

void CommitStagedHeliSamples(
    void* proj,
    ProjectileInterpState& st,
    bool snapNow,
    bool newSimTick) {
    if (!st.linkedHeli) {
        FindOrBindHeliForProjectile(proj, st);
    }

    if (st.hasStagedSpot) {
        const bool snapSpot = !st.spotInitialized || snapNow ||
                              (st.stagedMountRelSpotPos.distanceSq(st.currMountRelSpotPos) > kProjectileTeleportDistSq);
        if (snapSpot) {
            st.prevMountRelSpotPos = st.stagedMountRelSpotPos;
            st.currMountRelSpotPos = st.stagedMountRelSpotPos;
            st.prevMountRelSpotRot = st.stagedMountRelSpotRot;
            st.currMountRelSpotRot = st.stagedMountRelSpotRot;
            st.spotInitialized     = true;
        } else if (newSimTick) {
            st.prevMountRelSpotPos = st.currMountRelSpotPos;
            st.prevMountRelSpotRot = st.currMountRelSpotRot;
            st.currMountRelSpotPos = st.stagedMountRelSpotPos;
            st.currMountRelSpotRot = st.stagedMountRelSpotRot;
        } else {
            st.currMountRelSpotPos = st.stagedMountRelSpotPos;
            st.currMountRelSpotRot = st.stagedMountRelSpotRot;
        }
        st.hasStagedSpot = false;
    }

    if (st.hasStagedGroundWash) {
        const bool snapWash = !st.groundWashInitialized || snapNow ||
                              (st.stagedGroundWashPos.distanceSq(st.currGroundWashPos) > kProjectileTeleportDistSq);
        if (snapWash) {
            st.prevGroundWashPos     = st.stagedGroundWashPos;
            st.currGroundWashPos     = st.stagedGroundWashPos;
            st.prevGroundWashRot     = st.stagedGroundWashRot;
            st.currGroundWashRot     = st.stagedGroundWashRot;
            st.groundWashInitialized = true;
        } else if (newSimTick) {
            st.prevGroundWashPos = st.currGroundWashPos;
            st.prevGroundWashRot = st.currGroundWashRot;
            st.currGroundWashPos = st.stagedGroundWashPos;
            st.currGroundWashRot = st.stagedGroundWashRot;
        } else {
            st.currGroundWashPos = st.stagedGroundWashPos;
            st.currGroundWashRot = st.stagedGroundWashRot;
        }
        st.hasStagedGroundWash = false;
    }
}

void UpdateInterpolatedSpotlights(
    const ProjectileInterpState& st,
    const fb::LinearTransform& interpProjT,
    float alpha) {
    if (!st.linkedHeli || !IsHeliStillActive(st.linkedHeli)) {
        return;
    }

    if (st.spotInitialized) {
        const fb::Vec3 interpRelPos(fb::VecLerp(st.prevMountRelSpotPos, st.currMountRelSpotPos, alpha));
        const fb::Quat interpRelRot = fb::slerp(st.prevMountRelSpotRot, st.currMountRelSpotRot, alpha);
        if (fb::IsFiniteVec3(interpRelPos) && fb::IsFiniteQuat(interpRelRot)) {
            const fb::LinearTransform interpMountRel(interpRelRot, interpRelPos);
            if (fb::IsFiniteLinearTransform(interpMountRel)) {
                // Row-vector composition: worldSpot = interpMountRel * interpProjT.
                fb::LinearTransform interpSpotWorld = interpMountRel * interpProjT;
                if (fb::IsFiniteLinearTransform(interpSpotWorld)) {
                    interpSpotWorld.trans.simdValue.m128_u32[3] = st.spotTransWTag;

                    uintptr_t propHandle = 0;
                    bool      notifyFlag = false;
                    if (WriteHeliSpotlightWorldAndPropSeh(st.linkedHeli, interpSpotWorld, propHandle, notifyFlag) &&
                        propHandle != 0ULL) {
                        reinterpret_cast<PropNotifyFn>(kFnPropNotify)(reinterpret_cast<void*>(propHandle), notifyFlag);
                    }
                }
            }
        }
    }

    if (st.groundWashInitialized) {
        const fb::Vec3 interpWashPos(fb::VecLerp(st.prevGroundWashPos, st.currGroundWashPos, alpha));
        const fb::Quat interpWashRot = fb::slerp(st.prevGroundWashRot, st.currGroundWashRot, alpha);
        if (fb::IsFiniteVec3(interpWashPos) && fb::IsFiniteQuat(interpWashRot)) {
            fb::LinearTransform interpWashWorld(interpWashRot, interpWashPos);
            if (fb::IsFiniteLinearTransform(interpWashWorld)) {
                interpWashWorld.trans.simdValue.m128_u32[3] = st.washTransWTag;

                uintptr_t propHandle = 0;
                bool      notifyFlag = false;
                if (WriteHeliGroundWashOutPropSeh(st.linkedHeli, interpWashWorld, propHandle, notifyFlag) &&
                    propHandle != 0ULL) {
                    reinterpret_cast<PropNotifyFn>(kFnPropNotify)(reinterpret_cast<void*>(propHandle), notifyFlag);
                }
            }
        }
    }
}

void ApplyProjectileVisualInterpolation(void* self, ProjectileInterpState& st, float rawFactor) {
    if (!std::isfinite(rawFactor)) {
        return;
    }

    const float alpha = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec3 interpPos(fb::VecLerp(st.prevPos, st.currPos, alpha));
    const fb::Quat interpRot = fb::slerp(st.prevRot, st.currRot, alpha);
    if (!fb::IsFiniteVec3(interpPos) || !fb::IsFiniteQuat(interpRot)) {
        return;
    }

    const fb::LinearTransform interpT(interpRot, interpPos);
    if (!fb::IsFiniteLinearTransform(interpT)) {
        return;
    }

    SetTransformNoNotify(self, interpT);
    st.visualApplied = true;

    UpdateInterpolatedSpotlights(st, interpT, alpha);
}

// ============================================================================
// ClientVehicleWeaponProjectileEntity Vtable Hooks (0x141521110 + MI Sub-Vtables)
// ============================================================================

void* __fastcall hkProjDeletingDtor(void* self, uintptr_t flags) {
    ScopedHeliHookCall activeGuard;
    UnlinkProjectile(self);
    const DeletingDtorFn orig = g_origProjDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

template <size_t SubOffset>
void* __fastcall hkProjSubDeletingDtor(void* subSelf, uintptr_t flags) {
    ScopedHeliHookCall activeGuard;
    if (!subSelf) {
        return nullptr;
    }
    void* primarySelf = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    UnlinkProjectile(primarySelf);
    const DeletingDtorFn orig = g_origProjDtor.load(std::memory_order_acquire);
    return orig ? orig(primarySelf, flags) : nullptr;
}

void __fastcall hkProjOnInit(void* self, void* initInfo) {
    ScopedHeliHookCall activeGuard;
    // Clear any stale SideTable state if Frostbite's MemoryArena reused this entity address.
    UnlinkProjectile(self);
    if (const OnInitFn orig = g_origProjOnInit.load(std::memory_order_acquire)) {
        orig(self, initInfo);
    }
}

void __fastcall hkProjOnDeinit(void* self, void* deinitInfo) {
    ScopedHeliHookCall activeGuard;
    UnlinkProjectile(self);
    if (const OnDeinitFn orig = g_origProjOnDeinit.load(std::memory_order_acquire)) {
        orig(self, deinitInfo);
    }
}

void __fastcall hkProjPrePhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    ScopedHeliHookCall activeGuard;
    // Restore authoritative 30 Hz sim transform before PrePhysics components step.
    RestoreSimTransformIfApplied(self);
    if (const EntityUpdateFn orig = g_origProjPrePhysics.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void __fastcall hkProjPostPhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    ScopedHeliHookCall activeGuard;
    // Belt-and-suspenders restore in case prePhysicsUpdate did not run for this tick.
    RestoreSimTransformIfApplied(self);

    if (const EntityUpdateFn orig = g_origProjPostPhysics.load(std::memory_order_acquire)) {
        orig(self, info);
    }

    fb::LinearTransform simT(fb::LinearTransform::Identity);
    QuerySpatialTransform(self, simT);
    if (!fb::IsFiniteLinearTransform(simT)) {
        return;
    }

    const fb::Vec3 newPos = simT.trans;
    const fb::Quat newRot = fb::normalize(fb::Quat(simT));
    if (!fb::IsFiniteVec3(newPos) || !fb::IsFiniteQuat(newRot)) {
        return;
    }

    bool trackNew = false;
    bool applyEagerHeliInterp = false;
    ProjectileInterpState snapSt{};
    g_projectileStates->WithOrCreateMut(self, [&](ProjectileInterpState& st) {
        if (!st.hasSimTransform) {
            trackNew = true;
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
        } else {
            st.currPos = newPos;
            st.currRot = newRot;
        }

        // Commit mount-offset-exact spotlight gimbal & ground rotor-wash samples staged by either
        // hkHeliUpdate (local player heli, [proj+0x80c]==1) or hkHeliRepApplyState (AI pursuit heli,
        // [proj+0x80c]==0) in lockstep with the chassis tick history.
        CommitStagedHeliSamples(self, st, snapNow, newSimTick);

        // Client::update (0x140281470 @ 0x140281AE3) skips ClientLevel::vfiUpdate (Pass 3) on frames
        // where simTicks != 0. Apply eager post-physics visual interpolation for ALL projectiles
        // (helicopters, Shockwave, Shock Ram, etc.) AFTER g_origProjPostPhysics has finished its
        // authoritative syncAttachmentTransform, Affectors (ForceField), and SphereVolume overlap
        // passes, preventing 30 Hz forward-back sawtooth oscillation on sim-tick vs VFI frames while
        // staying 1:1 identical to vanilla at 30 FPS (interpolationFactor == 1.0 -> currPos).
        if (IsVisualFrameInterpolationEnabled() &&
            !ru::engine::IsSimulationPaused() && st.initialized) {
            st.visualApplied     = true;
            applyEagerHeliInterp = true;
            snapSt               = st;
        }
    });
    if (trackNew) {
        TrackActiveProjectile(self);
    }
    if (applyEagerHeliInterp) {
        ApplyProjectileVisualInterpolation(self, snapSt, info.interpolationFactor);
    }
}

void __fastcall hkProjOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& info) {
    ScopedHeliHookCall activeGuard;
    if (const EntityUpdateFn orig = g_origProjFrameInterp.load(std::memory_order_acquire)) {
        orig(self, info);
    }

    if (!IsVisualFrameInterpolationEnabled()) {
        RestoreSimTransformIfApplied(self);
        return;
    }

    // Freeze at exact t_pre_pause while Single-Player simulation pause is active.
    if (ru::engine::IsSimulationPaused()) {
        return;
    }

    bool haveInit = false;
    ProjectileInterpState snapSt{};
    g_projectileStates->WithFoundMut(self, [&](ProjectileInterpState& st) {
        if (st.initialized) {
            st.visualApplied = true;
            snapSt           = st;
            haveInit         = true;
        }
    });

    if (!haveInit) {
        fb::LinearTransform simT(fb::LinearTransform::Identity);
        QuerySpatialTransform(self, simT);
        if (!fb::IsFiniteLinearTransform(simT)) {
            return;
        }
        const fb::Quat seedRot = fb::normalize(fb::Quat(simT));
        if (!fb::IsFiniteQuat(seedRot)) {
            return;
        }

        bool trackNew = false;
        g_projectileStates->WithOrCreateMut(self, [&](ProjectileInterpState& seeded) {
            if (!seeded.hasSimTransform) {
                trackNew = true;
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
        });
        if (trackNew) {
            TrackActiveProjectile(self);
        }
        return;
    }

    ApplyProjectileVisualInterpolation(self, snapSt, info.interpolationFactor);
}

// ============================================================================
// ClientAttackHeliEntity Vtable & PreSim Update Hooks (0x1415553B0 + MI Sub-Vtables)
// ============================================================================

void __fastcall hkHeliOnInit(void* self, void* initInfo) {
    ScopedHeliHookCall activeGuard;
    if (const OnInitFn orig = g_origHeliOnInit.load(std::memory_order_acquire)) {
        orig(self, initInfo);
    }
    RegisterActiveHeli(self, ResolveHeliProjectileWeakPtrSeh(self));
}

void __fastcall hkHeliOnDeinit(void* self, void* deinitInfo) {
    ScopedHeliHookCall activeGuard;
    UnlinkHeli(self);
    if (const OnDeinitFn orig = g_origHeliOnDeinit.load(std::memory_order_acquire)) {
        orig(self, deinitInfo);
    }
}

void* __fastcall hkHeliDeletingDtor(void* self, uintptr_t flags) {
    ScopedHeliHookCall activeGuard;
    UnlinkHeli(self);
    const DeletingDtorFn orig = g_origHeliDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

template <size_t SubOffset>
void* __fastcall hkHeliSubDeletingDtor(void* subSelf, uintptr_t flags) {
    ScopedHeliHookCall activeGuard;
    if (!subSelf) {
        return nullptr;
    }
    void* primarySelf = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    UnlinkHeli(primarySelf);
    const DeletingDtorFn orig = g_origHeliDtor.load(std::memory_order_acquire);
    return orig ? orig(primarySelf, flags) : nullptr;
}

void __fastcall hkHeliUpdate(void* self, const fb::EntityUpdateInfo& info) {
    ScopedHeliHookCall activeGuard;
    // Ensure authoritative 30 Hz projectile transform is restored before PreSim flight AI
    // reads [proj + 0x38] at 0x14088D2F2, using a shared-lock fast path once (self, proj) is linked.
    void* proj = ResolveHeliProjectileWeakPtrSeh(self);
    if (proj) {
        if (!IsHeliProjLinkRegistered(self, proj)) {
            RegisterActiveHeli(self, proj);
        }
        RestoreSimTransformIfApplied(proj);
    }
    if (*g_heliUpdateHook) {
        g_heliUpdateHook->original<EntityUpdateFn>()(self, info);
    }

    // For local player helicopters ([proj + 0x80c] != 0), original ClientAttackHeliEntity::update just computed
    // [heli + 0x4E0] (world spotlight) from [proj + 0x38] (still at PreSim authoritative P(N))
    // and published ground rotor-wash to [heli + 0x5B8]. Capture mount-offset-exact relative
    // gimbal right now so PartComponentData[13] mount offset is preserved with zero 1-tick lag.
    if (proj) {
        uint8_t isLocalOwner = 0;
        if (ReadProjIsLocalOwnerSeh(proj, isLocalOwner) && isLocalOwner != 0u) {
            fb::LinearTransform projAuthSimT(fb::LinearTransform::Identity);
            QuerySpatialTransform(proj, projAuthSimT);
            fb::LinearTransform worldSpot(fb::LinearTransform::Identity);
            fb::LinearTransform groundWash(fb::LinearTransform::Identity);
            bool     hasSpot  = false;
            bool     hasWash  = false;
            uint32_t spotWTag = 0;
            uint32_t washWTag = 0;
            if (ReadHeliWorldSpotlightAndWashSeh(
                    self, worldSpot, hasSpot, spotWTag, groundWash, hasWash, washWTag)) {
                StageHeliSpotlightAndWash(
                    proj, self, projAuthSimT, hasSpot, worldSpot, spotWTag, hasWash, groundWash, washWTag);
            }
        }
    }
}

// ============================================================================
// ClientVehicleHeliProjectileReplicationComponent Vtable Hook (0x141572070 vt[42])
// ============================================================================

void __fastcall hkHeliRepApplyState(void* repComp) {
    ScopedHeliHookCall activeGuard;
    // Runs inside Proj::postPhysicsUpdate (0x14077B94C -> 0x1408FFFF0) while [proj + 0x38]
    // is at authoritative P(N+1). For AI police pursuit helicopters ([proj + 0x80c] == 0),
    // 0x1408FF5F0 applies replicated spotlight gimbal ([heli + 0x4E0]/[heli + 0x5B0]) and
    // ground rotor-wash ([repComp + 0x130] -> [heli + 0x5B8]).
    if (const HeliRepApplyStateFn orig = g_origHeliRepApplyState.load(std::memory_order_acquire)) {
        orig(repComp);
    }

    void* proj = nullptr;
    void* heli = nullptr;
    fb::LinearTransform worldSpot(fb::LinearTransform::Identity);
    fb::LinearTransform groundWash(fb::LinearTransform::Identity);
    bool     hasSpot  = false;
    bool     hasWash  = false;
    uint32_t spotWTag = 0;
    uint32_t washWTag = 0;
    if (!ReadHeliRepApplyContextSeh(
            repComp, proj, heli, worldSpot, hasSpot, spotWTag, groundWash, hasWash, washWTag)) {
        return;
    }

    if (!IsHeliProjLinkRegistered(heli, proj)) {
        RegisterActiveHeli(heli, proj);
    }

    fb::LinearTransform projAuthSimT(fb::LinearTransform::Identity);
    QuerySpatialTransform(proj, projAuthSimT);
    StageHeliSpotlightAndWash(
        proj, heli, projAuthSimT, hasSpot, worldSpot, spotWTag, hasWash, groundWash, washWTag);
}

// ============================================================================
// Startup Binary Verification
// ============================================================================

bool VerifyBinaryTargets() {
    if (!ru::mem::IsMemoryReadable(kVtableProjectileEntity, kMinProjVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableAttackHeliEntity, kMinHeliVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableHeliRepComp, kMinHeliRepVtableSlots * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSub60, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSub68, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSubC0, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableProjSubD8, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableHeliSub30, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kVtableHeliSub48, sizeof(uintptr_t))) {
        ru::log::Warn("HelicopterInterpolation: target vtables not readable; skipping.");
        return false;
    }

    const auto* projVt    = reinterpret_cast<const uintptr_t*>(kVtableProjectileEntity);
    const auto* heliVt    = reinterpret_cast<const uintptr_t*>(kVtableAttackHeliEntity);
    const auto* heliRepVt = reinterpret_cast<const uintptr_t*>(kVtableHeliRepComp);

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

    const bool heliRepSlotsOk =
        heliRepVt[kSlotHeliRepApplyState] == kAddrHeliRepApplyState;

    if (!projSlotsOk || !heliSlotsOk || !heliRepSlotsOk) {
        ru::log::Warn("HelicopterInterpolation: vtable slot signature mismatch (projOk=%d, heliOk=%d, heliRepOk=%d); skipping.",
                      projSlotsOk ? 1 : 0,
                      heliSlotsOk ? 1 : 0,
                      heliRepSlotsOk ? 1 : 0);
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
        !VerifyPdataFunctionBounds(kAddrHeliUpdate, kAddrHeliUpdateEnd) ||
        !VerifyPdataFunctionBounds(kAddrHeliRepApplyState, kAddrHeliRepApplyStateEnd)) {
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
        !VerifyBytes(kAddrHeliUpdate, kSigHeliUpdate, sizeof(kSigHeliUpdate)) ||
        !VerifyBytes(kAddrHeliRepApplyState, kSigHeliRepApplyState, sizeof(kSigHeliRepApplyState))) {
        ru::log::Warn("HelicopterInterpolation: function prologue byte signature mismatch; skipping.");
        return false;
    }

    return true;
}

} // namespace

void ApplyHelicopterInterpolation() {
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

    // 1. Install SafetyHookInline detour on ClientAttackHeliEntity::update (Pass 0 PreSim @ 0x14088D260)
    auto hookRes = SafetyHookInline::create(
        reinterpret_cast<void*>(kAddrHeliUpdate),
        reinterpret_cast<void*>(&hkHeliUpdate),
        SafetyHookInline::StartDisabled);
    if (!hookRes) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("HelicopterInterpolation: SafetyHookInline(ClientAttackHeliEntity::update) failed.");
        return;
    }
    g_heliUpdateHook = std::move(*hookRes);
    if (!g_heliUpdateHook->enable()) {
        g_heliUpdateHook->reset();
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("HelicopterInterpolation: enable(ClientAttackHeliEntity::update) failed.");
        return;
    }

    // 2. Atomically patch primary & secondary MI vtable slots on ClientVehicleWeaponProjectileEntity
    //    and ClientAttackHeliEntity with rollback on any failure.
    struct VtablePatchSpec {
        uintptr_t slotAddr;
        void*     detour;
        void**    origOut;
    };

    void* origProjDtor          = nullptr;
    void* origProjSubDtor60     = nullptr;
    void* origProjSubDtor68     = nullptr;
    void* origProjSubDtorC0     = nullptr;
    void* origProjSubDtorD8     = nullptr;
    void* origProjOnInit        = nullptr;
    void* origProjOnDeinit      = nullptr;
    void* origProjPrePhysics    = nullptr;
    void* origProjPostPhysics   = nullptr;
    void* origProjNeedFI        = nullptr;
    void* origProjFrameInterp   = nullptr;
    void* origHeliDtor          = nullptr;
    void* origHeliSubDtor30     = nullptr;
    void* origHeliSubDtor48     = nullptr;
    void* origHeliOnInit        = nullptr;
    void* origHeliOnDeinit      = nullptr;
    void* origHeliRepApplyState = nullptr;

    // Pre-populate original function pointers atomically before publishing detours
    g_origProjDtor.store(reinterpret_cast<DeletingDtorFn>(kAddrProjDtor), std::memory_order_release);
    g_origProjOnInit.store(reinterpret_cast<OnInitFn>(kAddrProjOnInit), std::memory_order_release);
    g_origProjOnDeinit.store(reinterpret_cast<OnDeinitFn>(kAddrProjOnDeinit), std::memory_order_release);
    g_origProjPrePhysics.store(reinterpret_cast<EntityUpdateFn>(kAddrProjPrePhysics), std::memory_order_release);
    g_origProjPostPhysics.store(reinterpret_cast<EntityUpdateFn>(kAddrProjPostPhysics), std::memory_order_release);
    g_origProjFrameInterp.store(reinterpret_cast<EntityUpdateFn>(kAddrProjOnFrameInterp), std::memory_order_release);
    g_origHeliDtor.store(reinterpret_cast<DeletingDtorFn>(kAddrHeliDtor), std::memory_order_release);
    g_origHeliOnInit.store(reinterpret_cast<OnInitFn>(kAddrHeliOnInit), std::memory_order_release);
    g_origHeliOnDeinit.store(reinterpret_cast<OnDeinitFn>(kAddrHeliOnDeinit), std::memory_order_release);
    g_origHeliRepApplyState.store(reinterpret_cast<HeliRepApplyStateFn>(kAddrHeliRepApplyState), std::memory_order_release);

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
        {kVtableHeliRepComp + kSlotHeliRepApplyState * sizeof(uintptr_t),                 reinterpret_cast<void*>(&hkHeliRepApplyState),              &origHeliRepApplyState},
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
            if (*g_heliUpdateHook) {
                g_heliUpdateHook->disable();
            }
            if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
                g_heliUpdateHook->reset();
                g_origProjDtor.store(nullptr, std::memory_order_release);
                g_origProjOnInit.store(nullptr, std::memory_order_release);
                g_origProjOnDeinit.store(nullptr, std::memory_order_release);
                g_origProjPrePhysics.store(nullptr, std::memory_order_release);
                g_origProjPostPhysics.store(nullptr, std::memory_order_release);
                g_origProjFrameInterp.store(nullptr, std::memory_order_release);
                g_origHeliDtor.store(nullptr, std::memory_order_release);
                g_origHeliOnInit.store(nullptr, std::memory_order_release);
                g_origHeliOnDeinit.store(nullptr, std::memory_order_release);
                g_origHeliRepApplyState.store(nullptr, std::memory_order_release);
            }
            g_installed.store(false, std::memory_order_release);
            return;
        }
        g_patchedVtableSlots[i] = PatchedVtableSlot{specs[i].slotAddr, *specs[i].origOut};
        g_patchedVtableSlotCount = i + 1u;
    }

    if (origProjDtor)          g_origProjDtor.store(reinterpret_cast<DeletingDtorFn>(origProjDtor), std::memory_order_release);
    if (origProjOnInit)        g_origProjOnInit.store(reinterpret_cast<OnInitFn>(origProjOnInit), std::memory_order_release);
    if (origProjOnDeinit)      g_origProjOnDeinit.store(reinterpret_cast<OnDeinitFn>(origProjOnDeinit), std::memory_order_release);
    if (origProjPrePhysics)    g_origProjPrePhysics.store(reinterpret_cast<EntityUpdateFn>(origProjPrePhysics), std::memory_order_release);
    if (origProjPostPhysics)   g_origProjPostPhysics.store(reinterpret_cast<EntityUpdateFn>(origProjPostPhysics), std::memory_order_release);
    if (origProjFrameInterp)   g_origProjFrameInterp.store(reinterpret_cast<EntityUpdateFn>(origProjFrameInterp), std::memory_order_release);
    if (origHeliDtor)          g_origHeliDtor.store(reinterpret_cast<DeletingDtorFn>(origHeliDtor), std::memory_order_release);
    if (origHeliOnInit)        g_origHeliOnInit.store(reinterpret_cast<OnInitFn>(origHeliOnInit), std::memory_order_release);
    if (origHeliOnDeinit)      g_origHeliOnDeinit.store(reinterpret_cast<OnDeinitFn>(origHeliOnDeinit), std::memory_order_release);
    if (origHeliRepApplyState) g_origHeliRepApplyState.store(reinterpret_cast<HeliRepApplyStateFn>(origHeliRepApplyState), std::memory_order_release);

    // 3. AIW-01: Clamp Attack Helicopter flight PID (dt * 30.0f) to [0, 1] to prevent hitch divergence.
    bool heliPidClampOk = false;
    if (VerifyPdataFunctionBounds(kAddrHeliPidStart, kAddrHeliPidEnd) &&
        VerifyBytes(kAddrHeliPidAlphaSite, kSigHeliPidAlpha, sizeof(kSigHeliPidAlpha))) {
        auto mid = safetyhook::MidHook::create(
            reinterpret_cast<void*>(kAddrHeliPidAlphaSite),
            [](SafetyHookContext& ctx) {
                ScopedHeliHookCall activeGuard;
                const float alpha = ctx.xmm1.f32[0];
                ctx.xmm1.f32[0] = std::isfinite(alpha) ? (std::clamp)(alpha, 0.0f, 1.0f) : 1.0f;
            });
        if (mid) {
            *g_heliPidAlphaClampHook = std::move(*mid);
            heliPidClampOk = true;
        }
    }

    ru::log::Info(
        "HelicopterInterpolation: enabled physics-isolated frame interpolation on "
        "ClientVehicleWeaponProjectileEntity (0x%llX) + ClientAttackHeliEntity (0x%llX) + "
        "ClientVehicleHeliProjectileReplicationComponent::vt[42] (0x%llX) [pidHitchClamp=%d].",
        static_cast<unsigned long long>(kVtableProjectileEntity),
        static_cast<unsigned long long>(kVtableAttackHeliEntity),
        static_cast<unsigned long long>(kVtableHeliRepComp),
        heliPidClampOk ? 1 : 0);
}

void ShutdownHelicopterInterpolation() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    // Restore all patched .rdata vtable slots in reverse order and disable inline hook first.
    for (size_t i = g_patchedVtableSlotCount; i > 0u; --i) {
        const PatchedVtableSlot& entry = g_patchedVtableSlots[i - 1u];
        if (entry.slotAddr != 0ULL && entry.origFunc != nullptr) {
            ru::mem::PatchVtableSlot(entry.slotAddr, entry.origFunc, nullptr);
        }
        g_patchedVtableSlots[i - 1u] = PatchedVtableSlot{};
    }
    g_patchedVtableSlotCount = 0;

    if (*g_heliPidAlphaClampHook) {
        (void)g_heliPidAlphaClampHook->disable();
    }
    if (*g_heliUpdateHook) {
        g_heliUpdateHook->disable();
    }
    const bool drained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 200);
    if (!drained) {
        ru::log::Warn("HelicopterInterpolation: %u hook call(s) active at shutdown.",
                      g_activeHookCalls.load(std::memory_order_acquire));
    }

    AcquireSRWLockExclusive(&g_heliLinkLock);
    g_activeProjectiles->clear();
    g_activeHelis->clear();
    g_heliLinks->clear();
    ReleaseSRWLockExclusive(&g_heliLinkLock);

    if (drained) {
        if (*g_heliPidAlphaClampHook) {
            g_heliPidAlphaClampHook->reset();
        }
        g_heliUpdateHook->reset();
        g_projectileStates->Clear();
        g_origProjDtor.store(nullptr, std::memory_order_release);
        g_origProjOnInit.store(nullptr, std::memory_order_release);
        g_origProjOnDeinit.store(nullptr, std::memory_order_release);
        g_origProjPrePhysics.store(nullptr, std::memory_order_release);
        g_origProjPostPhysics.store(nullptr, std::memory_order_release);
        g_origProjFrameInterp.store(nullptr, std::memory_order_release);
        g_origHeliDtor.store(nullptr, std::memory_order_release);
        g_origHeliOnInit.store(nullptr, std::memory_order_release);
        g_origHeliOnDeinit.store(nullptr, std::memory_order_release);
        g_origHeliRepApplyState.store(nullptr, std::memory_order_release);
    }
}

} // namespace ru::interp
