// SPDX-License-Identifier: MIT
#include "interpolation/WeaponInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SideTable.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <safetyhook.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::interp {

namespace {

constexpr int32_t  kFieldHash_InterpolatedTransform = static_cast<int32_t>(0xDCAE85AAU);
constexpr uint32_t kWorldSpaceTransformTag          = 0xAFAFAFAFu;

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
    uint32_t transTagW = kWorldSpaceTransformTag;
    bool hasValidHistory = false;
};

ru::NoDestruct<ru::SideTable<ClientVehicleWeaponEntityNative, WeaponInterpState>> s_weaponStates{};
static_assert(std::is_trivially_destructible_v<decltype(s_weaponStates)>);

ru::NoDestruct<SafetyHookMid> s_weaponCreateMidHook{};
ru::NoDestruct<SafetyHookMid> s_weaponPostPhysicsMidHook{};
std::atomic<uint32_t>         g_activeWeaponCalls{0};
std::atomic<bool>             g_weaponHooksInstalled{false};

class EntityDeinitInfo;
using WeaponOnDeinitFn = void(__fastcall*)(ClientVehicleWeaponEntityNative*, const EntityDeinitInfo&);
using WeaponDtorFn = void*(__fastcall*)(ClientVehicleWeaponEntityNative*, uintptr_t);

std::atomic<WeaponOnDeinitFn> o_weaponOnDeinit{nullptr};
std::atomic<WeaponDtorFn>     o_weaponDtor{nullptr};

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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
    if (auto st = s_weaponStates->FindShared(self)) {
        // Keep st->interpolatedTransform's m_cache intact so deinit->reinit without destruction
        // (createFieldOverride only runs at entity creation) never permanently breaks TargetingAreaScreenRoot.
        st->hasValidHistory = false;
    }
    if (const WeaponOnDeinitFn orig = o_weaponOnDeinit.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void* __fastcall Hook_Weapon_Dtor(ClientVehicleWeaponEntityNative* self, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
    s_weaponStates->Erase(self);
    const WeaponDtorFn orig = o_weaponDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

template <size_t SubOffset>
void* __fastcall Hook_Weapon_SubDtor(void* subSelf, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
    if (!subSelf) {
        return nullptr;
    }
    auto* primarySelf = reinterpret_cast<ClientVehicleWeaponEntityNative*>(
        reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    s_weaponStates->Erase(primarySelf);
    const WeaponDtorFn orig = o_weaponDtor.load(std::memory_order_acquire);
    return orig ? orig(primarySelf, flags) : nullptr;
}

} // namespace

void ApplyWeaponInterpolation() {
    constexpr uintptr_t kAddrWeaponCreateMid      = 0x1408F2878ULL;
    constexpr uintptr_t kAddrWeaponPostPhysicsMid = 0x1408FFD95ULL;
    if (!ru::mem::IsMemoryReadable(kAddrWeaponCreateMid, 16) ||
        !ru::hooks::VerifyFunctionPdataContaining(
            kAddrWeaponCreateMid, 0x1408F2830ULL, 0x1408F28BBULL, "WeaponInterpolation::createMid", true) ||
        !ru::mem::IsMemoryReadable(kAddrWeaponPostPhysicsMid, 16) ||
        !ru::hooks::VerifyFunctionPdataContaining(
            kAddrWeaponPostPhysicsMid, 0x1408FFD17ULL, 0x1408FFFBFULL, "WeaponInterpolation::postPhysicsMid", true)) {
        ru::log::Error("WeaponInterpolation: target mid-hook .pdata bounds mismatch; skipping.");
        return;
    }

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

    // Pre-populate original function pointers before publishing primary & MI secondary detours.
    void* origOnDeinit = reinterpret_cast<void*>(kExpectedWeaponOnDeinit);
    void* origDtor     = reinterpret_cast<void*>(kExpectedWeaponDtor);
    o_weaponOnDeinit.store(reinterpret_cast<WeaponOnDeinitFn>(origOnDeinit), std::memory_order_release);
    o_weaponDtor.store(reinterpret_cast<WeaponDtorFn>(origDtor), std::memory_order_release);

    auto addVerifiedSlot = [](
        ru::hooks::HookTransaction& tx,
        uintptr_t slotAddr,
        uintptr_t expectedFunc,
        void* detour,
        void** outOrig,
        const char* label) -> bool {
        if (*reinterpret_cast<const uintptr_t*>(slotAddr) != expectedFunc) {
            ru::log::Error("WeaponInterpolation: vtable slot 0x%llX mismatch for %s.",
                           static_cast<unsigned long long>(slotAddr), label);
            return false;
        }
        return tx.AddVtablePatch(slotAddr, detour, outOrig, label);
    };

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeWeaponCalls, 200);

    // Hook inside sub_1408F2830 (ClientVehicleWeaponEntity creator helper) to register InterpolatedTransform
    // into our SideTable without expanding ClientVehicleWeaponEntity's 0x710 arena allocation.
    const bool okCreate = tx.AddMid(
        s_weaponCreateMidHook,
        kAddrWeaponCreateMid,
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
            auto* entity = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rdi);
            const auto* params = reinterpret_cast<const fb::EntityFactoryParams*>(ctx.rsi);
            if (!entity || !params || !params->base.entityBus || !params->data) {
                return;
            }

            ru::fb_patch::NotifyEntityBus(params->base.entityBus, params->data);

            auto st = s_weaponStates->GetOrCreateShared(entity);
            *st = WeaponInterpState{};
            fb::LinearTransform ident(fb::LinearTransform::Identity);
            ident.trans.simdValue.m128_u32[3] = kWorldSpaceTransformTag;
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
        },
        "ClientVehicleWeaponEntity::createMid");

    // Hook inside ClientVehicleWeaponEntity::postPhysicsUpdate (0x1408FFD95)
    const bool okPostPhysics = okCreate && tx.AddMid(
        s_weaponPostPhysicsMidHook,
        kAddrWeaponPostPhysicsMid,
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeWeaponCalls);
            auto* self = reinterpret_cast<ClientVehicleWeaponEntityNative*>(ctx.rbx);
            const auto* updateInfo = reinterpret_cast<const fb::EntityUpdateInfo*>(ctx.rbp);
            if (!self || !updateInfo) {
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

            if (auto st = s_weaponStates->FindShared(self)) {
                if (!st->interpolatedTransform.hasOutgoingConnections()) {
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
            }
        },
        "ClientVehicleWeaponEntity::postPhysicsMid");

    // Opt ClientVehicleWeaponEntity into UpdatePass_FrameInterpolation and hook lifecycle cleanup
    // with reverse-order rollback on partial failure.
    const bool okAll = okPostPhysics &&
        addVerifiedSlot(
            tx,
            kSlotWeaponNeedFI,
            kExpectedWeaponNeedFI,
            reinterpret_cast<void*>(0x140759840ULL),
            nullptr,
            "ClientVehicleWeaponEntity::needFrameInterpolationUpdate") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponOnFI,
            kExpectedWeaponOnFI,
            reinterpret_cast<void*>(&Hook_Weapon_FrameInterpolationUpdate),
            nullptr,
            "ClientVehicleWeaponEntity::onFrameInterpolationUpdate") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponOnDeinit,
            kExpectedWeaponOnDeinit,
            reinterpret_cast<void*>(&Hook_Weapon_OnDeinit),
            &origOnDeinit,
            "ClientVehicleWeaponEntity::onDeinit") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponDtor,
            kExpectedWeaponDtor,
            reinterpret_cast<void*>(&Hook_Weapon_Dtor),
            &origDtor,
            "ClientVehicleWeaponEntity::dtor") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponSub58,
            kExpectedWeaponSub58,
            reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0x58>),
            nullptr,
            "ClientVehicleWeaponEntity::sub58::dtor") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponSubB0,
            kExpectedWeaponSubB0,
            reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0xB0>),
            nullptr,
            "ClientVehicleWeaponEntity::subB0::dtor") &&
        addVerifiedSlot(
            tx,
            kSlotWeaponSubC8,
            kExpectedWeaponSubC8,
            reinterpret_cast<void*>(&Hook_Weapon_SubDtor<0xC8>),
            nullptr,
            "ClientVehicleWeaponEntity::subC8::dtor");

    if (!okAll) {
        tx.Rollback();
        o_weaponOnDeinit.store(nullptr, std::memory_order_release);
        o_weaponDtor.store(nullptr, std::memory_order_release);
        ru::log::Error("WeaponInterpolation: hook/vtable installation failed; rolled back all weapon hooks.");
        return;
    }

    tx.Commit();
    o_weaponOnDeinit.store(reinterpret_cast<WeaponOnDeinitFn>(origOnDeinit), std::memory_order_release);
    o_weaponDtor.store(reinterpret_cast<WeaponDtorFn>(origDtor), std::memory_order_release);
    g_weaponHooksInstalled.store(true, std::memory_order_release);

    ru::log::Info("WeaponInterpolation installed (arena-safe ClientVehicleWeaponEntity SideTable + MI dtor hooks active).");
}

