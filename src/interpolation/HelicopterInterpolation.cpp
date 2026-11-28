// SPDX-License-Identifier: MIT
#include "interpolation/HelicopterInterpolation.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

namespace ru::interp {

namespace {

// NFS14.exe v1.4.0.0 x64 section virtual address bounds (ImageBase 0x140000000).
constexpr uintptr_t kCodeBegin     = 0x140001000ULL;
constexpr uintptr_t kCodeEnd       = 0x1413A961CULL; // .text + ctr
constexpr uintptr_t kRdataBegin    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0000ULL;
constexpr uintptr_t kTypeInfoBegin = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;

// Known reference vtable for fb::ClientVehicleWeaponEntity (inherits ClientGameComponentEntity / SpatialEntity).
constexpr uintptr_t kClientVehicleWeaponEntityVtable = 0x141571330ULL;

// Expected shared base method addresses on Entity / SpatialEntity / ClientGameComponentEntity vtables.
constexpr uintptr_t kFnReturnFalse                    = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue                     = 0x140759840ULL;
constexpr uintptr_t kFnEntityBase21                   = 0x14021DF50ULL;
constexpr uintptr_t kFnSpatialGetTransform            = 0x14044DB10ULL;
constexpr uintptr_t kFnSpatialSetTransform            = 0x1403B15C0ULL;
constexpr uintptr_t kFnBaseOnFrameInterpolationUpdate = 0x1402BA9C0ULL;

// Verified NFS14.exe ComponentEntity vtable layout:
//   Entity          : slots [0..21]
//   SpatialEntity   : slots [22..24]
//   ComponentEntity : slots [25..43]
constexpr size_t kSlotDeletingDtor                 = 8;  // +0x040: deleting dtor
constexpr size_t kSlotOnInit                       = 14; // +0x070: ComponentEntity::onInit (0x1402BD1F0)
constexpr size_t kSlotPostInit                     = 15; // +0x078: SpatialEntity::postInit (0x140257ED0)
constexpr size_t kSlotOnDeinit                     = 16; // +0x080: ComponentEntity::onDeinit (0x1403AD820)
constexpr size_t kSlotEntityBase21                 = 21; // +0x0A8: Entity base method (0x14021DF50)
constexpr size_t kSlotComputeBoundingBox           = 22; // +0x0B0: SpatialEntity::computeBoundingBox
constexpr size_t kSlotGetTransform                 = 23; // +0x0B8: SpatialEntity::getTransform (0x14044DB10)
constexpr size_t kSlotSetTransform                 = 24; // +0x0C0: SpatialEntity::setTransform (0x1403B15C0)
constexpr size_t kSlotNeedPrePhysicsUpdate         = 31; // +0x0F8: needPrePhysicsUpdate
constexpr size_t kSlotPrePhysicsUpdate             = 32; // +0x100: prePhysicsUpdate
constexpr size_t kSlotNeedPostPhysicsUpdate        = 34; // +0x110: needPostPhysicsUpdate (0x140759840)
constexpr size_t kSlotPostPhysicsUpdate            = 35; // +0x118: postPhysicsUpdate
constexpr size_t kSlotNeedFrameInterpolationUpdate = 40; // +0x140: needFrameInterpolationUpdate (0x14030A0B0)
constexpr size_t kSlotOnFrameInterpolationUpdate   = 41; // +0x148: onFrameInterpolationUpdate (0x1402BA9C0)
constexpr size_t kMinRequiredVtableSlots           = 44;

// > 25m jump in a single 30 Hz physics tick (> 750 m/s) indicates spawn/recycle/teleport.
constexpr float kProjectileTeleportDistSq = 625.0f;

struct alignas(16) ProjectileInterpState {
    fb::LinearTransform currSimTransform{fb::LinearTransform::Identity};
    fb::Quat prevRot{};
    fb::Quat currRot{};
    fb::Vec3 prevPos{};
    fb::Vec3 currPos{};
    fb::uint lastTick    = 0;
    bool initialized     = false;
    bool hasSimTransform = false;
};

using DeletingDtorFn = void*(__fastcall*)(void* self, uint32_t flags);
using OnDeinitFn     = void(__fastcall*)(void* self, void* deinitInfo);
using EntityUpdateFn = void(__fastcall*)(void* self, const fb::EntityUpdateInfo& info);
using GetTransformFn = void(__fastcall*)(const void* self, fb::LinearTransform& outTransform);
using SetTransformFn = void(__fastcall*)(void* self, const fb::LinearTransform& inTransform);

DeletingDtorFn g_origDeletingDtor = nullptr;
OnDeinitFn     g_origOnDeinit     = nullptr;
EntityUpdateFn g_origPrePhysics   = nullptr;
EntityUpdateFn g_origPostPhysics  = nullptr;
EntityUpdateFn g_origFrameInterp  = nullptr;

ru::SideTable<void, ProjectileInterpState> g_projectileStates;

bool IsTextCodeAddr(uintptr_t addr) noexcept {
    return ru::mem::IsRangeWithin(addr, 8, kCodeBegin, kCodeEnd);
}

// Inspects a candidate vtable[0] (ITypedObject::getType) for the standard Frostbite 7-byte
// leaf stub: `48 8D 05 disp32 C3` (`lea rax, [rip + disp32]; ret`), resolving fb::TypeInfo*
// directly without invoking unknown code.
const fb::TypeInfo* TryResolveGetTypeLeaf(
    const ru::mem::ReadableRangeCache& cache,
    uintptr_t fnAddr) noexcept {
    if (!IsTextCodeAddr(fnAddr) || !cache.IsReadable(fnAddr, 8)) {
        return nullptr;
    }

    const auto* code = reinterpret_cast<const uint8_t*>(fnAddr);
    if (code[0] != 0x48 || code[1] != 0x8D || code[2] != 0x05 || code[7] != 0xC3) {
        return nullptr;
    }

    int32_t disp32 = 0;
    std::memcpy(&disp32, code + 3, sizeof(disp32));
    const uintptr_t typeInfoAddr = static_cast<uintptr_t>(
        static_cast<intptr_t>(fnAddr + 7) + static_cast<intptr_t>(disp32));

    if (!ru::mem::IsRangeWithin(typeInfoAddr, sizeof(fb::TypeInfo), kTypeInfoBegin, kTypeInfoEnd) ||
        !cache.IsReadable(typeInfoAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }

    const auto* typeInfo = reinterpret_cast<const fb::TypeInfo*>(typeInfoAddr);
    const auto* infoData = typeInfo->getTypeInfoData();
    const auto infoAddr = reinterpret_cast<uintptr_t>(infoData);
    if (infoData == nullptr ||
        !ru::mem::IsRangeWithin(infoAddr, sizeof(fb::TypeInfo::TypeInfoData), kTypeInfoBegin, kTypeInfoEnd) ||
        !cache.IsReadable(infoAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
        return nullptr;
    }

    const char* namePtr = infoData->name;
    const uintptr_t nameAddr = reinterpret_cast<uintptr_t>(namePtr);
    if (!ru::mem::IsRangeWithin(nameAddr, 64, kRdataBegin, kRdataEnd) ||
        !cache.IsReadable(nameAddr, 64)) {
        return nullptr;
    }

    return typeInfo;
}

struct DiscoveredHeliVtables {
    uintptr_t projectileEntityVtable = 0;
    uintptr_t attackHeliEntityVtable = 0;
};

void ScanRdataForHeliVtablesBody(
    const ru::mem::ReadableRangeCache* cache,
    DiscoveredHeliVtables* out) noexcept {
    for (uintptr_t slotAddr = kRdataBegin;
         ru::mem::IsRangeWithin(slotAddr, 2 * sizeof(uintptr_t), kRdataBegin, kRdataEnd);
         slotAddr += sizeof(uintptr_t)) {
        if (!cache->IsReadable(slotAddr, 2 * sizeof(uintptr_t))) {
            continue;
        }

        const uintptr_t fn0 = *reinterpret_cast<const uintptr_t*>(slotAddr);
        const uintptr_t fn1 = *reinterpret_cast<const uintptr_t*>(slotAddr + sizeof(uintptr_t));
        if (!IsTextCodeAddr(fn0) || !IsTextCodeAddr(fn1)) {
            continue;
        }

        const fb::TypeInfo* ti = TryResolveGetTypeLeaf(*cache, fn0);
        if (ti == nullptr) {
            continue;
        }

        const char* name = ti->getName();
        if (name == nullptr) {
            continue;
        }

        if (out->projectileEntityVtable == 0 &&
            std::strncmp(name, "ClientVehicleWeaponProjectileEntity", 64) == 0) {
            out->projectileEntityVtable = slotAddr;
        } else if (out->attackHeliEntityVtable == 0 &&
                   std::strncmp(name, "ClientAttackHeliEntity", 64) == 0) {
            out->attackHeliEntityVtable = slotAddr;
        }

        if (out->projectileEntityVtable != 0 && out->attackHeliEntityVtable != 0) {
            return;
        }
    }
}

bool ScanRdataForHeliVtablesSeh(
    const ru::mem::ReadableRangeCache* cache,
    DiscoveredHeliVtables* out) noexcept {
    __try {
        ScanRdataForHeliVtablesBody(cache, out);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

DiscoveredHeliVtables ScanRdataForHeliVtables() {
    DiscoveredHeliVtables out{};
    ru::mem::ReadableRangeCache cache;
    cache.Build(0x140000000ULL, 0x1420BD000ULL);
    if (!ScanRdataForHeliVtablesSeh(&cache, &out)) {
        ru::log::Warn("HelicopterInterpolation: SEH caught exception during .rdata vtable scan.");
    }
    return out;
}

void QuerySpatialTransform(const void* self, fb::LinearTransform& outTransform) {
    auto fn = reinterpret_cast<GetTransformFn>(kFnSpatialGetTransform);
    fn(self, outTransform);
}

void WriteSpatialTransform(void* self, const fb::LinearTransform& inTransform) {
    auto fn = reinterpret_cast<SetTransformFn>(kFnSpatialSetTransform);
    fn(self, inTransform);
}

void ApplyProjectileVisualInterpolation(
    void* self,
    const ProjectileInterpState& st,
    float rawFactor) {
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec interpPos = fb::VecLerp(st.prevPos, st.currPos, t);
    const fb::Quat interpRot = fb::slerp(st.prevRot, st.currRot, t);
    const fb::LinearTransform interpT(interpRot, fb::Vec3(interpPos));
    WriteSpatialTransform(self, interpT);
}

void* __fastcall hkDeletingDtor(void* self, uint32_t flags) {
    g_projectileStates.Erase(self);
    return g_origDeletingDtor(self, flags);
}

void __fastcall hkOnDeinit(void* self, void* deinitInfo) {
    g_projectileStates.Erase(self);
    g_origOnDeinit(self, deinitInfo);
}

void __fastcall hkPrePhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Restore authoritative 30 Hz simulation transform before physics/raycasts run so visual
    // render-pass interpolation never contaminates helicopter feelers or projectile sweeps.
    if (const ProjectileInterpState* st = g_projectileStates.Find(self)) {
        if (st->hasSimTransform) {
            WriteSpatialTransform(self, st->currSimTransform);
        }
    }
    g_origPrePhysics(self, info);
}

void __fastcall hkPostPhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    if (const ProjectileInterpState* st = g_projectileStates.Find(self)) {
        if (st->hasSimTransform) {
            WriteSpatialTransform(self, st->currSimTransform);
        }
    }

    g_origPostPhysics(self, info);

    fb::LinearTransform simT(fb::LinearTransform::Identity);
    QuerySpatialTransform(self, simT);

    ProjectileInterpState& st = g_projectileStates.GetOrCreate(self);
    st.currSimTransform = simT;
    st.hasSimTransform  = true;

    const fb::Vec3 newPos = simT.trans;
    const fb::Quat newRot(simT);

    const bool snapNow = !st.initialized ||
                         (newPos.distanceSq(st.currPos) > kProjectileTeleportDistSq);

    if (snapNow) {
        st.prevPos     = newPos;
        st.currPos     = newPos;
        st.prevRot     = newRot;
        st.currRot     = newRot;
        st.lastTick    = info.currentTick;
        st.initialized = true;
    } else if (info.currentTick != st.lastTick || info.ticks > 0) {
        st.prevPos  = st.currPos;
        st.prevRot  = st.currRot;
        st.currPos  = newPos;
        st.currRot  = newRot;
        st.lastTick = info.currentTick;
    }

    ApplyProjectileVisualInterpolation(self, st, info.interpolationFactor);
}

void __fastcall hkOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& info) {
    g_origFrameInterp(self, info);

    ProjectileInterpState* st = g_projectileStates.Find(self);
    if (st == nullptr || !st->initialized) {
        fb::LinearTransform simT(fb::LinearTransform::Identity);
        QuerySpatialTransform(self, simT);

        ProjectileInterpState& seeded = g_projectileStates.GetOrCreate(self);
        seeded.currSimTransform = simT;
        seeded.hasSimTransform  = true;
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

bool VerifyProjectileVtableSignature(uintptr_t projVtAddr) {
    const size_t byteSpan = kMinRequiredVtableSlots * sizeof(uintptr_t);
    if (!ru::mem::IsMemoryReadable(projVtAddr, byteSpan) ||
        !ru::mem::IsMemoryReadable(kClientVehicleWeaponEntityVtable, byteSpan)) {
        ru::log::Warn("HelicopterInterpolation: vtable memory range not readable (0x%llX).",
                      static_cast<unsigned long long>(projVtAddr));
        return false;
    }

    const auto* vt    = reinterpret_cast<const uintptr_t*>(projVtAddr);
    const auto* refVt = reinterpret_cast<const uintptr_t*>(kClientVehicleWeaponEntityVtable);

    const bool spatialAndUpdateMatch =
        (vt[kSlotEntityBase21] == kFnEntityBase21 && vt[kSlotEntityBase21] == refVt[kSlotEntityBase21]) &&
        (vt[kSlotGetTransform] == kFnSpatialGetTransform && vt[kSlotGetTransform] == refVt[kSlotGetTransform]) &&
        (vt[kSlotSetTransform] == kFnSpatialSetTransform && vt[kSlotSetTransform] == refVt[kSlotSetTransform]) &&
        (vt[kSlotNeedPrePhysicsUpdate] == kFnReturnFalse || vt[kSlotNeedPrePhysicsUpdate] == kFnReturnTrue) &&
        (vt[kSlotNeedPostPhysicsUpdate] == kFnReturnTrue && vt[kSlotNeedPostPhysicsUpdate] == refVt[kSlotNeedPostPhysicsUpdate]) &&
        (vt[kSlotNeedFrameInterpolationUpdate] == kFnReturnFalse && vt[kSlotNeedFrameInterpolationUpdate] == refVt[kSlotNeedFrameInterpolationUpdate]) &&
        (vt[kSlotOnFrameInterpolationUpdate] == kFnBaseOnFrameInterpolationUpdate && vt[kSlotOnFrameInterpolationUpdate] == refVt[kSlotOnFrameInterpolationUpdate]);

    const bool lifecycleSlotsExecutable =
        IsTextCodeAddr(vt[kSlotDeletingDtor]) &&
        IsTextCodeAddr(vt[kSlotOnInit]) &&
        IsTextCodeAddr(vt[kSlotPostInit]) &&
        IsTextCodeAddr(vt[kSlotOnDeinit]) &&
        IsTextCodeAddr(vt[kSlotComputeBoundingBox]) &&
        IsTextCodeAddr(vt[kSlotPrePhysicsUpdate]) &&
        IsTextCodeAddr(vt[kSlotPostPhysicsUpdate]);

    if (!spatialAndUpdateMatch || !lifecycleSlotsExecutable) {
        ru::log::Warn(
            "HelicopterInterpolation: ClientVehicleWeaponProjectileEntity vtable @ 0x%llX failed signature check "
            "(getT=0x%llX setT=0x%llX needPre=0x%llX needFI=0x%llX onFI=0x%llX dtor=0x%llX deinit=0x%llX); skipping cleanly.",
            static_cast<unsigned long long>(projVtAddr),
            static_cast<unsigned long long>(vt[kSlotGetTransform]),
            static_cast<unsigned long long>(vt[kSlotSetTransform]),
            static_cast<unsigned long long>(vt[kSlotNeedPrePhysicsUpdate]),
            static_cast<unsigned long long>(vt[kSlotNeedFrameInterpolationUpdate]),
            static_cast<unsigned long long>(vt[kSlotOnFrameInterpolationUpdate]),
            static_cast<unsigned long long>(vt[kSlotDeletingDtor]),
            static_cast<unsigned long long>(vt[kSlotOnDeinit]));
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

    const DiscoveredHeliVtables discovered = ScanRdataForHeliVtables();
    ru::log::Info(
        "HelicopterInterpolation: .rdata scan discovered ClientVehicleWeaponProjectileEntity vtable=0x%llX, "
        "ClientAttackHeliEntity vtable=0x%llX.",
        static_cast<unsigned long long>(discovered.projectileEntityVtable),
        static_cast<unsigned long long>(discovered.attackHeliEntityVtable));

    if (discovered.projectileEntityVtable == 0) {
        ru::log::Warn("HelicopterInterpolation: ClientVehicleWeaponProjectileEntity vtable not found; skipping.");
        return;
    }

    if (!VerifyProjectileVtableSignature(discovered.projectileEntityVtable)) {
        return;
    }

    const uintptr_t vtBase = discovered.projectileEntityVtable;

    const bool ok =
        ru::mem::PatchVtableSlot(
            vtBase + kSlotDeletingDtor * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkDeletingDtor),
            reinterpret_cast<void**>(&g_origDeletingDtor)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotOnDeinit * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkOnDeinit),
            reinterpret_cast<void**>(&g_origOnDeinit)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotNeedPrePhysicsUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(kFnReturnTrue),
            nullptr) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotPrePhysicsUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkPrePhysicsUpdate),
            reinterpret_cast<void**>(&g_origPrePhysics)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotPostPhysicsUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkPostPhysicsUpdate),
            reinterpret_cast<void**>(&g_origPostPhysics)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotNeedFrameInterpolationUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(kFnReturnTrue),
            nullptr) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotOnFrameInterpolationUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkOnFrameInterpolationUpdate),
            reinterpret_cast<void**>(&g_origFrameInterp));

    if (!ok) {
        ru::log::Error("HelicopterInterpolation: failed patching one or more vtable slots @ 0x%llX.",
                       static_cast<unsigned long long>(vtBase));
        return;
    }

    ru::log::Info(
        "HelicopterInterpolation: enabled physics-isolated frame interpolation on "
        "ClientVehicleWeaponProjectileEntity @ 0x%llX (helicopters & pursuit-tech projectiles).",
        static_cast<unsigned long long>(vtBase));
}

} // namespace ru::interp
