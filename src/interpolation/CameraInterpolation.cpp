// SPDX-License-Identifier: MIT
#include "interpolation/CameraInterpolation.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#include <MinHook.h>
#include <windows.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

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
    const void* prevTransition = nullptr;
    bool cameraCut = false;
    bool useFrameInterpolation = false;
    bool hasValidShot = false;
};

ru::SideTable<CinebotCameraNative, CinebotInterpState> s_cameraStates;

using CtorFn = CinebotCameraNative*(__fastcall*)(CinebotCameraNative*, fb::Camera::CreationInfo&, const CinebotCameraData&);
using DtorFn = void*(__fastcall*)(CinebotCameraNative*, uintptr_t);
using CameraOnEventFn = void(__fastcall*)(CinebotCameraNative*, const void*);
using PostFrameUpdateFn = void(__fastcall*)(CinebotCameraNative*, const fb::CameraUpdateInfo&);
using CameraActivateFn = void(__fastcall*)(CinebotCameraNative*);
using CameraDeactivateFn = void(__fastcall*)(CinebotCameraNative*);
using CommitShotFn = void(__fastcall*)(CinebotCameraNative*, const fb::CinebotCameraShot&);
using StateLogicOnEventFn = void(__fastcall*)(void*, const void*);

CtorFn o_ctor = nullptr;
DtorFn o_dtor = nullptr;
CameraOnEventFn o_cameraOnEvent = nullptr;
PostFrameUpdateFn o_postFrameUpdate = nullptr;
CameraActivateFn o_onActivate = nullptr;
CameraDeactivateFn o_onDeactivate = nullptr;
CommitShotFn o_commitShot = nullptr;
StateLogicOnEventFn o_stateLogicOnEvent = nullptr;

// Verified NFS14.exe v1.4.0.0 x64 constants
constexpr uintptr_t kCinebotCameraVtOnEvent       = 0x1413E7948ULL; // vt[5]  -> 0x1400F5C40
constexpr uintptr_t kCinebotCameraVtDtor          = 0x1413E7960ULL; // vt[8]  -> 0x1400F07C0
constexpr uintptr_t kCinebotCameraVtPostSimUpdate = 0x1413E7A48ULL; // vt[37] -> 0x140169F90
constexpr uintptr_t kCinebotCameraVtOnActivate    = 0x1413E7A78ULL; // vt[43] -> 0x1400F1510
constexpr uintptr_t kCinebotCameraVtOnDeactivate  = 0x1413E7A80ULL; // vt[44] -> 0x1400F5740

constexpr uintptr_t kAddrCinebotCameraCtor            = 0x1400EF920ULL;
constexpr uintptr_t kAddrCinebotCameraPostFrameUpdate = 0x1400F7D30ULL;
constexpr uintptr_t kAddrCinebotCameraCommitShot      = 0x1400F47F0ULL;
constexpr uintptr_t kAddrCinebotStateLogicOnEvent     = 0x140102960ULL;

constexpr uint8_t kPrologStateLogicOnEvent[16] = {
    0x4C, 0x8B, 0xDC, 0x57, 0x48, 0x81, 0xEC, 0xA0,
    0x00, 0x00, 0x00, 0x49, 0xC7, 0x43, 0x88, 0xFE,
};

constexpr uint32_t kEvent_CinebotStateStart   = 0x0C9380A2U; // "Start"
constexpr uint32_t kEvent_CinebotCameraReset  = 0x0DB4B330U; // "Reset"
constexpr uint32_t kLink_CinebotCameraTarget  = 0x85DD5EE7U;

constexpr uintptr_t kAddrEntityBusLinkHandleCtor   = 0x14020FCF0ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleGet    = 0x140214830ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleDtor   = 0x140210E50ULL;
constexpr uintptr_t kAddrCinebotTargetLinkTypeInfo = 0x141C82140ULL;
constexpr uintptr_t kAddrCinebotBusTypeInfo        = 0x141F2AF70ULL;

constexpr uintptr_t kVtableCinebotCameraEntity      = 0x1413E92E0ULL;
constexpr uintptr_t kVtableCinebotCameraProxyEntity = 0x1413E93F0ULL;
constexpr uintptr_t kCinebotActiveModeStride        = 0x38ULL;

constexpr bool IsPlausiblePtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

inline fb::Vec3 LerpVec3(const fb::Vec3& a, const fb::Vec3& b, float t) noexcept {
    return fb::Vec3(
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t);
}

