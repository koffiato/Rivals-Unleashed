// SPDX-License-Identifier: MIT
#include "interpolation/WeaponInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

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

ru::SideTable<ClientVehicleWeaponEntityNative, WeaponInterpState> s_weaponStates;

SafetyHookMid s_weaponCreateMidHook{};
SafetyHookMid s_weaponPostPhysicsMidHook{};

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

    if (auto* st = s_weaponStates.Find(self)) {
        if (st->interpolatedTransform.hasOutgoingConnections()) {
            ApplyWeaponStateInterpolation(*st, info.interpolationFactor);
        }
    }
}

void __fastcall Hook_Weapon_OnDeinit(ClientVehicleWeaponEntityNative* self, const EntityDeinitInfo& info) {
    if (auto* st = s_weaponStates.Find(self)) {
        st->hasValidHistory = false;
    }
    if (o_weaponOnDeinit) {
        o_weaponOnDeinit(self, info);
    }
}

void* __fastcall Hook_Weapon_Dtor(ClientVehicleWeaponEntityNative* self, uintptr_t flags) {
    void* ret = o_weaponDtor ? o_weaponDtor(self, flags) : nullptr;
    s_weaponStates.Erase(self);
    return ret;
}

} // namespace

void ApplyWeaponInterpolation() {
    const auto& cfg = ru::Config::Get();
    if (!cfg.enableVehicleAndCamera && !cfg.enableUIAndHud) {
        ru::log::Info("WeaponInterpolation skipped (disabled in config).");
        return;
    }

    // Hook inside sub_1408F2830 (ClientVehicleWeaponEntity creator helper) to register InterpolatedTransform
    // into our SideTable without expanding ClientVehicleWeaponEntity's 0x710 arena allocation.
    s_weaponCreateMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x1408F2878ULL),
        [](SafetyHookContext& ctx) {
            auto* entity = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rdi);
            const auto* params = reinterpret_cast<const fb::EntityFactoryParams*>(ctx.rsi);
            if (!entity || !params || !params->base.entityBus || !params->data) {
                return;
            }

            ru::fb_patch::NotifyEntityBus(params->base.entityBus, params->data);

            auto& st = s_weaponStates.GetOrCreate(entity);
            st = WeaponInterpState{};

            fb::LinearTransform ident(fb::LinearTransform::Identity);
            using CreateFieldOverrideFn = fb::PropertyWriterBase*(__fastcall*)(
                void*, fb::PropertyWriterBase*, const void*, int32_t, uintptr_t, void*);
            auto createFieldOverride = reinterpret_cast<CreateFieldOverrideFn>(0x14023FC00ULL);
            createFieldOverride(
                params->base.entityBus,
                &st.interpolatedTransform,
                params->data,
                kFieldHash_InterpolatedTransform,
                0x1419F5640ULL,
                &ident);
        });

    // Hook inside ClientVehicleWeaponEntity::postPhysicsUpdate (0x1408FFD95)
    s_weaponPostPhysicsMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x1408FFD95ULL),
        [](SafetyHookContext& ctx) {
            auto* self = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rbx);
            const auto* updateInfo = reinterpret_cast<const fb::EntityUpdateInfo*>(ctx.rbp);
            if (!self || !updateInfo) {
                return;
            }

            auto* st = s_weaponStates.Find(self);
            if (!st || !st->interpolatedTransform.hasOutgoingConnections()) {
                return;
            }

            const fb::LinearTransform currTrans = self->m_transformOutput.get();
            const fb::Quat currRot(currTrans);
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
        });

    // Opt ClientVehicleWeaponEntity into UpdatePass_FrameInterpolation:
    // vtable slot 0x141571470 (needFrameInterpolationUpdate) -> 0x140759840 (return true)
    // vtable slot 0x141571478 (onFrameInterpolationUpdate) -> Hook_Weapon_FrameInterpolationUpdate
    ru::mem::PatchVtableSlot(0x141571470ULL, reinterpret_cast<void*>(0x140759840ULL));
    ru::mem::PatchVtableSlot(0x141571478ULL, reinterpret_cast<void*>(&Hook_Weapon_FrameInterpolationUpdate));

    // Clean up SideTable on both onDeinit (0x1415713B0) and ~ClientVehicleWeaponEntity (0x141571370).
    ru::mem::PatchVtableSlot(
        0x1415713B0ULL,
        reinterpret_cast<void*>(&Hook_Weapon_OnDeinit),
        reinterpret_cast<void**>(&o_weaponOnDeinit));
    ru::mem::PatchVtableSlot(
        0x141571370ULL,
        reinterpret_cast<void*>(&Hook_Weapon_Dtor),
        reinterpret_cast<void**>(&o_weaponDtor));

    ru::log::Info("WeaponInterpolation installed (arena-safe ClientVehicleWeaponEntity SideTable active).");
}

} // namespace ru::interp
