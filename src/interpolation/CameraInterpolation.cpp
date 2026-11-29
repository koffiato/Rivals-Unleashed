// SPDX-License-Identifier: MIT
#include "interpolation/CameraInterpolation.h"

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#include <MinHook.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ru::interp {

namespace {

class CinebotCameraData;

class CinebotCameraNative : public fb::TargetCamera {
public:
    float getFov() const { return m_fov; }
    void setFov(float fov) { m_fov = fov; }

    fb::ICinebotDirector* getDirector() const { return m_director; }

    void setNearPlaneOverride(float nearPlane) {
        using Fn = void(__fastcall*)(CinebotCameraNative*, float);
        reinterpret_cast<Fn>(__vftable[30])(this, nearPlane);
    }

    void setFarPlaneOverride(float farPlane) {
        using Fn = void(__fastcall*)(CinebotCameraNative*, float);
        reinterpret_cast<Fn>(__vftable[31])(this, farPlane);
    }

private:
    char m_gapD0[1192];                // 0x0D0..0x578
    fb::ICinebotDirector* m_director;  // 0x578
    char m_gap580[240];                // 0x580..0x670
};
static_assert(sizeof(CinebotCameraNative) == 0x670, "Unexpected CinebotCamera size");

struct alignas(16) CinebotInterpState {
    fb::Quat prevOrientation{};
    fb::Quat currentOrientation{};
    fb::Vec3 prevPosition{};
    fb::Vec3 currentPosition{};
    float prevFov = 0.0f;
    float currentFov = 0.0f;
    bool cameraCut = false;
    bool useFrameInterpolation = false;
    bool hasValidShot = false;
};

ru::SideTable<CinebotCameraNative, CinebotInterpState> s_cameraStates;

using CtorFn = CinebotCameraNative*(__fastcall*)(CinebotCameraNative*, fb::Camera::CreationInfo&, const CinebotCameraData&);
using DtorFn = void*(__fastcall*)(CinebotCameraNative*, uintptr_t);
using PostFrameUpdateFn = void(__fastcall*)(CinebotCameraNative*, const fb::CameraUpdateInfo&);
using CommitShotFn = void(__fastcall*)(CinebotCameraNative*, const fb::CinebotCameraShot&);

CtorFn o_ctor = nullptr;
DtorFn o_dtor = nullptr;
PostFrameUpdateFn o_postFrameUpdate = nullptr;
CommitShotFn o_commitShot = nullptr;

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

inline bool IsVisualFrameInterpolationEnabled() {
    constexpr uintptr_t kSettingsManagerPtrAddr = 0x141CACD28ULL;
    auto* cachedClientSettings = reinterpret_cast<uintptr_t*>(0x141A4A8D0ULL);
    constexpr uintptr_t kClientSettingsTypeInfo = 0x141F717F0ULL;
    using GetContainerFn = char*(__fastcall*)(uintptr_t, uintptr_t);
    auto getContainer = reinterpret_cast<GetContainerFn>(0x14016FAC0ULL);

    char* container = reinterpret_cast<char*>(*cachedClientSettings);
    if (!container) {
        const uintptr_t settingsMgr = *reinterpret_cast<const uintptr_t*>(kSettingsManagerPtrAddr);
        if (settingsMgr >= 0x10000ULL && settingsMgr <= 0x00007FFFFFFEFFFFULL) {
            container = getContainer(settingsMgr, kClientSettingsTypeInfo);
            *cachedClientSettings = reinterpret_cast<uintptr_t>(container);
        }
    }
    return container && *reinterpret_cast<const bool*>(container + 0xCA);
}

CinebotCameraNative* __fastcall Hook_CinebotCamera_Ctor(
    CinebotCameraNative* self,
    fb::Camera::CreationInfo& info,
    const CinebotCameraData& cameraData) {
    CinebotCameraNative* result = o_ctor(self, info, cameraData);
    if (result) {
        auto& st = s_cameraStates.GetOrCreate(result);
        st = CinebotInterpState{};
    }
    return result;
}

void* __fastcall Hook_CinebotCamera_Dtor(CinebotCameraNative* self, uintptr_t flags) {
    void* ret = o_dtor ? o_dtor(self, flags) : nullptr;
    s_cameraStates.Erase(self);
    return ret;
}

void __fastcall Hook_CinebotCamera_PostSimUpdate(CinebotCameraNative* self, const fb::CameraUpdateInfo& info) {
    auto& st = s_cameraStates.GetOrCreate(self);
    if (IsVisualFrameInterpolationEnabled()) {
        st.useFrameInterpolation = true;
        if (o_postFrameUpdate) {
            o_postFrameUpdate(self, info);
        }
    } else {
        st.useFrameInterpolation = false;
    }
}

void __fastcall Hook_CinebotCamera_PostFrameUpdate(CinebotCameraNative* self, const fb::CameraUpdateInfo& info) {
    auto& st = s_cameraStates.GetOrCreate(self);
    if (st.useFrameInterpolation) {
        if (st.hasValidShot) {
            const float t = fb::clamp(info.interpolationFactor, 0.0f, 1.0f);
            const fb::Vec3 interpPos = LerpVec3(st.prevPosition, st.currentPosition, t);
            const fb::Quat interpRot = fb::slerp(st.prevOrientation, st.currentOrientation, t);
            const fb::LinearTransform interpTransform(interpRot, interpPos);
            self->setTransform(interpTransform);
            self->setFov(fb::lerp(st.prevFov, st.currentFov, t));
        }
    } else {
        if (o_postFrameUpdate) {
            o_postFrameUpdate(self, info);
        }
        if (st.hasValidShot) {
            const fb::LinearTransform trans(st.currentOrientation, st.currentPosition);
            self->setTransform(trans);
            self->setFov(st.currentFov);
        }
    }
}

void __fastcall Hook_CinebotCamera_CommitShot(CinebotCameraNative* self, const fb::CinebotCameraShot& shot) {
    if (!shot.valid) {
        return;
    }

    auto& st = s_cameraStates.GetOrCreate(self);

    fb::LinearTransform transform = self->getTransform();
    shot.calcTransform(transform);

    // Exact 180-degree rotation about Y: diag(-1, +1, -1) * transform (avoids pi float drift).
    const fb::LinearTransform rotYPi(
        fb::Vec3(-1.0f, 0.0f, 0.0f),
        fb::Vec3(0.0f, 1.0f, 0.0f),
        fb::Vec3(0.0f, 0.0f, -1.0f),
        fb::Vec3(0.0f, 0.0f, 0.0f));
    const fb::LinearTransform newT = rotYPi * transform;
    const fb::Quat newRot(newT);

    // Snap history on initial shot, explicit camera cut, or large (>20 m) teleport/garage transition
    // so cameras never lerp from the world origin or across the map for one frame.
    constexpr float kTeleportThresholdSq = 400.0f;
    const bool isDiscontinuous =
        !st.hasValidShot || st.cameraCut || (DistanceSqVec3(newT.trans, st.currentPosition) > kTeleportThresholdSq);

    if (isDiscontinuous) {
        st.prevPosition = newT.trans;
        st.currentPosition = newT.trans;
        st.prevOrientation = newRot;
        st.currentOrientation = newRot;
        st.prevFov = shot.fov;
        st.currentFov = shot.fov;
        st.cameraCut = false;
        st.hasValidShot = true;
        self->setTransform(newT);
        self->setFov(shot.fov);
    } else {
        st.prevPosition = st.currentPosition;
        st.currentPosition = newT.trans;
        st.prevOrientation = st.currentOrientation;
        st.currentOrientation = newRot;
        st.prevFov = st.currentFov;
        st.currentFov = shot.fov;
    }

    self->setViewportOffset(shot.viewPortOffset);
    self->setNearPlaneOverride(shot.nearPlane);
    self->setFarPlaneOverride(shot.farPlane);
    if (fb::ICinebotDirector* director = self->getDirector()) {
        director->setTimeScale(shot.timeScale);
    }
}

} // namespace