void ShutdownWeaponInterpolation() {
    if (!g_weaponHooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    auto restoreSlot = [](uintptr_t slotAddr, uintptr_t origAddr) noexcept {
        if (ru::mem::IsMemoryReadable(slotAddr, sizeof(void*))) {
            (void)ru::mem::PatchVtableSlot(slotAddr, reinterpret_cast<void*>(origAddr), nullptr);
        }
    };
    restoreSlot(kSlotWeaponSubC8, kExpectedWeaponSubC8);
    restoreSlot(kSlotWeaponSubB0, kExpectedWeaponSubB0);
    restoreSlot(kSlotWeaponSub58, kExpectedWeaponSub58);
    restoreSlot(kSlotWeaponDtor, kExpectedWeaponDtor);
    restoreSlot(kSlotWeaponOnDeinit, kExpectedWeaponOnDeinit);
    restoreSlot(kSlotWeaponOnFI, kExpectedWeaponOnFI);
    restoreSlot(kSlotWeaponNeedFI, kExpectedWeaponNeedFI);

    if (*s_weaponCreateMidHook) {
        (void)s_weaponCreateMidHook->disable();
    }
    if (*s_weaponPostPhysicsMidHook) {
        (void)s_weaponPostPhysicsMidHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeWeaponCalls, 200)) {
        s_weaponCreateMidHook->reset();
        s_weaponPostPhysicsMidHook->reset();
        s_weaponStates->Clear();
    }
}

} // namespace ru::interp