inline float DistanceSqVec3(const fb::Vec3& a, const fb::Vec3& b) noexcept {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

inline void MarkCameraDiscontinuity(CinebotInterpState& st) noexcept {
    st.cameraCut = true;
    st.hasValidShot = false;
    st.prevTransition = nullptr;
}

bool TryReadEntityEventIdSeh(const void* entityEvent, uint32_t& outEventId) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(entityEvent);
    if (!IsPlausiblePtr(addr)) {
        return false;
    }
    __try {
        outEventId = *reinterpret_cast<const uint32_t*>(addr + 0x08ULL);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadCinebotCutInfoSeh(
    const CinebotCameraNative* self,
    const void*& outTailTrans,
    bool& outIsTransitioning) noexcept {
    const uintptr_t camAddr = reinterpret_cast<uintptr_t>(self);
    if (!IsPlausiblePtr(camAddr)) {
        return false;
    }
    __try {
        const uintptr_t sentinel = camAddr + 0x460ULL;
        const uintptr_t tailNode = *reinterpret_cast<const uintptr_t*>(camAddr + 0x468ULL);
        outTailTrans = (IsPlausiblePtr(tailNode) && tailNode != sentinel)
                           ? *reinterpret_cast<const void* const*>(tailNode + 0x10ULL)
                           : nullptr;
        outIsTransitioning = (*reinterpret_cast<const uint8_t*>(camAddr + 0x650ULL) != 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTailTrans = nullptr;
        outIsTransitioning = false;
        return false;
    }
}

// Exact POD link descriptor matching CinebotStateLogicEntity::onEvent (0x140102985) & stopMode (0x140105ADD).
struct alignas(8) EntityLinkSpec {
    const void* entityData;
    uint32_t linkId;
    uint32_t pad;
};
static_assert(sizeof(EntityLinkSpec) == 0x10, "Unexpected EntityLinkSpec size");

void* ResolveCinebotStateTargetInner(void* entityBus, const void* entityData) noexcept {
    using LinkHandleCtorFn = void*(__fastcall*)(
        void* outHandle,
        const void* targetTypeInfo,
        const EntityLinkSpec* spec,
        const void* busTypeInfo,
        void* bus);
    using LinkHandleGetFn  = void*(__fastcall*)(void* handle, uint8_t createIfMissing);
    using LinkHandleDtorFn = void(__fastcall*)(void* handle);

    const auto linkCtor = reinterpret_cast<LinkHandleCtorFn>(kAddrEntityBusLinkHandleCtor);
    const auto linkGet  = reinterpret_cast<LinkHandleGetFn>(kAddrEntityBusLinkHandleGet);
    const auto linkDtor = reinterpret_cast<LinkHandleDtorFn>(kAddrEntityBusLinkHandleDtor);

    const EntityLinkSpec spec{
        entityData,
        kLink_CinebotCameraTarget,
        0U,
    };
    // EntityBusLinkHandle writes up to +0x48 (sizeof = 0x50 in 0x140102960 & 0x140105AC0); 0x60 gives 16B slack.
    alignas(16) uint8_t handleBuf[0x60]{};
    bool constructed = false;
    void* target = nullptr;

    __try {
        linkCtor(
            handleBuf,
            reinterpret_cast<const void*>(kAddrCinebotTargetLinkTypeInfo),
            &spec,
            reinterpret_cast<const void*>(kAddrCinebotBusTypeInfo),
            entityBus);
        constructed = true;
        target = linkGet(handleBuf, 0U);
    } __finally {
        if (constructed) {
            linkDtor(handleBuf);
        }
    }
    return target;
}

void* ResolveCinebotStateTargetSeh(void* entityBus, const void* entityData) noexcept {
    __try {
        return ResolveCinebotStateTargetInner(entityBus, entityData);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool IsHandleTopActiveOnTargetSeh(uintptr_t targetAddr, uint32_t stateHandleId) noexcept {
    if (!IsPlausiblePtr(targetAddr)) {
        return false;
    }
    __try {
        const uintptr_t targetVt = *reinterpret_cast<const uintptr_t*>(targetAddr);
        uintptr_t camAddr = 0;
        uint32_t camHandleId = 0;

        if (targetVt == kVtableCinebotCameraEntity) {
            // Direct CinebotCameraEntity (0x1400FEEB0): [target + 0x48] is CinebotCamera*, handle is direct.
            camAddr = *reinterpret_cast<const uintptr_t*>(targetAddr + 0x48ULL);
            camHandleId = stateHandleId;
        } else if (targetVt == kVtableCinebotCameraProxyEntity) {
            // CinebotCameraProxyEntity (0x1400FEF00): must be connected ([+0x30] != 0) with valid WeakPtr ([+0x38]).
            if (*reinterpret_cast<const uint8_t*>(targetAddr + 0x30ULL) == 0) {
                return false;
            }
            const uint32_t bucketCount = *reinterpret_cast<const uint32_t*>(targetAddr + 0x50ULL);
            const uintptr_t bucketsAddr = *reinterpret_cast<const uintptr_t*>(targetAddr + 0x48ULL);
            if (bucketCount == 0 || bucketCount > 0x10000U || !IsPlausiblePtr(bucketsAddr)) {
                return false;
            }

            const uint32_t bucketIdx = stateHandleId % bucketCount;
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(bucketsAddr + static_cast<uintptr_t>(bucketIdx) * 8ULL);
            bool found = false;
            for (uint32_t step = 0; step < 256U && IsPlausiblePtr(node); ++step) {
                if (*reinterpret_cast<const uint32_t*>(node) == stateHandleId) {
                    camHandleId = *reinterpret_cast<const uint32_t*>(node + 0x08ULL);
                    found = true;
                    break;
                }
                node = *reinterpret_cast<const uintptr_t*>(node + 0x28ULL);
            }
            if (!found) {
                return false;
            }

            const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(targetAddr + 0x38ULL);
            if (!IsPlausiblePtr(weakSlot)) {
                return false;
            }
            const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
            if (!IsPlausiblePtr(weakToken) || weakToken < 8ULL) {
                return false;
            }
            const uintptr_t camEntityAddr = weakToken - 8ULL;
            if (!IsPlausiblePtr(camEntityAddr) ||
                *reinterpret_cast<const uintptr_t*>(camEntityAddr) != kVtableCinebotCameraEntity) {
                return false;
            }
            camAddr = *reinterpret_cast<const uintptr_t*>(camEntityAddr + 0x48ULL);
        } else {
            return false;
        }

        if (!IsPlausiblePtr(camAddr)) {
            return false;
        }

        // Exact top-active-mode check matching CinebotCamera::startMode @ 0x1400F8204:
        // *(uint32_t*)(m_activeModesEnd - 0x38) == camHandleId.
        const uintptr_t activeBegin = *reinterpret_cast<const uintptr_t*>(camAddr + 0x108ULL);
        const uintptr_t activeEnd   = *reinterpret_cast<const uintptr_t*>(camAddr + 0x110ULL);
        if (!IsPlausiblePtr(activeBegin) || !IsPlausiblePtr(activeEnd) ||
            activeEnd < activeBegin + kCinebotActiveModeStride) {
            return false;
        }

        const uint32_t topCamHandleId = *reinterpret_cast<const uint32_t*>(activeEnd - kCinebotActiveModeStride);
        return topCamHandleId == camHandleId;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ShouldSuppressRedundantCinebotStateStartSeh(const void* stateEntity, const void* entityEvent) noexcept {
    const uintptr_t selfAddr  = reinterpret_cast<uintptr_t>(stateEntity);
    const uintptr_t eventAddr = reinterpret_cast<uintptr_t>(entityEvent);
    if (!IsPlausiblePtr(selfAddr) || !IsPlausiblePtr(eventAddr)) {
        return false;
    }

    void* entityBus = nullptr;
    const void* entityData = nullptr;
    uint32_t stateHandleId = 0;

    __try {
        const uint32_t eventId = *reinterpret_cast<const uint32_t*>(eventAddr + 0x08ULL);
        if (eventId != kEvent_CinebotStateStart) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(selfAddr + 0x30ULL) == 0) {
            return false;
        }
        entityBus     = *reinterpret_cast<void* const*>(selfAddr + 0x20ULL);
        entityData    = *reinterpret_cast<const void* const*>(selfAddr + 0x28ULL);
        stateHandleId = *reinterpret_cast<const uint32_t*>(selfAddr + 0x34ULL);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(entityBus)) ||
        !IsPlausiblePtr(reinterpret_cast<uintptr_t>(entityData))) {
        return false;
    }

    void* const target = ResolveCinebotStateTargetSeh(entityBus, entityData);
    return IsHandleTopActiveOnTargetSeh(reinterpret_cast<uintptr_t>(target), stateHandleId);
}

void __fastcall Hook_CinebotStateLogicEntity_OnEvent(void* self, const void* entityEvent) {
    // Returning from child submenus in Hideout (GAME, PC SETTINGS, AUDIO, CONTROLS, KEYBOARD, EXTRAS,
    // or Profile/Autolog submenus) re-enters the parent hub and re-fires Start (0x0C9380A2) on the
    // already-top-active CinebotStateLogicEntity, which in vanilla synchronously stops & restarts
    // the mode — resetting the garage sweep in Racer Hideout or dropping CameraManager control to
    // world origin (0,0,0) in Cop Hideout / post-Progression / mid-transition.
    if (ShouldSuppressRedundantCinebotStateStartSeh(self, entityEvent)) {
        return;
    }
    if (o_stateLogicOnEvent) {
        o_stateLogicOnEvent(self, entityEvent);
    }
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

void __fastcall Hook_CinebotCamera_OnActivate(CinebotCameraNative* self) {
    if (self) {
        MarkCameraDiscontinuity(s_cameraStates.GetOrCreate(self));
    }
    if (o_onActivate) {
        o_onActivate(self);
    }
}

void __fastcall Hook_CinebotCamera_OnDeactivate(CinebotCameraNative* self) {
    if (self) {
        MarkCameraDiscontinuity(s_cameraStates.GetOrCreate(self));
    }
    if (o_onDeactivate) {
        o_onDeactivate(self);
    }
}

void __fastcall Hook_CinebotCamera_OnEvent(CinebotCameraNative* self, const void* entityEvent) {
    uint32_t eventId = 0;
    if (self && TryReadEntityEventIdSeh(entityEvent, eventId) && eventId == kEvent_CinebotCameraReset) {
        MarkCameraDiscontinuity(s_cameraStates.GetOrCreate(self));
    }
    if (o_cameraOnEvent) {
        o_cameraOnEvent(self, entityEvent);
    }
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
        // While simulation is paused, Client::calcInterpolationFactor hardcodes
        // interpolationFactor = 1.0f while Pass 3 (VehicleInterpolation) stays frozen
        // at t_pre_pause. Keep m_transform and m_fov frozen at t_pre_pause so the
        // camera never jumps forward onto the vehicle rear decklid.
        if (ru::engine::IsSimulationPaused()) {
            if (!st.hasValidShot && o_postFrameUpdate) {
                o_postFrameUpdate(self, info);
            }
            return;
        }

        // If activated or reset after PostSimUpdate already ran on this frame, step once so
        // m_transform never remains at world origin (0, 0, 0) before the next 30 Hz sim tick.
        if (!st.hasValidShot && o_postFrameUpdate) {
            o_postFrameUpdate(self, info);
        }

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

    // Detect 0-tick BlendTime==0 camera cuts (<20 m apart, e.g. Hideout / takedown cuts):
    // a new CinebotTransitionInstance* reached completed state (!isTransitioning) on its very first tick.
    const void* curTrans = nullptr;
    bool isTransitioning = false;
    const bool hasCutInfo = ReadCinebotCutInfoSeh(self, curTrans, isTransitioning);
    const bool isZeroTickCut =
        hasCutInfo && (curTrans != nullptr) && (curTrans != st.prevTransition) && !isTransitioning;
    st.prevTransition = curTrans;

    // Snap history on initial shot, explicit camera cut / reset / activate, 0-tick cut, or >20 m jump.
    constexpr float kTeleportThresholdSq = 400.0f;
    const bool isDiscontinuous =
        !st.hasValidShot ||
        st.cameraCut ||
        isZeroTickCut ||
        (DistanceSqVec3(newT.trans, st.currentPosition) > kTeleportThresholdSq);

    if (isDiscontinuous) {
        st.prevPosition = newT.trans;
        st.currentPosition = newT.trans;
        st.prevOrientation = newRot;
        st.currentOrientation = newRot;
        st.prevFov = shot.fov;
        st.currentFov = shot.fov;
        st.cameraCut = false;
        st.hasValidShot = true;
    } else {
        st.prevPosition = st.currentPosition;
        st.currentPosition = newT.trans;
        st.prevOrientation = st.currentOrientation;
        st.currentOrientation = newRot;
        st.prevFov = st.currentFov;
        st.currentFov = shot.fov;
    }

    // Only commit newT & shot.fov immediately onto the native camera when frame interpolation is inactive
    // or on a discontinuous cut / activation / reset (e.g. after CinebotCamera::resetState @ 0x1400F8530
    // sets m_transform to world origin). During continuous 30 Hz PostSimUpdate (0x14028102B), writing the
    // un-interpolated t = 1.0 future shot onto m_transform poisons activeCamera->getTransform() before
    // UpdatePass_PostFrame (0x140281B85: ClientUIScreenEffectEntity::update, ClientUIVehicleDisplayEntity,
    // and UISystem projection) runs ahead of ClientCameraViewManager::postFrameUpdate (0x140281C46),
    // causing 30 Hz m_cameraAngularVelocityZ / car-attached HUD sawtooth vibration during drifts.
    if (!st.useFrameInterpolation || isDiscontinuous) {
        self->setTransform(newT);
        self->setFov(shot.fov);
    }
    self->setViewportOffset(shot.viewPortOffset);
    self->setNearPlaneOverride(shot.nearPlane);
    self->setFarPlaneOverride(shot.farPlane);
    if (fb::ICinebotDirector* director = self->getDirector()) {
        director->setTimeScale(shot.timeScale);
    }
}

bool InstallVerifiedMinHook(
    uintptr_t targetAddr,
    void* detour,
    void** outOrig,
    const char* label,
    const uint8_t* expectedProlog16 = nullptr,
    uintptr_t expectedEnd = 0) {
    if (!ru::mem::IsMemoryReadable(targetAddr, 16)) {
        ru::log::Error("CameraInterpolation: %s (0x%llX) not readable.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    DWORD64 imageBase = 0;
    RUNTIME_FUNCTION* rtFn = RtlLookupFunctionEntry(static_cast<DWORD64>(targetAddr), &imageBase, nullptr);
    if (!rtFn || (static_cast<uintptr_t>(imageBase) + static_cast<uintptr_t>(rtFn->BeginAddress)) != targetAddr ||
        (expectedEnd != 0 && (static_cast<uintptr_t>(imageBase) + static_cast<uintptr_t>(rtFn->EndAddress)) != expectedEnd)) {
        ru::log::Error("CameraInterpolation: %s (0x%llX) .pdata bounds mismatch.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    if (expectedProlog16 && std::memcmp(reinterpret_cast<const void*>(targetAddr), expectedProlog16, 16) != 0) {
        ru::log::Error("CameraInterpolation: %s (0x%llX) prologue mismatch.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    void* const targetPtr = reinterpret_cast<void*>(targetAddr);
    if (MH_CreateHook(targetPtr, detour, outOrig) != MH_OK) {
        ru::log::Error("CameraInterpolation: MH_CreateHook failed for %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    if (MH_EnableHook(targetPtr) != MH_OK) {
        MH_RemoveHook(targetPtr);
        if (outOrig) {
            *outOrig = nullptr;
        }
        ru::log::Error("CameraInterpolation: MH_EnableHook failed for %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    return true;
}

} // namespace

void ApplyCameraInterpolation() {
    // Always install the Hideout CinebotStateLogicEntity re-entry fix even if frame interpolation is toggled off,
    // as re-firing Start (0x0C9380A2) on an already-top-active mode is a vanilla Hideout camera bug.
    InstallVerifiedMinHook(
        kAddrCinebotStateLogicOnEvent,
        reinterpret_cast<void*>(&Hook_CinebotStateLogicEntity_OnEvent),
        reinterpret_cast<void**>(&o_stateLogicOnEvent),
        "CinebotStateLogicEntity::onEvent",
        kPrologStateLogicOnEvent);

    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("CameraInterpolation skipped (disabled in config; Hideout camera state fix active).");
        return;
    }

    // Verify all 5 CinebotCamera vtable slots before hooking or patching.
    constexpr uintptr_t kExpectedVtOnEvent       = 0x1400F5C40ULL;
    constexpr uintptr_t kExpectedVtDtor          = 0x1400F07C0ULL;
    constexpr uintptr_t kExpectedVtPostSimUpdate = 0x140169F90ULL;
    constexpr uintptr_t kExpectedVtOnActivate    = 0x1400F1510ULL;
    constexpr uintptr_t kExpectedVtOnDeactivate  = 0x1400F5740ULL;

    if (!ru::mem::IsMemoryReadable(kCinebotCameraVtOnEvent, (kCinebotCameraVtOnDeactivate - kCinebotCameraVtOnEvent) + sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtOnEvent) != kExpectedVtOnEvent ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtDtor) != kExpectedVtDtor ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtPostSimUpdate) != kExpectedVtPostSimUpdate ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtOnActivate) != kExpectedVtOnActivate ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtOnDeactivate) != kExpectedVtOnDeactivate) {
        ru::log::Error("CameraInterpolation: CinebotCamera vtable verification failed; skipping camera interpolation.");
        return;
    }

    // Install all 3 CinebotCamera MinHooks BEFORE patching the 5 CinebotCamera vtable slots,
    // rolling back cleanly if any MinHook fails.
    const bool ctorOk = InstallVerifiedMinHook(
        kAddrCinebotCameraCtor,
        reinterpret_cast<void*>(&Hook_CinebotCamera_Ctor),
        reinterpret_cast<void**>(&o_ctor),
        "CinebotCamera::ctor",
        nullptr,
        0x1400EFAEDULL);
    if (!ctorOk) {
        return;
    }

    const bool postFrameOk = InstallVerifiedMinHook(
        kAddrCinebotCameraPostFrameUpdate,
        reinterpret_cast<void*>(&Hook_CinebotCamera_PostFrameUpdate),
        reinterpret_cast<void**>(&o_postFrameUpdate),
        "CinebotCamera::postFrameUpdate",
        nullptr,
        0x1400F7DFCULL);
    if (!postFrameOk) {
        MH_DisableHook(reinterpret_cast<void*>(kAddrCinebotCameraCtor));
        MH_RemoveHook(reinterpret_cast<void*>(kAddrCinebotCameraCtor));
        o_ctor = nullptr;
        return;
    }

    const bool commitShotOk = InstallVerifiedMinHook(
        kAddrCinebotCameraCommitShot,
        reinterpret_cast<void*>(&Hook_CinebotCamera_CommitShot),
        reinterpret_cast<void**>(&o_commitShot),
        "CinebotCamera::commitShot",
        nullptr,
        0x1400F481CULL);
    if (!commitShotOk) {
        MH_DisableHook(reinterpret_cast<void*>(kAddrCinebotCameraPostFrameUpdate));
        MH_RemoveHook(reinterpret_cast<void*>(kAddrCinebotCameraPostFrameUpdate));
        MH_DisableHook(reinterpret_cast<void*>(kAddrCinebotCameraCtor));
        MH_RemoveHook(reinterpret_cast<void*>(kAddrCinebotCameraCtor));
        o_postFrameUpdate = nullptr;
        o_ctor            = nullptr;
        return;
    }

    // Pre-populate original vtable pointers and patch all 5 CinebotCamera vtable slots:
    //   vt[5]  onEvent       (0x1413E7948)
    //   vt[8]  dtor          (0x1413E7960)
    //   vt[37] postSimUpdate (0x1413E7A48)
    //   vt[43] onActivate    (0x1413E7A78)
    //   vt[44] onDeactivate  (0x1413E7A80)
    o_cameraOnEvent = reinterpret_cast<CameraOnEventFn>(kExpectedVtOnEvent);
    o_dtor          = reinterpret_cast<DtorFn>(kExpectedVtDtor);
    o_onActivate    = reinterpret_cast<CameraActivateFn>(kExpectedVtOnActivate);
    o_onDeactivate  = reinterpret_cast<CameraDeactivateFn>(kExpectedVtOnDeactivate);

    ru::mem::PatchVtableSlot(kCinebotCameraVtOnEvent, reinterpret_cast<void*>(&Hook_CinebotCamera_OnEvent), reinterpret_cast<void**>(&o_cameraOnEvent));
    ru::mem::PatchVtableSlot(kCinebotCameraVtDtor, reinterpret_cast<void*>(&Hook_CinebotCamera_Dtor), reinterpret_cast<void**>(&o_dtor));
    ru::mem::PatchVtableSlot(kCinebotCameraVtPostSimUpdate, reinterpret_cast<void*>(&Hook_CinebotCamera_PostSimUpdate));
    ru::mem::PatchVtableSlot(kCinebotCameraVtOnActivate, reinterpret_cast<void*>(&Hook_CinebotCamera_OnActivate), reinterpret_cast<void**>(&o_onActivate));
    ru::mem::PatchVtableSlot(kCinebotCameraVtOnDeactivate, reinterpret_cast<void*>(&Hook_CinebotCamera_OnDeactivate), reinterpret_cast<void**>(&o_onDeactivate));

    ru::log::Info("CameraInterpolation installed (Cinebot SideTable + Hideout camera state fix active).");
}

} // namespace ru::interp