void ApplyCameraInterpolation() {
    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("CameraInterpolation skipped (disabled in config).");
        return;
    }

    // Redirect CinebotCamera::postSimUpdate (vtable[37] at 0x1413E7A48) and destructor (vtable[8] at 0x1413E7960).
    ru::mem::PatchVtableSlot(0x1413E7960ULL, reinterpret_cast<void*>(&Hook_CinebotCamera_Dtor), reinterpret_cast<void**>(&o_dtor));
    ru::mem::PatchVtableSlot(0x1413E7A48ULL, reinterpret_cast<void*>(&Hook_CinebotCamera_PostSimUpdate));

    auto* ctorTarget = reinterpret_cast<void*>(0x1400EF920ULL);
    if (MH_CreateHook(ctorTarget, reinterpret_cast<void*>(&Hook_CinebotCamera_Ctor), reinterpret_cast<void**>(&o_ctor)) == MH_OK) {
        MH_EnableHook(ctorTarget);
    } else {
        ru::log::Error("CameraInterpolation: failed to hook CinebotCamera::ctor (0x1400EF920).");
    }

    auto* postFrameTarget = reinterpret_cast<void*>(0x1400F7D30ULL);
    if (MH_CreateHook(postFrameTarget, reinterpret_cast<void*>(&Hook_CinebotCamera_PostFrameUpdate), reinterpret_cast<void**>(&o_postFrameUpdate)) == MH_OK) {
        MH_EnableHook(postFrameTarget);
    } else {
        ru::log::Error("CameraInterpolation: failed to hook CinebotCamera::postFrameUpdate (0x1400F7D30).");
    }

    auto* commitShotTarget = reinterpret_cast<void*>(0x1400F47F0ULL);
    if (MH_CreateHook(commitShotTarget, reinterpret_cast<void*>(&Hook_CinebotCamera_CommitShot), reinterpret_cast<void**>(&o_commitShot)) == MH_OK) {
        MH_EnableHook(commitShotTarget);
    } else {
        ru::log::Error("CameraInterpolation: failed to hook CinebotCamera::commitShot (0x1400F47F0).");
    }

    ru::log::Info("CameraInterpolation installed (per-instance CinebotCamera SideTable active).");
}

} // namespace ru::interp
