// SPDX-License-Identifier: MIT
#include "interpolation/WeaponInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SideTable.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <safetyhook.hpp>

#include <cstddef>
#include <cstdint>

namespace ru::interp {

namespace {

constexpr int32_t kFieldHash_InterpolatedTransform = static_cast<int32_t>(0xDCAE85AAU);

static_assert(offsetof(fb::EntityFactoryParams, base) == 0x10, "Unexpected EntityFactoryParams::base offset");
static_assert(offsetof(fb::EntityFactoryParams, data) == 0xB0, "Unexpected EntityFactoryParams::data offset");

// Native 0x710-byte ClientVehicleWeaponEntity layout; m_transformOutput sits at 0x4B0.
struct ClientVehicleWeaponEntityNative {
    void** m_vftable;                                                 // 0x000
    char m_gap008[0x4A8];                                             // 0x008..0x4B0
    fb::ProxyPropertyWriter<fb::LinearTransform> m_transformOutput;   // 0x4B0..0x520
    char m_gap520[0x1F0];                                             // 0x520..0x710
};
static_assert(offsetof(ClientVehicleWeaponEntityNative, m_transformOutput) == 0x4B0, "Unexpected m_transformOutput offset");
static_assert(sizeof(ClientVehicleWeaponEntityNative) == 0x710, "Unexpected native ClientVehicleWeaponEntity size");

struct alignas(16) WeaponInterpState {
    fb::PropertyWriter<fb::LinearTransform> interpolatedTransform{};
    fb::Quat prevOrientation{};
    fb::Quat currentOrientation{};
    fb::Vec3 prevPosition{};
    fb::Vec3 currentPosition{};
    uint32_t transTagW = 0;
    bool hasValidHistory = false;
};

ru::NoDestruct<ru::SideTable<ClientVehicleWeaponEntityNative, WeaponInterpState>> s_weaponStates{};
static_assert(std::is_trivially_destructible_v<decltype(s_weaponStates)>);

ru::NoDestruct<SafetyHookMid> s_weaponCreateMidHook{};
ru::NoDestruct<SafetyHookMid> s_weaponPostPhysicsMidHook{};

class EntityDeinitInfo;
using WeaponOnDeinitFn = void(__fastcall*)(ClientVehicleWeaponEntityNative*, const EntityDeinitInfo&);
using WeaponDtorFn = void*(__fastcall*)(ClientVehicleWeaponEntityNative*, uintptr_t);

WeaponOnDeinitFn o_weaponOnDeinit = nullptr;
WeaponDtorFn o_weaponDtor = nullptr;

inline fb::Vec3 LerpVec3(const fb::Vec3& a, const fb::Vec3& b, float t) {
    return fb::Vec3(
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t);
}

inline float DistanceSqVec3(const fb::Vec3& a, const fb::Vec3& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

void ApplyWeaponStateInterpolation(WeaponInterpState& st, float interpolationFactor) {
    if (!st.hasValidHistory) {
        return;
    }
    const float t = fb::clamp(interpolationFactor, 0.0f, 1.0f);
    const fb::Vec3 interpPos = LerpVec3(st.prevPosition, st.currentPosition, t);
    const fb::Quat interpRot = fb::slerp(st.prevOrientation, st.currentOrientation, t);
    fb::LinearTransform interpT(interpRot, interpPos);
    interpT.trans.simdValue.m128_u32[3] = st.transTagW;
    st.interpolatedTransform = interpT;
}

void __fastcall Hook_Weapon_FrameInterpolationUpdate(
    ClientVehicleWeaponEntityNative* self,
    const fb::EntityUpdateInfo& info) {
    using BaseUpdateFn = void(__fastcall*)(void*, const fb::EntityUpdateInfo&);
    auto baseFrameInterpUpdate = reinterpret_cast<BaseUpdateFn>(0x1402BA9C0ULL);

    baseFrameInterpUpdate(self, info);

    if (ru::engine::IsSimulationPaused()) {
        return;
    }

    if (auto st = s_weaponStates->FindShared(self)) {
        if (st->interpolatedTransform.hasOutgoingConnections()) {
            ApplyWeaponStateInterpolation(*st, info.interpolationFactor);
        }
    }
}

void __fastcall Hook_Weapon_OnDeinit(ClientVehicleWeaponEntityNative* self, const EntityDeinitInfo& info) {
    if (auto st = s_weaponStates->FindShared(self)) {
        st->hasValidHistory = false;
        st->interpolatedTransform = {};
    }
    if (o_weaponOnDeinit) {
        o_weaponOnDeinit(self, info);
    }
}

void* __fastcall Hook_Weapon_Dtor(ClientVehicleWeaponEntityNative* self, uintptr_t flags) {
    auto st = s_weaponStates->FindShared(self);
    (void)st;
    s_weaponStates->Erase(self);
    return o_weaponDtor ? o_weaponDtor(self, flags) : nullptr;
}

template <size_t SubOffset>
void* __fastcall Hook_Weapon_SubDtor(void* subSelf, uintptr_t flags) {
    if (!subSelf) {
        return nullptr;
    }
    auto* primarySelf = reinterpret_cast<ClientVehicleWeaponEntityNative*>(
        reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    auto st = s_weaponStates->FindShared(primarySelf);
    (void)st;
    s_weaponStates->Erase(primarySelf);
    return o_weaponDtor ? o_weaponDtor(primarySelf, flags) : nullptr;
}

bool VerifyPdataBoundsContaining(uintptr_t addr, uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(static_cast<DWORD64>(addr), &imageBase, nullptr);
    if (!rf || imageBase != 0x140000000ULL) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

bool PatchVtableSlotVerified(
    uintptr_t slotAddr,
    uintptr_t expectedFunc,
    void* detour,
    void** outOrig,
    const char* label) {
    if (!ru::mem::IsMemoryReadable(slotAddr, sizeof(uintptr_t))) {
        ru::log::Error("WeaponInterpolation: vtable slot %s (0x%llX) not readable.",
                       label, static_cast<unsigned long long>(slotAddr));
        return false;
    }
    const uintptr_t cur = *reinterpret_cast<const uintptr_t*>(slotAddr);
    if (cur != expectedFunc) {
        ru::log::Error("WeaponInterpolation: vtable slot %s (0x%llX) mismatch (found 0x%llX, expected 0x%llX).",
                       label,
                       static_cast<unsigned long long>(slotAddr),
                       static_cast<unsigned long long>(cur),
                       static_cast<unsigned long long>(expectedFunc));
        return false;
    }
    return ru::mem::PatchVtableSlot(slotAddr, detour, outOrig);
}

} // namespace

void ApplyWeaponInterpolation() {
    const auto& cfg = ru::Config::Get();
    if (!cfg.enableVehicleAndCamera && !cfg.enableUIAndHud) {
        ru::log::Info("WeaponInterpolation skipped (disabled in config).");
        return;
    }

    constexpr uintptr_t kAddrWeaponCreateMid      = 0x1408F2878ULL;
    constexpr uintptr_t kAddrWeaponPostPhysicsMid = 0x1408FFD95ULL;
    if (!ru::mem::IsMemoryReadable(kAddrWeaponCreateMid, 16) ||
        !VerifyPdataBoundsContaining(kAddrWeaponCreateMid, 0x1408F2830ULL, 0x1408F28BBULL) ||
        !ru::mem::IsMemoryReadable(kAddrWeaponPostPhysicsMid, 16) ||
        !VerifyPdataBoundsContaining(kAddrWeaponPostPhysicsMid, 0x1408FFD17ULL, 0x1408FFFBFULL)) {
        ru::log::Error("WeaponInterpolation: target mid-hook .pdata bounds mismatch; skipping.");
        return;
    }

    // Verified ClientVehicleWeaponEntity primary & secondary MI vtable slots:
    constexpr uintptr_t kSlotWeaponDtor     = 0x141571370ULL;
    constexpr uintptr_t kSlotWeaponOnDeinit = 0x1415713B0ULL;
    constexpr uintptr_t kSlotWeaponNeedFI   = 0x141571470ULL;
    constexpr uintptr_t kSlotWeaponOnFI     = 0x141571478ULL;
    constexpr uintptr_t kSlotWeaponSub58    = 0x1415714F0ULL; // ClientGhost base (+0x58)
    constexpr uintptr_t kSlotWeaponSubB0    = 0x141571548ULL; // +0xB0 base
    constexpr uintptr_t kSlotWeaponSubC8    = 0x141571568ULL; // +0xC8 base

    constexpr uintptr_t kExpectedWeaponDtor     = 0x1408F7D50ULL;
    constexpr uintptr_t kExpectedWeaponOnDeinit = 0x1403AD820ULL;
    constexpr uintptr_t kExpectedWeaponNeedFI   = 0x14030A0B0ULL;
    constexpr uintptr_t kExpectedWeaponOnFI     = 0x1402BA9C0ULL;
    constexpr uintptr_t kExpectedWeaponSub58    = 0x1408F779CULL;
    constexpr uintptr_t kExpectedWeaponSubB0    = 0x1408F77A8ULL;
    constexpr uintptr_t kExpectedWeaponSubC8    = 0x1408F77B4ULL;

    if (!ru::mem::IsMemoryReadable(kSlotWeaponDtor, (kSlotWeaponSubC8 - kSlotWeaponDtor) + sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponDtor) != kExpectedWeaponDtor ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponOnDeinit) != kExpectedWeaponOnDeinit ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponNeedFI) != kExpectedWeaponNeedFI ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponOnFI) != kExpectedWeaponOnFI ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponSub58) != kExpectedWeaponSub58 ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponSubB0) != kExpectedWeaponSubB0 ||
        *reinterpret_cast<const uintptr_t*>(kSlotWeaponSubC8) != kExpectedWeaponSubC8) {
        ru::log::Error("WeaponInterpolation: ClientVehicleWeaponEntity vtable verification failed; skipping.");
        return;
    }

    // Hook inside sub_1408F2830 (ClientVehicleWeaponEntity creator helper) to register InterpolatedTransform
    // into our SideTable without expanding ClientVehicleWeaponEntity's 0x710 arena allocation.
    if (auto res = SafetyHookMid::create(
            reinterpret_cast<void*>(kAddrWeaponCreateMid),
            [](SafetyHookContext& ctx) {
                auto* entity = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rdi);
                const auto* params = reinterpret_cast<const fb::EntityFactoryParams*>(ctx.rsi);
                if (!entity || !params || !params->base.entityBus || !params->data) {
                    return;
                }

                ru::fb_patch::NotifyEntityBus(params->base.entityBus, params->data);

                auto st = s_weaponStates->GetOrCreateShared(entity);
                *st = WeaponInterpState{};

                fb::LinearTransform ident(fb::LinearTransform::Identity);
                using CreateFieldOverrideFn = fb::PropertyWriterBase*(__fastcall*)(
                    void*, fb::PropertyWriterBase*, const void*, int32_t, uintptr_t, void*);
                auto createFieldOverride = reinterpret_cast<CreateFieldOverrideFn>(0x14023FC00ULL);
                createFieldOverride(
                    params->base.entityBus,
                    &st->interpolatedTransform,
                    params->data,
                    kFieldHash_InterpolatedTransform,
                    0x1419F5640ULL,
                    &ident);
            })) {
        s_weaponCreateMidHook = std::move(*res);
    } else {
        ru::log::Error("WeaponInterpolation: failed to install weapon create MidHook.");
        return;
    }

    // Hook inside ClientVehicleWeaponEntity::postPhysicsUpdate (0x1408FFD95)
    if (auto res = SafetyHookMid::create(
            reinterpret_cast<void*>(kAddrWeaponPostPhysicsMid),
            [](SafetyHookContext& ctx) {
                auto* self = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rbx);
                const auto* updateInfo = reinterpret_cast<const fb::EntityUpdateInfo*>(ctx.rbp);
                if (!self || !updateInfo) {
                    return;
                }

                auto st = s_weaponStates->FindShared(self);
                if (!st || !st->interpolatedTransform.hasOutgoingConnections()) {
                    return;
                }

                const fb::LinearTransform currTrans = self->m_transformOutput.get();
                const fb::Quat currRot(currTrans);
                if (!std::isfinite(currTrans.trans.x) || !std::isfinite(currTrans.trans.y) ||
                    !std::isfinite(currTrans.trans.z) || !std::isfinite(currRot.vec.x) ||
                    !std::isfinite(currRot.vec.y) || !std::isfinite(currRot.vec.z) ||
                    !std::isfinite(currRot.vec.w)) {
                    return;
                }
                st->transTagW = currTrans.trans.simdValue.m128_u32[3];

                constexpr float kTeleportThresholdSq = 400.0f;
                if (!st->hasValidHistory || DistanceSqVec3(currTrans.trans, st->currentPosition) > kTeleportThresholdSq) {
                    st->prevPosition = currTrans.trans;
                    st->currentPosition = currTrans.trans;
                    st->prevOrientation = currRot;
                    st->currentOrientation = currRot;
                    st->hasValidHistory = true;
                } else {
                    st->prevPosition = st->currentPosition;
                    st->currentPosition = currTrans.trans;
                    st->prevOrientation = st->currentOrientation;
                    st->currentOrientation = currRot;
                }

                ApplyWeaponStateInterpolation(*st, updateInfo->interpolationFactor);
            })) {
        s_weaponPostPhysicsMidHook = std::move(*res);
    } else {
        s_weaponCreateMidHook->reset();
        ru::log::Error("WeaponInterpolation: failed to install weapon postPhysics MidHook; rolled back.");
        return;
    }

    // Pre-populate original function pointers before publishing primary & MI secondary detours.
    o_weaponOnDeinit = reinterpret_cast<WeaponOnDeinitFn>(kExpectedWeaponOnDeinit);
    o_weaponDtor     = reinterpret_cast<WeaponDtorFn>(kExpectedWeaponDtor);

    // Opt ClientVehicleWeaponEntity into UpdatePass_FrameInterpolation and hook lifecycle cleanup
    // with reverse-order rollback on partial failure.
    const bool pNeedFI = PatchVtableSlotVerified(
        kSlotWeaponNeedFI,
        kExpectedWeaponNeedFI,
        reinterpret_cast<void*>(0x140759840ULL),
        nullptr,
        "ClientVehicleWeaponEntity::needFrameInterpolationUpdate");
    const bool pOnFI = pNeedFI && PatchVtableSlotVerified(
        kSlotWeaponOnFI,
        kExpectedWeaponOnFI,
        reinterpret_cast<void*>(&Hook_Weapon_FrameInterpolationUpdate),
        nullptr,
        "ClientVehicleWeaponEntity::onFrameInterpolationUpdate");
    const bool pOnDeinit = pOnFI && PatchVtableSlotVerified(
        kSlotWeaponOnDeinit,
        kExpectedWeaponOnDeinit,
        reinterpret_cast<void*>(&Hook_Weapon_OnDeinit),
        reinterpret_cast<void**>(&o_weaponOnDeinit),
        "ClientVehicleWeaponEntity::onDeinit");
    const bool pDtor = pOnDeinit && PatchVtableSlotVerified(
        kSlotWeaponDtor,
        kExpectedWeaponDtor,
        reinterpret_cast<void*>(&Hook_Weapon_Dtor),
        reinterpret_cast<void**>(&o_weaponDtor),
        "ClientVehicleWeaponEntity::dtor");
    const bool pSub58 = pDtor && PatchVtableSlotVerified(
        kSlotWeaponSub58,
        kExpectedWeaponSub58,
        reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0x58>),
        nullptr,
        "ClientVehicleWeaponEntity::sub58::dtor");
    const bool pSubB0 = pSub58 && PatchVtableSlotVerified(
        kSlotWeaponSubB0,
        kExpectedWeaponSubB0,
        reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0xB0>),
        nullptr,
        "ClientVehicleWeaponEntity::subB0::dtor");
    const bool pSubC8 = pSubB0 && PatchVtableSlotVerified(
        kSlotWeaponSubC8,
        kExpectedWeaponSubC8,
        reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0xC8>),
        nullptr,
        "ClientVehicleWeaponEntity::subC8::dtor");

    if (!pSubC8) {
        if (pSubB0) {
            ru::mem::PatchVtableSlot(kSlotWeaponSubB0, reinterpret_cast<void*>(kExpectedWeaponSubB0), nullptr);
        }
        if (pSub58) {
            ru::mem::PatchVtableSlot(kSlotWeaponSub58, reinterpret_cast<void*>(kExpectedWeaponSub58), nullptr);
        }
        if (pDtor) {
            ru::mem::PatchVtableSlot(kSlotWeaponDtor, reinterpret_cast<void*>(kExpectedWeaponDtor), nullptr);
        }
        if (pOnDeinit) {
            ru::mem::PatchVtableSlot(kSlotWeaponOnDeinit, reinterpret_cast<void*>(kExpectedWeaponOnDeinit), nullptr);
        }
        if (pOnFI) {
            ru::mem::PatchVtableSlot(kSlotWeaponOnFI, reinterpret_cast<void*>(kExpectedWeaponOnFI), nullptr);
        }
        if (pNeedFI) {
            ru::mem::PatchVtableSlot(kSlotWeaponNeedFI, reinterpret_cast<void*>(kExpectedWeaponNeedFI), nullptr);
        }
        s_weaponPostPhysicsMidHook->reset();
        s_weaponCreateMidHook->reset();
        ru::log::Error("WeaponInterpolation: partial vtable slot patch failure; rolled back all weapon hooks.");
        return;
    }

    ru::log::Info("WeaponInterpolation installed (arena-safe ClientVehicleWeaponEntity SideTable + MI dtor hooks active).");
}

} // namespace ru::interp
