// SPDX-License-Identifier: MIT
#include "interpolation/CameraInterpolation.h"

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

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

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
    fb::Vec3 prevFocusPos{};
    fb::Vec3 currentFocusPos{};
    fb::Vec3 currentSafeTarget{};
    float prevFov = 0.0f;
    float currentFov = 0.0f;
    float prevTargetDist = 0.0f;
    float currentTargetDist = 0.0f;
    const void* prevTransition = nullptr;
    uint64_t seenPhotoModeExitGen = 0;
    float savedPhotoModeNearPlaneOverride = 0.0f;
    float savedPhotoModeDofFocusDistance = 0.0f;
    bool hasSavedPhotoModeProps = false;
    bool cameraCut = false;
    bool useFrameInterpolation = false;
    bool hasValidShot = false;
    bool prevHasFocusPos = false;
    bool currentHasFocusPos = false;
    bool hasSafeTarget = false;
    bool currentIsExternalDriving = false;
};
static_assert(offsetof(fb::CinebotCameraShot, safeTarget) == 0x90, "Unexpected CinebotCameraShot::safeTarget offset");
static_assert(offsetof(fb::CinebotCameraShot, safeTargetValid) == 0xA0, "Unexpected CinebotCameraShot::safeTargetValid offset");

ru::NoDestruct<ru::SideTable<CinebotCameraNative, CinebotInterpState>> s_cameraStates{};
static_assert(std::is_trivially_destructible_v<decltype(s_cameraStates)>);

using DtorFn = void*(__fastcall*)(CinebotCameraNative*, uintptr_t);
using CameraActivateFn = void(__fastcall*)(CinebotCameraNative*);
using CameraDeactivateFn = void(__fastcall*)(CinebotCameraNative*);
using StateLogicOnEventFn = void(__fastcall*)(void*, const void*);
using RenderViewSetNearPlaneFn = void(__fastcall*)(void* renderView, float nearPlane);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_ctorHook{};
std::atomic<DtorFn>             o_dtor{nullptr};
ru::NoDestruct<SafetyHookInline> g_resetStateHook{};
ru::NoDestruct<SafetyHookInline> g_postFrameUpdateHook{};
std::atomic<CameraActivateFn>   o_onActivate{nullptr};
std::atomic<CameraDeactivateFn> o_onDeactivate{nullptr};
ru::NoDestruct<SafetyHookInline> g_commitShotHook{};
ru::NoDestruct<SafetyHookInline> g_stateLogicOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_clientCameraViewPostFrameHook{};
ru::NoDestruct<SafetyHookInline> g_updateRenderViewsHook{};
ru::NoDestruct<SafetyHookMid>    g_buildFrustumAspectHook{};
std::atomic<bool>                g_cameraHooksInstalled{false};
std::atomic<bool>                g_cameraVtablePatched{false};

// Photo Mode camera override & RenderView near-plane state (zero TLS / SRWLOCK + atomics only)
std::atomic<PhotoModeCameraCallback> g_photoModeCallback{nullptr};
std::atomic<uint64_t>                g_photoModeExitGen{0};
std::atomic<float>                   g_activePhotoModeNearPlane{0.0f};
std::atomic<bool>                    g_renderViewSetNearPlaneVerified{false};
std::atomic<bool>                    g_renderViewSetAspectRatioVerified{false};
std::atomic<bool>                    g_renderViewCopyAssignVerified{false};
std::atomic<float>                   g_liveViewportAspect{0.0f};
std::atomic<uintptr_t>               g_lastPrimaryActiveCamera{0};
std::atomic<bool>                    g_cameraCutPending{false};
std::atomic<int64_t>                 g_pmLastFrameQpc{0};
std::atomic<int64_t>                 g_qpcFreq{0};
std::atomic<float>                   g_lastCinebotTargetDist{-1.0f};

ru::seh::FaultSite                   g_memFault{"CameraInterpolation::MemoryAccess"};

SRWLOCK             g_gameplayPoseLock = SRWLOCK_INIT;
fb::LinearTransform g_lastGameplayTransform(fb::LinearTransform::Identity);
float               g_lastGameplayFovDeg   = 55.0f;
bool                g_hasGameplayPose      = false;
fb::Vec3            g_lastCinebotFocusWorld{};
float               g_lastCinebotFocusDist = -1.0f;
bool                g_hasCinebotFocus      = false;
bool                g_lastCinebotIsExternalDriving = false;
bool                g_hasSavedNearPlane    = false;
float               g_savedNearPlane       = 0.25f;

// Verified NFS14.exe v1.4.0.0 x64 constants (CinebotCamera primary vtable = 0x1413E79D0)
constexpr uintptr_t kCinebotCameraVtDtor          = 0x1413E79E8ULL; // vt[3]  -> 0x1400F0790 (scalarDeletingDtor)
constexpr uintptr_t kCinebotCameraVtPostSimUpdate = 0x1413E7A48ULL; // vt[15] -> 0x140169F90
constexpr uintptr_t kCinebotCameraVtOnActivate    = 0x1413E7A78ULL; // vt[21] -> 0x1400F1510
constexpr uintptr_t kCinebotCameraVtOnDeactivate  = 0x1413E7A80ULL; // vt[22] -> 0x1400F5740

constexpr uintptr_t kVtableCameraTrackCamera      = 0x141431D40ULL; // CameraTrackBase::CameraTrackCamera
constexpr uintptr_t kVtableAntCameraTrackCamera   = 0x141431E90ULL; // AntCameraTrackCamera

constexpr uintptr_t kAddrCinebotCameraCtor             = 0x1400EF920ULL;
constexpr uintptr_t kAddrCinebotCameraResetState       = 0x1400F8530ULL; // .pdata 0x1400F8530..0x1400F85F1
constexpr uintptr_t kAddrCinebotCameraResetStateEnd    = 0x1400F85F1ULL;
constexpr uintptr_t kAddrCinebotCameraPostFrameUpdate  = 0x1400F7D30ULL;
constexpr uintptr_t kAddrCinebotCameraCommitShot       = 0x1400F47F0ULL;
constexpr uintptr_t kAddrCinebotStateLogicOnEvent      = 0x140102960ULL;
constexpr uintptr_t kAddrClientCameraViewPostFrame     = 0x1402C8710ULL;
constexpr uintptr_t kAddrClientCameraViewPostFrameEnd  = 0x1402C875AULL;
constexpr uintptr_t kAddrRenderViewSetNearPlane        = 0x1405AF460ULL;
constexpr uintptr_t kAddrRenderViewSetAspectRatio      = 0x1405AF1D0ULL;
constexpr uintptr_t kAddrRenderViewCopyAssign          = 0x140296420ULL;
constexpr uintptr_t kAddrGameRendererUpdateRenderViews = 0x1402A9900ULL;
constexpr uintptr_t kAddrGameRendererUpdateRenderViewsEnd = 0x1402A9927ULL;
constexpr uintptr_t kAddrClientCameraViewBuildFrustumStart      = 0x1402C5230ULL;
constexpr uintptr_t kAddrClientCameraViewBuildFrustumEnd        = 0x1402C5372ULL;
constexpr uintptr_t kAddrClientCameraViewBuildFrustumAspectSite = 0x1402C5334ULL;
constexpr uintptr_t kGlobalDx11RenderDevicePtr         = 0x141D37498ULL;
constexpr uintptr_t kGlobalCameraViewManagerPtr        = 0x141D06058ULL;
constexpr size_t    kOffClientCameraViewActiveCamera   = 0x130ULL;
constexpr size_t    kOffClientCameraViewRenderView     = 0xE50ULL;
constexpr size_t    kOffRenderViewNearPlane            = 0x6CULL;
constexpr size_t    kOffCameraDofFocusDistance         = 0xB4ULL;
constexpr size_t    kOffCinebotNearPlaneOverride       = 0x654ULL;

// Shipped 30 Hz Cinebot & Camera-Shake bug sites (Slice #90):
constexpr uintptr_t kAddrBouncePitchChunkStart         = 0x14010B014ULL;
constexpr uintptr_t kAddrBouncePitchChunkEnd           = 0x14010B123ULL;
constexpr uintptr_t kAddrBouncePitchAlphaSite          = 0x14010B0C2ULL;

constexpr uintptr_t kAddrImpactShakeStart              = 0x140111F70ULL;
constexpr uintptr_t kAddrImpactShakeEnd                = 0x140112116ULL;
constexpr uintptr_t kAddrImpactShakeDecaySite          = 0x140111FD1ULL;

constexpr uintptr_t kAddrHighSpeedShakeChunkStart      = 0x140106DAEULL;
constexpr uintptr_t kAddrHighSpeedShakeChunkEnd        = 0x140106E3FULL;
constexpr uintptr_t kAddrHighSpeedShakeClampSite       = 0x140106E36ULL;
constexpr uintptr_t kAddrHighSpeedShakeClampResume     = 0x140106E4AULL;

constexpr uintptr_t kAddrWobbleShakeStart              = 0x1401070F0ULL;
constexpr uintptr_t kAddrWobbleShakeEnd                = 0x1401074ABULL;
constexpr uintptr_t kAddrWobbleShakeVelZSite           = 0x1401072FCULL;
constexpr uintptr_t kAddrWobbleShakePosZSite           = 0x140107315ULL;

constexpr uintptr_t kAddrGameplayShakeStepStart        = 0x1401078B0ULL;
constexpr uintptr_t kAddrGameplayShakeStepEnd          = 0x1401079E7ULL;
constexpr uintptr_t kAddrGameplayShakeSignVelSite      = 0x1401078EEULL;

// fb::TorusTransposerEntity::vfunc_22_shared2 (.pdata 0x1400F79B0..0x1400F79FF):
// Passes hardcoded 1/30f (0x1413CDC94) to updateBasisTransform (0x1400F4140) instead of Cinebot's
// active mode dt ([rdi+0x10]), causing crash/wreck/hideout/intro torus orbits to run up to 20x too
// fast during slow-motion.
constexpr uintptr_t kAddrTorusTransposerStart          = 0x1400F79B0ULL;
constexpr uintptr_t kAddrTorusTransposerEnd            = 0x1400F79FFULL;
constexpr uintptr_t kAddrTorusTransposerDtSite         = 0x1400F79D2ULL;

// ExternalDrivingControllerEntity::updateAccelAndVerticalSpring (.pdata 0x14010A2F5..0x14010A3DE)
// & updateFOV (.pdata 0x14010A8A0..0x14010AB72):
// - 0x14010A369: unclamped 6*dt Euler blend inverts on hitch frames (dt > 0.167 s).
// - 0x14010A3C5: clamps longitudinal spring position ([rbx+0x2E8], meters) to [-240*dt, +240*dt],
//   collapsing under slow-mo and ballooning to +/-48m on a 200ms hitch instead of fixed +/-8m.
// - 0x14010AB1E: unclamped 3*dt FOV blend inverts on hitch frames (dt > 0.333 s).
constexpr uintptr_t kAddrExtDriveSpringChunkStart      = 0x14010A2F5ULL;
constexpr uintptr_t kAddrExtDriveSpringChunkEnd        = 0x14010A3DEULL;
constexpr uintptr_t kAddrExtDriveLerpSite              = 0x14010A369ULL;
constexpr uintptr_t kAddrExtDriveSpringClampSite       = 0x14010A3C5ULL;
constexpr uintptr_t kAddrExtDriveSpringClampResume     = 0x14010A3E9ULL;

constexpr uintptr_t kAddrExtDriveFovStart              = 0x14010A8A0ULL;
constexpr uintptr_t kAddrExtDriveFovEnd                = 0x14010AB72ULL;
constexpr uintptr_t kAddrExtDriveFovLerpSite           = 0x14010AB1EULL;

// Additional Cinebot / ExternalDriving slow-mo, hitch, and pause-NaN fixes:
// - CAM-01: ExternalDrivingControllerEntity::onCollisionImpulse (0x140108A17..0x140108BE8)
//   multiplies by simDt twice (dt^2 collapse in slow-mo, 36x whip on 200ms hitch).
constexpr uintptr_t kAddrExtDriveCollChunkStart        = 0x140108A17ULL;
constexpr uintptr_t kAddrExtDriveCollChunkEnd          = 0x140108BE8ULL;
constexpr uintptr_t kAddrExtDriveCollDtSite            = 0x140108A66ULL;

// - CAM-02: ExternalDrivingControllerEntity::updatePitchAndGradient:
//   0x14010ADAD braking dive (* dt*60), 0x14010AF0C quadratic 360*dt^2 gradient smoother
//   (inverts > 52.7ms hitch, 100x slow-mo freeze), 0x14010B05C landing bounce (* dt*60).
constexpr uintptr_t kAddrExtDriveBrakeChunkStart       = 0x14010ABBBULL;
constexpr uintptr_t kAddrExtDriveBrakeChunkEnd         = 0x14010ADB4ULL;
constexpr uintptr_t kAddrExtDriveBrakeSite             = 0x14010ADADULL;
constexpr uintptr_t kAddrExtDriveBrakeResume           = 0x14010ADB2ULL;
constexpr uintptr_t kAddrExtDriveGradChunkStart        = 0x14010AEF1ULL;
constexpr uintptr_t kAddrExtDriveGradChunkEnd          = 0x14010B014ULL;
constexpr uintptr_t kAddrExtDriveGradSite              = 0x14010AF0CULL;
constexpr uintptr_t kAddrExtDriveGradResume            = 0x14010AF11ULL;
constexpr uintptr_t kAddrExtDriveBounceTargetSite      = 0x14010B05CULL;
constexpr uintptr_t kAddrExtDriveBounceTargetResume    = 0x14010B061ULL;

// - CAM-03: CameraGameplayShake::update (0x14010752B..0x14010755D, 0x14010755D..0x1401075B7):
//   0x14010754E dt <= 0.001f skip guard freezes camera in slow-mo; 0x140107570 hoisted subDt
//   overshoots on variable/hitch dt when remDt < 1/60s.
constexpr uintptr_t kAddrGameplayShakeEpsStart         = 0x14010752BULL;
constexpr uintptr_t kAddrGameplayShakeEpsEnd           = 0x14010755DULL;
constexpr uintptr_t kAddrGameplayShakeEpsSite          = 0x14010754EULL;
constexpr uintptr_t kAddrGameplayShakeEpsResume        = 0x140107557ULL;
constexpr uintptr_t kAddrGameplayShakeLoopStart        = 0x14010755DULL;
constexpr uintptr_t kAddrGameplayShakeLoopEnd          = 0x1401075B7ULL;
constexpr uintptr_t kAddrGameplayShakeLoopSite         = 0x140107570ULL;

// - CAM-11: ExternalDrivingControllerEntity unclamped hitch lerps (dt*7.2 @ 0x14010DED1,
//   dt*6.0 @ 0x1401133D5) invert on hitches > 139 ms / 167 ms.
constexpr uintptr_t kAddrExtDriveCamUpdStart           = 0x14010DDA0ULL;
constexpr uintptr_t kAddrExtDriveCamUpdEnd             = 0x14010E797ULL;
constexpr uintptr_t kAddrExtDriveLerp72Site            = 0x14010DED1ULL;
constexpr uintptr_t kAddrExtDriveSubStart              = 0x140113330ULL;
constexpr uintptr_t kAddrExtDriveSubEnd                = 0x1401134B6ULL;
constexpr uintptr_t kAddrExtDriveLerp60Site            = 0x1401133D5ULL;

// - CAM-13: Unguarded zero-dt divss in FPSCamera (0x1402C8A88, sanitize post-div at 8B 0x1402C8A8C)
//   & CinebotDamperEntity (0x1400F88A9, 5B divss).
constexpr uintptr_t kAddrFpsCamDivStart                = 0x1402C8A38ULL;
constexpr uintptr_t kAddrFpsCamDivEnd                  = 0x1402C8ABBULL;
constexpr uintptr_t kAddrFpsCamDivSite                 = 0x1402C8A8CULL;
constexpr uintptr_t kAddrCinebotDamperStart            = 0x1400F87EBULL;
constexpr uintptr_t kAddrCinebotDamperEnd              = 0x1400F8915ULL;
constexpr uintptr_t kAddrCinebotDamperDivSite          = 0x1400F88A9ULL;
constexpr uintptr_t kAddrCinebotDamperDivResume        = 0x1400F88AEULL;

// - CAM-03: Unguarded zero-duration divss in CameraFovController::update (0x1402B45E8).
constexpr uintptr_t kAddrCamFovDivStart                = 0x1402B45D8ULL;
constexpr uintptr_t kAddrCamFovDivEnd                  = 0x1402B4644ULL;
constexpr uintptr_t kAddrCamFovDivSite                 = 0x1402B45E8ULL;
constexpr uintptr_t kAddrCamFovDivSkip                 = 0x1402B4607ULL;

// - CAM-14: CameraCloudControllerEntity::vfunc_23 (0x14010FAF8..0x14010FB49) loads 33.0f seconds
//   instead of 0.033f seconds, defeating IsRealTime hitch clamping.
constexpr uintptr_t kAddrCamCloudChunkStart            = 0x14010FAF8ULL;
constexpr uintptr_t kAddrCamCloudChunkEnd              = 0x14010FB49ULL;
constexpr uintptr_t kAddrCamCloudClampSite             = 0x14010FB07ULL;
constexpr uintptr_t kAddrCamCloudClampResume           = 0x14010FB22ULL;

// - CAM-16: TorusTransposerEntity spring solver (0x1400EAB6D..0x1400EAD3E @ 0x1400EABE6 & 0x1400EAC41)
//   uses linear clamp(w * dt * 30, 0, 1), softening springs 2.44x under slow-mo.
constexpr uintptr_t kAddrTorusSpringStart              = 0x1400EAB6DULL;
constexpr uintptr_t kAddrTorusSpringEnd                = 0x1400EAD3EULL;
constexpr uintptr_t kAddrTorusSpringSite1              = 0x1400EABE6ULL;
constexpr uintptr_t kAddrTorusSpringResume1            = 0x1400EABF4ULL;
constexpr uintptr_t kAddrTorusSpringSite2              = 0x1400EAC41ULL;
constexpr uintptr_t kAddrTorusSpringResume2            = 0x1400EAC4FULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_bouncePitchClampHook{};
ru::NoDestruct<SafetyHookMid> g_impactShakeClampHook{};
ru::NoDestruct<SafetyHookMid> g_highSpeedShakeClampHook{};
ru::NoDestruct<SafetyHookMid> g_wobbleShakeVelZHook{};
ru::NoDestruct<SafetyHookMid> g_wobbleShakePosZHook{};
ru::NoDestruct<SafetyHookMid> g_gameplayShakeSignVelHook{};
ru::NoDestruct<SafetyHookMid> g_torusTransposerDtHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveLerpClampHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveSpringClampHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveFovLerpClampHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveCollDtHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveBrakeDiveHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveGradSmoothHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveBounceTargetHook{};
ru::NoDestruct<SafetyHookMid> g_gameplayShakeEpsHook{};
ru::NoDestruct<SafetyHookMid> g_gameplayShakeLoopHook{};
ru::NoDestruct<SafetyHookMid> g_extDriveLerp72Hook{};
ru::NoDestruct<SafetyHookMid> g_extDriveLerp60Hook{};
ru::NoDestruct<SafetyHookMid> g_fpsCamDivGuardHook{};
ru::NoDestruct<SafetyHookMid> g_cinebotDamperDivGuardHook{};
ru::NoDestruct<SafetyHookMid> g_camFovDivGuardHook{};
ru::NoDestruct<SafetyHookMid> g_camCloudClampHook{};
ru::NoDestruct<SafetyHookMid> g_torusSpring1Hook{};
ru::NoDestruct<SafetyHookMid> g_torusSpring2Hook{};

constexpr uint8_t kPrologStateLogicOnEvent[16] = {
    0x4C, 0x8B, 0xDC, 0x57, 0x48, 0x81, 0xEC, 0xA0,
    0x00, 0x00, 0x00, 0x49, 0xC7, 0x43, 0x88, 0xFE,
};
constexpr uint8_t kPrologCinebotResetState[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48,
};
constexpr uint8_t kPrologCinebotPostFrameUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
};
constexpr uint8_t kPrologClientCameraViewPostFrame[16] = {
    0x4C, 0x8B, 0xDC, 0x53, 0x48, 0x81, 0xEC, 0x90,
    0x00, 0x00, 0x00, 0x0F, 0x29, 0x74, 0x24, 0x70,
};
constexpr uint8_t kPrologRenderViewSetNearPlane[16] = {
    0x0F, 0x2E, 0x49, 0x6C, 0x74, 0x0C, 0x83, 0x89,
    0x90, 0x00, 0x00, 0x00, 0x09, 0xF3, 0x0F, 0x11,
};
constexpr uint8_t kPrologRenderViewSetAspectRatio[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x0F, 0x29,
    0x74, 0x24, 0x20, 0x0F, 0x28, 0xF1, 0x48, 0x8B,
};
constexpr uint8_t kPrologRenderViewCopyAssign[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x0F, 0x28, 0x02, 0x48, 0x8B, 0xFA,
};
constexpr uint8_t kPrologGameRendererUpdateRenderViews[16] = {
    0x40, 0x55, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48,
    0x8D, 0xAC, 0x24, 0xF8, 0xFA, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigBuildFrustumAspect[10] = {
    0x48, 0x8D, 0x44, 0x24, 0x50, // lea rax, [rsp + 0x50]
    0xC6, 0x44, 0x24, 0x30, 0x01, // mov byte ptr [rsp + 0x30], 1
};

constexpr uint32_t kEvent_CinebotStateStart   = 0x0C9380A2U; // "Start"
constexpr uint32_t kLink_CinebotCameraTarget  = 0x85DD5EE7U;

constexpr uintptr_t kAddrEntityBusLinkHandleCtor   = 0x14020FCF0ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleGet    = 0x140214830ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleDtor   = 0x140210E50ULL;
constexpr uintptr_t kAddrCinebotTargetLinkTypeInfo = 0x141C82140ULL;
constexpr uintptr_t kAddrCinebotBusTypeInfo        = 0x141F2AF70ULL;

constexpr uintptr_t kVtableCinebotCameraEntity      = 0x1413E92E0ULL;
constexpr uintptr_t kVtableCinebotCameraProxyEntity = 0x1413E93F0ULL;
constexpr uintptr_t kCinebotActiveModeStride        = 0x38ULL;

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
    st.hasSafeTarget = false;
    st.prevTransition = nullptr;
}

bool ReadCinebotCutInfoSeh(
    const CinebotCameraNative* self,
    const void*& outTailTrans,
    bool& outIsTransitioning) noexcept {
    const uintptr_t camAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(camAddr)) {
        return false;
    }
    __try {
        const uintptr_t sentinel = camAddr + 0x460ULL;
        const uintptr_t tailNode = *reinterpret_cast<const uintptr_t*>(camAddr + 0x468ULL);
        outTailTrans = (ru::seh::IsPlausibleUserPtr(tailNode) && tailNode != sentinel)
                           ? *reinterpret_cast<const void* const*>(tailNode + 0x10ULL)
                           : nullptr;
        outIsTransitioning = (*reinterpret_cast<const uint8_t*>(camAddr + 0x650ULL) != 0);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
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
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return nullptr;
    }
}

bool IsHandleTopActiveOnTargetSeh(uintptr_t targetAddr, uint32_t stateHandleId) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(targetAddr)) {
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
            if (bucketCount == 0 || bucketCount > 0x10000U || !ru::seh::IsPlausibleUserPtr(bucketsAddr)) {
                return false;
            }

            const uint32_t bucketIdx = stateHandleId % bucketCount;
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(bucketsAddr + static_cast<uintptr_t>(bucketIdx) * 8ULL);
            bool found = false;
            for (uint32_t step = 0; step < 256U && ru::seh::IsPlausibleUserPtr(node); ++step) {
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
            if (!ru::seh::IsPlausibleUserPtr(weakSlot)) {
                return false;
            }
            const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
            if (!ru::seh::IsPlausibleUserPtr(weakToken) || weakToken < 8ULL) {
                return false;
            }
            const uintptr_t camEntityAddr = weakToken - 8ULL;
            if (!ru::seh::IsPlausibleUserPtr(camEntityAddr) ||
                *reinterpret_cast<const uintptr_t*>(camEntityAddr) != kVtableCinebotCameraEntity) {
                return false;
            }
            camAddr = *reinterpret_cast<const uintptr_t*>(camEntityAddr + 0x48ULL);
        } else {
            return false;
        }

        if (!ru::seh::IsPlausibleUserPtr(camAddr)) {
            return false;
        }

        // Exact top-active-mode check matching CinebotCamera::startMode @ 0x1400F8204:
        // *(uint32_t*)(m_activeModesEnd - 0x38) == camHandleId.
        const uintptr_t activeBegin = *reinterpret_cast<const uintptr_t*>(camAddr + 0x108ULL);
        const uintptr_t activeEnd   = *reinterpret_cast<const uintptr_t*>(camAddr + 0x110ULL);
        if (!ru::seh::IsPlausibleUserPtr(activeBegin) || !ru::seh::IsPlausibleUserPtr(activeEnd) ||
            activeEnd < activeBegin + kCinebotActiveModeStride) {
            return false;
        }

        const uint32_t topCamHandleId = *reinterpret_cast<const uint32_t*>(activeEnd - kCinebotActiveModeStride);
        return topCamHandleId == camHandleId;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool ShouldSuppressRedundantCinebotStateStartSeh(const void* stateEntity, const void* entityEvent) noexcept {
    const uintptr_t selfAddr  = reinterpret_cast<uintptr_t>(stateEntity);
    const uintptr_t eventAddr = reinterpret_cast<uintptr_t>(entityEvent);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr) || !ru::seh::IsPlausibleUserPtr(eventAddr)) {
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
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }

    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entityBus)) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entityData))) {
        return false;
    }

    void* const target = ResolveCinebotStateTargetSeh(entityBus, entityData);
    return IsHandleTopActiveOnTargetSeh(reinterpret_cast<uintptr_t>(target), stateHandleId);
}

std::atomic<uint32_t> g_activeCameraHookCalls{0};

void __fastcall Hook_CinebotStateLogicEntity_OnEvent(void* self, const void* entityEvent) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Returning from child submenus in Hideout (GAME, PC SETTINGS, AUDIO, CONTROLS, KEYBOARD, EXTRAS,
    // or Profile/Autolog submenus) re-enters the parent hub and re-fires Start (0x0C9380A2) on the
    // already-top-active CinebotStateLogicEntity, which in vanilla synchronously stops & restarts
    // the mode — resetting the garage sweep in Racer Hideout or dropping CameraManager control to
    // world origin (0,0,0) in Cop Hideout / post-Progression / mid-transition.
    if (ShouldSuppressRedundantCinebotStateStartSeh(self, entityEvent)) {
        return;
    }
    if (*g_stateLogicOnEventHook) {
        g_stateLogicOnEventHook->original<StateLogicOnEventFn>()(self, entityEvent);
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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    CinebotCameraNative* result = *g_ctorHook
        ? g_ctorHook->call<CinebotCameraNative*, CinebotCameraNative*, fb::Camera::CreationInfo&, const CinebotCameraData&>(
              self, info, cameraData)
        : nullptr;
    if (result) {
        s_cameraStates->WithOrCreateMut(result, [](CinebotInterpState& st) {
            st = CinebotInterpState{};
        });
    }
    return result;
}

void* __fastcall Hook_CinebotCamera_Dtor(CinebotCameraNative* self, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (self) {
        s_cameraStates->Erase(self);
    }
    const DtorFn orig = o_dtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall Hook_CinebotCamera_OnActivate(CinebotCameraNative* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (self) {
        s_cameraStates->WithOrCreateMut(self, [](CinebotInterpState& st) {
            MarkCameraDiscontinuity(st);
        });
    }
    if (const CameraActivateFn orig = o_onActivate.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void __fastcall Hook_CinebotCamera_OnDeactivate(CinebotCameraNative* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (self) {
        s_cameraStates->WithOrCreateMut(self, [](CinebotInterpState& st) {
            MarkCameraDiscontinuity(st);
        });
    }
    if (const CameraDeactivateFn orig = o_onDeactivate.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void __fastcall Hook_CinebotCamera_ResetState(CinebotCameraNative* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (self) {
        s_cameraStates->WithOrCreateMut(self, [](CinebotInterpState& st) {
            MarkCameraDiscontinuity(st);
        });
    }
    if (*g_resetStateHook) {
        g_resetStateHook->call<void>(self);
    }
}

void __fastcall Hook_CinebotCamera_PostSimUpdate(CinebotCameraNative* self, const fb::CameraUpdateInfo& info) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (!self) {
        return;
    }
    const bool enableInterp = IsVisualFrameInterpolationEnabled();
    s_cameraStates->WithOrCreateMut(self, [enableInterp](CinebotInterpState& st) {
        st.useFrameInterpolation = enableInterp;
    });
    if (enableInterp && *g_postFrameUpdateHook) {
        g_postFrameUpdateHook->call<void, CinebotCameraNative*, const fb::CameraUpdateInfo&>(self, info);
    }
}

float ComputePhotoModeRenderDeltaSec() noexcept {
    int64_t freq = g_qpcFreq.load(std::memory_order_relaxed);
    if (freq <= 0) {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            freq = f.QuadPart;
            g_qpcFreq.store(freq, std::memory_order_relaxed);
        }
    }
    LARGE_INTEGER now{};
    if (freq > 0 && QueryPerformanceCounter(&now)) {
        const int64_t prev = g_pmLastFrameQpc.exchange(now.QuadPart, std::memory_order_relaxed);
        if (prev > 0 && now.QuadPart > prev) {
            const float dt = static_cast<float>(static_cast<double>(now.QuadPart - prev) / static_cast<double>(freq));
            if (std::isfinite(dt) && dt > 0.0f) {
                return fb::clamp(dt, 0.0001f, 0.1f);
            }
        }
    }
    const float fallback = ru::engine::GetSmoothedFrameDelta();
    return (std::isfinite(fallback) && fallback > 0.0001f) ? fb::clamp(fallback, 0.0001f, 0.1f) : (1.0f / 60.0f);
}

bool IsPrimaryCameraViewSeh(const void* viewPtr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(viewPtr))) {
        return false;
    }
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(kGlobalCameraViewManagerPtr);
        if (!ru::seh::IsPlausibleUserPtr(mgr)) {
            return false;
        }
        const uint32_t count = *reinterpret_cast<const uint32_t*>(mgr + 0x10ULL);
        if (count == 0u || count > 16u) {
            return false;
        }
        const uintptr_t viewsArr = *reinterpret_cast<const uintptr_t*>(mgr + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(viewsArr)) {
            return false;
        }
        const uintptr_t view0 = *reinterpret_cast<const uintptr_t*>(viewsArr);
        return view0 == reinterpret_cast<uintptr_t>(viewPtr);
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool IsViewActiveCameraTimelineCutsceneSeh(const void* viewPtr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(viewPtr))) {
        return false;
    }
    __try {
        const uintptr_t activeCam = *reinterpret_cast<const uintptr_t*>(
            reinterpret_cast<uintptr_t>(viewPtr) + kOffClientCameraViewActiveCamera);
        if (!ru::seh::IsPlausibleUserPtr(activeCam)) {
            return false;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(activeCam);
        return vft == kVtableCameraTrackCamera || vft == kVtableAntCameraTrackCamera;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool IsPrimaryViewTimelineCutsceneSeh() noexcept {
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(kGlobalCameraViewManagerPtr);
        if (!ru::seh::IsPlausibleUserPtr(mgr)) {
            return false;
        }
        const uint32_t count = *reinterpret_cast<const uint32_t*>(mgr + 0x10ULL);
        if (count == 0u || count > 16u) {
            return false;
        }
        const uintptr_t viewsArr = *reinterpret_cast<const uintptr_t*>(mgr + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(viewsArr)) {
            return false;
        }
        const uintptr_t view0 = *reinterpret_cast<const uintptr_t*>(viewsArr);
        return IsViewActiveCameraTimelineCutsceneSeh(reinterpret_cast<const void*>(view0));
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

void ApplyRenderViewNearPlaneSeh(void* viewPtr, float nearPlane, bool saveOriginal) noexcept {
    if (!g_renderViewSetNearPlaneVerified.load(std::memory_order_acquire) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(viewPtr))) {
        return;
    }
    __try {
        auto* renderView = reinterpret_cast<uint8_t*>(viewPtr) + kOffClientCameraViewRenderView;
        if (saveOriginal && !g_hasSavedNearPlane) {
            const float curNear = *reinterpret_cast<const float*>(renderView + kOffRenderViewNearPlane);
            if (std::isfinite(curNear) && curNear > 0.001f && curNear < 100.0f) {
                g_savedNearPlane    = curNear;
                g_hasSavedNearPlane = true;
            }
        }
        reinterpret_cast<RenderViewSetNearPlaneFn>(kAddrRenderViewSetNearPlane)(renderView, nearPlane);
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
    }
}

void SyncClientCameraViewAspectSeh(void* viewPtr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(viewPtr))) {
        return;
    }
    using GetScreenInfoFn = uintptr_t(__fastcall*)(uintptr_t, uint32_t);
    using SetAspectFn     = float(__fastcall*)(void*, float);
    __try {
        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kGlobalDx11RenderDevicePtr);
        if (!ru::seh::IsPlausibleUserPtr(dev)) {
            return;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(dev);
        if (!ru::seh::IsPlausibleUserPtr(vft)) {
            return;
        }
        const auto getScreenInfo = *reinterpret_cast<const GetScreenInfoFn*>(vft + 0x50ULL);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(getScreenInfo))) {
            return;
        }
        const uintptr_t screenInfo = getScreenInfo(dev, 0u);
        if (!ru::seh::IsPlausibleUserPtr(screenInfo)) {
            return;
        }
        const uint32_t width  = *reinterpret_cast<const uint32_t*>(screenInfo + 0x08ULL);
        const uint32_t height = *reinterpret_cast<const uint32_t*>(screenInfo + 0x0CULL);
        if (width == 0u || height == 0u) {
            return;
        }
        const float rawAspect = static_cast<float>(width) / static_cast<float>(height);
        if (!std::isfinite(rawAspect) || rawAspect <= 0.0f) {
            return;
        }
        const float aspect = fb::clamp(rawAspect, 0.5f, 6.0f);
        g_liveViewportAspect.store(aspect, std::memory_order_release);
        if (g_renderViewSetAspectRatioVerified.load(std::memory_order_acquire)) {
            auto* renderView = reinterpret_cast<uint8_t*>(viewPtr) + kOffClientCameraViewRenderView;
            (void)reinterpret_cast<SetAspectFn>(kAddrRenderViewSetAspectRatio)(renderView, aspect);
        }
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
    }
}

void OnBuildFrustumAspectMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-01: ClientCameraView::buildFrustum reads m_renderView.aspect (+0xEC4), which vanilla never updates from 4:3.
    const float aspect = g_liveViewportAspect.load(std::memory_order_acquire);
    if (aspect > 0.0f) {
        ctx.xmm2.f32[0] = aspect;
    }
}

void ResetPrimaryPrevViewOnCutSeh(uintptr_t gameRenderer) noexcept {
    if (!g_renderViewCopyAssignVerified.load(std::memory_order_acquire) ||
        !ru::seh::IsPlausibleUserPtr(gameRenderer)) {
        return;
    }
    using CopyAssignFn = void(__fastcall*)(uintptr_t dst, uintptr_t src);
    constexpr uintptr_t kOffGameRendererActiveViews = 0x68ULL;
    constexpr uintptr_t kOffGameRendererActiveCount = 0x60ULL;
    constexpr uintptr_t kOffGameViewDescPrevView    = 0x490ULL;
    __try {
        const uint32_t count = *reinterpret_cast<const uint32_t*>(gameRenderer + kOffGameRendererActiveCount);
        if (count == 0u || count > 16u) {
            return;
        }
        const uintptr_t activeViews = *reinterpret_cast<const uintptr_t*>(gameRenderer + kOffGameRendererActiveViews);
        if (!ru::seh::IsPlausibleUserPtr(activeViews) || (activeViews & 0xFULL) != 0ULL) {
            return;
        }
        reinterpret_cast<CopyAssignFn>(kAddrRenderViewCopyAssign)(
            activeViews + kOffGameViewDescPrevView,
            activeViews);
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
    }
}

void __fastcall Hook_GameRenderer_UpdateRenderViews(
    uintptr_t self,
    uint32_t viewCount,
    uintptr_t viewsArray) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (*g_updateRenderViewsHook) {
        g_updateRenderViewsHook->call<void>(self, viewCount, viewsArray);
    }
    // CAM-02: on active camera switch, reset GameViewDesc.m_prevView (+0x490) to m_view (+0x0)
    // so motion blur and temporal reprojection do not inherit the previous camera's velocity for 1 frame.
    if (viewCount > 0u && g_cameraCutPending.exchange(false, std::memory_order_acq_rel)) {
        ResetPrimaryPrevViewOnCutSeh(self);
    }
}

bool ReadCameraFloatFieldSeh(const CinebotCameraNative* self, size_t offset, float& outVal) noexcept {
    outVal = 0.0f;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const float*>(addr + offset);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        outVal = 0.0f;
        return false;
    }
}

void WriteCameraDofFocusDistanceSeh(CinebotCameraNative* self, float focusDist) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return;
    }
    __try {
        *reinterpret_cast<float*>(addr + kOffCameraDofFocusDistance) = focusDist;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
    }
}

void RestorePhotoModeCameraProps(CinebotCameraNative* self, CinebotInterpState& st) noexcept {
    if (!st.hasSavedPhotoModeProps) {
        return;
    }
    self->setNearPlaneOverride(st.savedPhotoModeNearPlaneOverride);
    WriteCameraDofFocusDistanceSeh(self, st.savedPhotoModeDofFocusDistance);
    st.hasSavedPhotoModeProps = false;
}

void __fastcall Hook_ClientCameraView_PostFrameUpdate(
    void* view,
    float simDt,
    float filteredDt,
    float interpFactor,
    int realm) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (*g_clientCameraViewPostFrameHook) {
        g_clientCameraViewPostFrameHook->call<void>(
            view, simDt, filteredDt, interpFactor, realm);
    }

    if (!IsPrimaryCameraViewSeh(view)) {
        return;
    }

    // CAM-01: keep ClientCameraView::m_renderView (+0xE50) aspect synced to live viewport.
    SyncClientCameraViewAspectSeh(view);

    // CAM-02: detect primary activeCamera (+0x130) switch to signal a 1-frame camera cut.
    uintptr_t activeCam = 0;
    if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(view) + kOffClientCameraViewActiveCamera, activeCam) &&
        activeCam != 0) {
        const uintptr_t prevCam = g_lastPrimaryActiveCamera.exchange(activeCam, std::memory_order_acq_rel);
        if (prevCam != 0 && prevCam != activeCam) {
            g_cameraCutPending.store(true, std::memory_order_release);
        }
    }

    const bool cutsceneActive = IsViewActiveCameraTimelineCutsceneSeh(view);
    const float pmNear = cutsceneActive ? 0.0f : g_activePhotoModeNearPlane.load(std::memory_order_acquire);
    if (pmNear > 0.0f && std::isfinite(pmNear)) {
        ApplyRenderViewNearPlaneSeh(view, pmNear, /*saveOriginal=*/true);
    } else if (g_hasSavedNearPlane) {
        const float restoreNear = g_savedNearPlane;
        g_hasSavedNearPlane     = false;
        ApplyRenderViewNearPlaneSeh(view, restoreNear, /*saveOriginal=*/false);
    }
}

void SyncPhotoModeExitDiscontinuity(CinebotCameraNative* self, CinebotInterpState& st) noexcept {
    const uint64_t exitGen = g_photoModeExitGen.load(std::memory_order_acquire);
    if (st.seenPhotoModeExitGen == exitGen) {
        return;
    }
    st.seenPhotoModeExitGen = exitGen;
    MarkCameraDiscontinuity(st);
    RestorePhotoModeCameraProps(self, st);
    fb::LinearTransform restoreT(fb::LinearTransform::Identity);
    float restoreFov = 0.0f;
    bool hasRestore  = false;
    AcquireSRWLockShared(&g_gameplayPoseLock);
    if (g_hasGameplayPose) {
        restoreT   = g_lastGameplayTransform;
        restoreFov = g_lastGameplayFovDeg;
        hasRestore = true;
    }
    ReleaseSRWLockShared(&g_gameplayPoseLock);
    if (hasRestore && fb::IsFiniteLinearTransform(restoreT) && restoreT.trans.lengthSq() > 1e-6f &&
        std::isfinite(restoreFov) && restoreFov > 0.1f && restoreFov < 179.0f) {
        self->setTransform(restoreT);
        self->setFov(restoreFov);
    }
}

void __fastcall Hook_CinebotCamera_PostFrameUpdate(CinebotCameraNative* self, const fb::CameraUpdateInfo& info) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (!self) {
        return;
    }
    auto stPtr = s_cameraStates->FindShared(self);
    if (!stPtr) {
        s_cameraStates->WithOrCreateMut(self, [](CinebotInterpState&) {});
        stPtr = s_cameraStates->FindShared(self);
        if (!stPtr) {
            return;
        }
    }
    CinebotInterpState& st = *stPtr;

    // Sync any Photo Mode exit discontinuity immediately so returning to gameplay never
    // interpolates from the Photo Mode pose or leaves a 1-frame stale Photo Mode frame.
    SyncPhotoModeExitDiscontinuity(self, st);

    // ClientCameraView::postFrameUpdate (0x1402C8710) sets info.isDebugUpdate == true for background
    // (inactive) cameras in ClientCameraView+0xE0 (e.g. CinebotCamera while a Timeline CameraTrackBase
    // cutscene holds activeCameraPtr +0x130). Never hijack Photo Mode or overwrite live gameplay pose
    // telemetry from a background camera!
    const bool isBackgroundCamera = info.isDebugUpdate;

    // Photo Mode camera override runs every render frame EVEN WHILE engine::IsSimulationPaused() is true.
    if (!isBackgroundCamera) {
        if (const PhotoModeCameraCallback pmCb = g_photoModeCallback.load(std::memory_order_acquire)) {
            fb::LinearTransform lastT = self->getTransform();
            float lastFov             = self->getFov();
            AcquireSRWLockShared(&g_gameplayPoseLock);
            if (g_hasGameplayPose) {
                lastT   = g_lastGameplayTransform;
                lastFov = g_lastGameplayFovDeg;
            }
            ReleaseSRWLockShared(&g_gameplayPoseLock);

            const float renderDt = ComputePhotoModeRenderDeltaSec();
            PhotoModeCameraOverride overridePose{};
            if (pmCb(lastT, lastFov, renderDt, overridePose)) {
                if (!st.hasSavedPhotoModeProps) {
                    float origNear = 0.0f;
                    float origDof  = 0.0f;
                    (void)ReadCameraFloatFieldSeh(self, kOffCinebotNearPlaneOverride, origNear);
                    (void)ReadCameraFloatFieldSeh(self, kOffCameraDofFocusDistance, origDof);
                    st.savedPhotoModeNearPlaneOverride = origNear;
                    st.savedPhotoModeDofFocusDistance  = origDof;
                    st.hasSavedPhotoModeProps          = true;
                }
                if (overridePose.transform.trans.lengthSq() > 1e-6f &&
                    fb::IsFiniteLinearTransform(overridePose.transform)) {
                    self->setTransform(overridePose.transform);
                }
                if (std::isfinite(overridePose.fovDegrees) &&
                    overridePose.fovDegrees > 0.05f && overridePose.fovDegrees < 179.0f) {
                    self->setFov(overridePose.fovDegrees);
                }
                if (std::isfinite(overridePose.dofFocusDistance) && overridePose.dofFocusDistance > 0.0f) {
                    WriteCameraDofFocusDistanceSeh(self, overridePose.dofFocusDistance);
                }
                if (std::isfinite(overridePose.nearPlane) && overridePose.nearPlane > 0.0f) {
                    self->setNearPlaneOverride(overridePose.nearPlane);
                    g_activePhotoModeNearPlane.store(overridePose.nearPlane, std::memory_order_release);
                } else {
                    g_activePhotoModeNearPlane.store(0.0f, std::memory_order_release);
                }
                return;
            }
        }
    }

    RestorePhotoModeCameraProps(self, st);
    SyncPhotoModeExitDiscontinuity(self, st);
    if (!isBackgroundCamera) {
        g_activePhotoModeNearPlane.store(0.0f, std::memory_order_release);
        g_pmLastFrameQpc.store(0, std::memory_order_relaxed);
    }

    fb::Vec3 pubFocusWorld{};
    float    pubFocusDist         = -1.0f;
    bool     hasPubFocus          = false;
    bool     hasPubShotState      = false;
    bool     pubIsExternalDriving = st.currentIsExternalDriving;
    if (st.useFrameInterpolation) {
        // While simulation is paused, Client::calcInterpolationFactor hardcodes
        // interpolationFactor = 1.0f while Pass 3 (VehicleInterpolation) stays frozen
        // at t_pre_pause. Keep m_transform and m_fov frozen at t_pre_pause so the
        // camera never jumps forward onto the vehicle rear decklid.
        if (ru::engine::IsSimulationPaused()) {
            if (!st.hasValidShot && *g_postFrameUpdateHook) {
                g_postFrameUpdateHook->call<void, CinebotCameraNative*, const fb::CameraUpdateInfo&>(self, info);
            }
            return;
        }

        // If activated or reset after PostSimUpdate already ran on this frame, step once so
        // m_transform never remains at world origin (0, 0, 0) before the next 30 Hz sim tick.
        if (!st.hasValidShot && *g_postFrameUpdateHook) {
            g_postFrameUpdateHook->call<void, CinebotCameraNative*, const fb::CameraUpdateInfo&>(self, info);
        }

        if (st.hasValidShot) {
            const float rawFactor = std::isfinite(info.interpolationFactor) ? info.interpolationFactor : 1.0f;
            const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
            const fb::Vec3 interpPos = LerpVec3(st.prevPosition, st.currentPosition, t);
            const fb::Quat interpRot = fb::slerp(st.prevOrientation, st.currentOrientation, t);
            const fb::LinearTransform interpTransform(interpRot, interpPos);
            const float interpFov = fb::lerp(st.prevFov, st.currentFov, t);
            if (fb::IsFiniteLinearTransform(interpTransform)) {
                self->setTransform(interpTransform);
            }
            if (std::isfinite(interpFov) && interpFov > 0.1f && interpFov < 179.0f) {
                self->setFov(interpFov);
            }
            if (!isBackgroundCamera) {
                hasPubShotState      = true;
                pubIsExternalDriving = st.currentIsExternalDriving;
                if (st.currentHasFocusPos && fb::IsFiniteVec3(st.currentFocusPos)) {
                    pubFocusWorld = (st.prevHasFocusPos && fb::IsFiniteVec3(st.prevFocusPos))
                        ? LerpVec3(st.prevFocusPos, st.currentFocusPos, t)
                        : st.currentFocusPos;
                    const float distSq = DistanceSqVec3(pubFocusWorld, interpPos);
                    if (std::isfinite(distSq) && distSq > 1e-4f) {
                        pubFocusDist = std::sqrt(distSq);
                        hasPubFocus  = true;
                    }
                }
                if (hasPubFocus) {
                    g_lastCinebotTargetDist.store(pubFocusDist, std::memory_order_release);
                } else if (std::isfinite(st.currentTargetDist) && st.currentTargetDist > 0.0f) {
                    const float pubTargetDist = (std::isfinite(st.prevTargetDist) && st.prevTargetDist > 0.0f)
                        ? fb::lerp(st.prevTargetDist, st.currentTargetDist, t)
                        : st.currentTargetDist;
                    if (std::isfinite(pubTargetDist) && pubTargetDist > 0.0f) {
                        g_lastCinebotTargetDist.store(pubTargetDist, std::memory_order_release);
                    }
                } else {
                    g_lastCinebotTargetDist.store(-1.0f, std::memory_order_release);
                }
            }
        }
    } else {
        if (*g_postFrameUpdateHook) {
            g_postFrameUpdateHook->call<void, CinebotCameraNative*, const fb::CameraUpdateInfo&>(self, info);
        }
        if (!isBackgroundCamera) {
            hasPubShotState      = st.hasValidShot;
            pubIsExternalDriving = st.currentIsExternalDriving;
            if (st.currentHasFocusPos && fb::IsFiniteVec3(st.currentFocusPos)) {
                pubFocusWorld = st.currentFocusPos;
                const float distSq = DistanceSqVec3(pubFocusWorld, st.currentPosition);
                if (std::isfinite(distSq) && distSq > 1e-4f) {
                    pubFocusDist = std::sqrt(distSq);
                    hasPubFocus  = true;
                    g_lastCinebotTargetDist.store(pubFocusDist, std::memory_order_release);
                }
            } else if (std::isfinite(st.currentTargetDist) && st.currentTargetDist > 0.0f) {
                g_lastCinebotTargetDist.store(st.currentTargetDist, std::memory_order_release);
            } else if (hasPubShotState) {
                g_lastCinebotTargetDist.store(-1.0f, std::memory_order_release);
            }
        }
    }

    if (isBackgroundCamera) {
        return;
    }

    // Snapshot latest valid gameplay camera pose & 3D Cinebot target point in a single lock acquisition.
    const fb::LinearTransform liveT = self->getTransform();
    const float liveFov             = self->getFov();
    const bool validLivePose =
        liveT.trans.lengthSq() > 1e-6f && fb::IsFiniteLinearTransform(liveT) &&
        std::isfinite(liveFov) && liveFov > 1.0f && liveFov < 179.0f;
    if (validLivePose || hasPubFocus || hasPubShotState) {
        AcquireSRWLockExclusive(&g_gameplayPoseLock);
        if (validLivePose) {
            g_lastGameplayTransform = liveT;
            g_lastGameplayFovDeg    = liveFov;
            g_hasGameplayPose       = true;
        }
        if (hasPubFocus) {
            g_lastCinebotFocusWorld        = pubFocusWorld;
            g_lastCinebotFocusDist         = pubFocusDist;
            g_hasCinebotFocus              = true;
            g_lastCinebotIsExternalDriving = pubIsExternalDriving;
        } else if (hasPubShotState) {
            g_hasCinebotFocus              = false;
            g_lastCinebotFocusDist         = -1.0f;
            g_lastCinebotIsExternalDriving = pubIsExternalDriving;
        }
        ReleaseSRWLockExclusive(&g_gameplayPoseLock);
    }
}

void __fastcall Hook_CinebotCamera_CommitShot(CinebotCameraNative* self, const fb::CinebotCameraShot& shot) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    if (!self || !shot.valid) {
        return;
    }

    auto stPtr = s_cameraStates->FindShared(self);
    if (!stPtr) {
        s_cameraStates->WithOrCreateMut(self, [](CinebotInterpState&) {});
        stPtr = s_cameraStates->FindShared(self);
        if (!stPtr) {
            return;
        }
    }
    CinebotInterpState& st = *stPtr;

    const uint64_t exitGen = g_photoModeExitGen.load(std::memory_order_acquire);
    if (st.seenPhotoModeExitGen != exitGen) {
        // Mark discontinuity & drop any saved override flag before CommitShot writes shot.nearPlane;
        // leave st.seenPhotoModeExitGen for PostFrameUpdate so exit pose sync always runs there.
        MarkCameraDiscontinuity(st);
        st.hasSavedPhotoModeProps = false;
    }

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
    const bool finitePose = fb::IsFiniteLinearTransform(newT) &&
                            std::isfinite(newRot.vec.x) && std::isfinite(newRot.vec.y) &&
                            std::isfinite(newRot.vec.z) && std::isfinite(newRot.vec.w) &&
                            std::isfinite(shot.fov);
    if (!finitePose) {
        return;
    }

    // Detect 0-tick BlendTime==0 camera cuts (<20 m apart, e.g. Hideout / takedown cuts):
    // a new CinebotTransitionInstance* reached completed state (!isTransitioning) on its very first tick.
    const void* curTrans = nullptr;
    bool isTransitioning = false;
    const bool hasCutInfo = ReadCinebotCutInfoSeh(self, curTrans, isTransitioning);
    const bool isZeroTickCut =
        hasCutInfo && (curTrans != nullptr) && (curTrans != st.prevTransition) && !isTransitioning;
    st.prevTransition = curTrans;

    // Snap history on initial shot, explicit camera cut / reset / activate, 0-tick cut, >20 m jump,
    // or >120 deg single-tick orientation snap (e.g. Look Back press/release in
    // ExternalDrivingControllerEntity::updateLookBack @ 0x140113760, where Look Left/Right pans
    // smoothly at <= 9.0 rad/s while Look Back snaps yaw ~180 deg in 1 sim tick without cameraCut).
    constexpr float kTeleportThresholdSq = 400.0f;
    constexpr float kOrientationSnapDotThreshold = 0.5f;
    const bool isHardCut =
        !st.hasValidShot ||
        st.cameraCut ||
        isZeroTickCut ||
        (DistanceSqVec3(newT.trans, st.currentPosition) > kTeleportThresholdSq);
    const bool isOrientationSnap =
        st.hasValidShot &&
        !isHardCut &&
        (std::fabs(fb::dot(st.currentOrientation, newRot)) < kOrientationSnapDotThreshold);
    const bool isDiscontinuous = isHardCut || isOrientationSnap;

    // Every Cinebot composer (FixedTarget, ScreenSpace, Locator, WorldSpace, Targeting) and
    // ExternalDrivingControllerEntity writes shot.target (+0x10). CinebotCameraShot::reset
    // (0x1400F8600) initializes shot.focus (+0x20) to (0, 0, 1) and NO composer writes it;
    // only ExternalDrivingControllerEntity (0x140110000) copies shot.target into shot.focus,
    // writes vehicle-anchored shot.safeTarget (+0x90, invariant to Look Back yaw), and sets
    // shot.safeTargetValid (+0xA0) = 1. Reading shot.target avoids the (0, 0, 1) reset sentinel
    // while allowing (0, 0, 0) for Hideout Garage's showcase car.
    const float shotTargetDistSq = DistanceSqVec3(shot.target, shot.position);
    const bool  shotHasFocusPos =
        fb::IsFiniteVec3(shot.target) && std::isfinite(shotTargetDistSq) && shotTargetDistSq > 0.25f;
    const fb::Vec3 shotFocusPos = shotHasFocusPos ? shot.target : fb::Vec3{};
    const float    shotTargetDist = (std::isfinite(shotTargetDistSq) && shotTargetDistSq > 1e-6f)
        ? std::sqrt(shotTargetDistSq)
        : 0.0f;
    const bool shotHasSafeTarget = shot.safeTargetValid && fb::IsFiniteVec3(shot.safeTarget);

    // On a pure orientation snap (Look Back press/release) attached to a moving vehicle, freezing
    // prevPosition = newT.trans parks the camera at CamPos[N] (t = 1.0) for an entire 33.3 ms sim
    // tick while VehicleInterpolation moves the car from CarPos[N-1] to CarPos[N] (2.8-3.7 m at
    // 300-400 km/h), making the camera visibly slide backward relative to the car. Shift prevPosition
    // backward by the vehicle anchor's 1-tick displacement (shot.safeTarget - prevSafeTarget) while
    // keeping orientation snapped so the flipped camera moves in lockstep with the car.
    const bool preserveTargetVelocity =
        isOrientationSnap &&
        shotHasSafeTarget &&
        st.hasSafeTarget &&
        (DistanceSqVec3(shot.safeTarget, st.currentSafeTarget) <= kTeleportThresholdSq);

    fb::LinearTransform immediateTransform = newT;
    if (preserveTargetVelocity) {
        const fb::Vec3 targetDelta(
            shot.safeTarget.x - st.currentSafeTarget.x,
            shot.safeTarget.y - st.currentSafeTarget.y,
            shot.safeTarget.z - st.currentSafeTarget.z);
        const fb::Vec3 shiftedPrevPos(
            newT.trans.x - targetDelta.x,
            newT.trans.y - targetDelta.y,
            newT.trans.z - targetDelta.z);
        const fb::Vec3 shiftedPrevFocus = shotHasFocusPos
            ? fb::Vec3(
                  shotFocusPos.x - targetDelta.x,
                  shotFocusPos.y - targetDelta.y,
                  shotFocusPos.z - targetDelta.z)
            : shotFocusPos;

        st.prevPosition = shiftedPrevPos;
        st.currentPosition = newT.trans;
        st.prevFocusPos = shiftedPrevFocus;
        st.currentFocusPos = shotFocusPos;
        st.prevHasFocusPos = shotHasFocusPos;
        st.currentHasFocusPos = shotHasFocusPos;
        st.currentSafeTarget = shot.safeTarget;
        st.hasSafeTarget = true;
        st.currentIsExternalDriving = shot.safeTargetValid;
        st.prevOrientation = newRot;
        st.currentOrientation = newRot;
        st.prevFov = shot.fov;
        st.currentFov = shot.fov;
        st.prevTargetDist = shotTargetDist;
        st.currentTargetDist = shotTargetDist;
        st.cameraCut = false;
        st.hasValidShot = true;
        if (st.useFrameInterpolation) {
            immediateTransform.trans = shiftedPrevPos;
        }
    } else if (isDiscontinuous) {
        st.prevPosition = newT.trans;
        st.currentPosition = newT.trans;
        st.prevFocusPos = shotFocusPos;
        st.currentFocusPos = shotFocusPos;
        st.prevHasFocusPos = shotHasFocusPos;
        st.currentHasFocusPos = shotHasFocusPos;
        st.currentSafeTarget = shotHasSafeTarget ? shot.safeTarget : fb::Vec3{};
        st.hasSafeTarget = shotHasSafeTarget;
        st.currentIsExternalDriving = shot.safeTargetValid;
        st.prevOrientation = newRot;
        st.currentOrientation = newRot;
        st.prevFov = shot.fov;
        st.currentFov = shot.fov;
        st.prevTargetDist = shotTargetDist;
        st.currentTargetDist = shotTargetDist;
        st.cameraCut = false;
        st.hasValidShot = true;
    } else {
        st.prevPosition = st.currentPosition;
        st.currentPosition = newT.trans;
        st.prevFocusPos = st.currentFocusPos;
        st.currentFocusPos = shotFocusPos;
        st.prevHasFocusPos = st.currentHasFocusPos;
        st.currentHasFocusPos = shotHasFocusPos;
        st.currentSafeTarget = shotHasSafeTarget ? shot.safeTarget : fb::Vec3{};
        st.hasSafeTarget = shotHasSafeTarget;
        st.currentIsExternalDriving = shot.safeTargetValid;
        st.prevOrientation = st.currentOrientation;
        st.currentOrientation = newRot;
        st.prevFov = st.currentFov;
        st.currentFov = shot.fov;
        st.prevTargetDist = st.currentTargetDist;
        st.currentTargetDist = shotTargetDist;
    }

    // Only commit immediateTransform & shot.fov immediately onto the native camera when frame
    // interpolation is inactive or on a discontinuous cut / activation / reset (e.g. after
    // CinebotCamera::resetState @ 0x1400F8530 sets m_transform to world origin). During continuous
    // 30 Hz PostSimUpdate (0x14028102B), writing the un-interpolated t = 1.0 future shot onto
    // m_transform poisons activeCamera->getTransform() before UpdatePass_PostFrame (0x140281B85:
    // ClientUIScreenEffectEntity::update, ClientUIVehicleDisplayEntity, and UISystem projection)
    // runs ahead of ClientCameraViewManager::postFrameUpdate (0x140281C46), causing 30 Hz
    // m_cameraAngularVelocityZ / car-attached HUD sawtooth vibration during drifts.
    if (!st.useFrameInterpolation || isDiscontinuous) {
        self->setTransform(immediateTransform);
        self->setFov(shot.fov);
    }
    self->setViewportOffset(shot.viewPortOffset);
    self->setNearPlaneOverride(shot.nearPlane);
    self->setFarPlaneOverride(shot.farPlane);
    if (fb::ICinebotDirector* director = self->getDirector()) {
        director->setTimeScale(shot.timeScale);
    }
}

bool InstallVerifiedSafetyHook(
    uintptr_t targetAddr,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    const uint8_t* expectedProlog16 = nullptr,
    uintptr_t expectedEnd = 0) {
    const uintptr_t expectedMinEnd = (expectedEnd != 0) ? expectedEnd : targetAddr;
    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            targetAddr, expectedMinEnd, expectedProlog16, expectedProlog16 ? 16 : 0, label, expectedEnd != 0)) {
        return false;
    }

    auto res = SafetyHookInline::create(
        reinterpret_cast<void*>(targetAddr),
        detour,
        SafetyHookInline::StartDisabled);
    if (!res) {
        ru::log::Error("CameraInterpolation: SafetyHookInline failed for %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    outHook = std::move(*res);
    if (!outHook->enable()) {
        outHook->reset();
        ru::log::Error("CameraInterpolation: enable failed for %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    return true;
}

void OnBouncePitchAlphaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Clamp landing-bounce alpha = lerp(0.05, 1.0, t) * (dt * 60.0) <= 1.0f so 30 Hz
    // PostSimUpdate never produces alpha = 1.98 and negative (1 - alpha) overshoot.
    const float alpha = ctx.xmm0.f32[0];
    if (std::isfinite(alpha)) {
        ctx.xmm0.f32[0] = (std::clamp)(alpha, 0.0f, 1.0f);
    }
}

void OnImpactShakeDecayMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Clamp decay = 1.0 - dt * DropOffFactor * 60.0 >= 0.0f so DropOffFactor > 0.505 never
    // flips impact shake intensity negative at 30 Hz.
    const float decay = ctx.xmm7.f32[0];
    if (std::isfinite(decay)) {
        ctx.xmm7.f32[0] = (std::clamp)(decay, 0.0f, 1.0f);
    }
}

void OnHighSpeedShakeClampMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Fix vanilla missing negation at 0x140106E3A: clamp(target - walk, +0.07f, +0.07f)
    // permanently drifted high-speed pitch upward. Clamp symmetrically to [-limit, +limit].
    const float limit = std::isfinite(ctx.xmm6.f32[0]) ? std::fabs(ctx.xmm6.f32[0]) : 0.07f;
    const float delta = ctx.xmm1.f32[0] - ctx.xmm2.f32[0];
    ctx.xmm6.f32[0]   = std::isfinite(delta) ? (std::clamp)(delta, -limit, limit) : 0.0f;
    ctx.rip           = kAddrHighSpeedShakeClampResume;
}

void OnWobbleShakeVelZMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Persist Z wobble velocity (+0x24) alongside X (+0x1C) and Y (+0x20) before shufps clears lane 2.
    (void)ru::seh::WriteFieldSafeNoProtect<float>(ctx.rsi + 0x24ULL, ctx.xmm9.f32[2]);
}

void OnWobbleShakePosZMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Persist Z wobble position (+0x18) alongside X (+0x10) and Y (+0x14) before white-noise addps.
    (void)ru::seh::WriteFieldSafeNoProtect<float>(ctx.rsi + 0x18ULL, ctx.xmm11.f32[2]);
}

void OnGameplayShakeSignVelMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // Fix vanilla sign_vel = (vel > 0) ? 1.0f : 0.0f at 0x1401078EB so OutwardsDamping (+0x18)
    // triggers symmetrically when pos < 0 && vel < 0.
    if (ctx.xmm2.f32[0] == 0.0f) {
        ctx.xmm2.f32[0] = -1.0f;
    }
}

void OnTorusTransposerDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    float realDt = 0.0f;
    if (ctx.rdi != 0ULL &&
        ru::seh::SafeReadF32(ctx.rdi + 0x10ULL, realDt) &&
        std::isfinite(realDt)) {
        // [rdi+0x10] is Cinebot's active mode dt (already honors IsRealTime); cap at 1/30 s
        // to preserve updateTargetTransform's dt > 1/30 s pre-lerp split.
        ctx.xmm2.f32[0] = (std::clamp)(realDt, 0.0f, 1.0f / 30.0f);
    }
}

void OnExtDriveAlphaClampMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    const float alpha = ctx.xmm0.f32[0];
    ctx.xmm0.f32[0]   = std::isfinite(alpha) ? (std::clamp)(alpha, 0.0f, 1.0f) : 0.0f;
}

void OnExtDriveSpringClampMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    float pos = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rbx + 0x2E8ULL, pos)) {
        return;
    }
    ctx.xmm1.f32[0] = std::isfinite(pos) ? (std::clamp)(pos, -8.0f, 8.0f) : 0.0f;
    ctx.rip         = kAddrExtDriveSpringClampResume;
}

void OnExtDriveCollDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-01: Collision impulse is a discrete event; pin GameTime::getDeltaTime() return to 1/30f
    // so applyCollisionKick's double-dt factor stays bit-exact at 30 Hz 1.0x without slow-mo
    // collapse (0.01x) or 200ms hitch whip (36x).
    ctx.xmm0.f32[0] = 1.0f / 30.0f;
}

void OnExtDriveBrakeDiveMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-02 Site A: replace dt * 60.0f with constant 2.0f (exact 30 Hz 1.0x parity).
    ctx.xmm0.f32[0] *= 2.0f;
    ctx.rip          = kAddrExtDriveBrakeResume;
}

void OnExtDriveGradSmoothMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-02 Site B: replace quadratic 360 * dt^2 (inverts on hitches > 52.7 ms, freezes 100x in
    // slow-mo) with exact exponential 1 - 0.60^(dt * 30) when active (xmm3 > 0). Exact 0.40 at 30 Hz.
    const float cur = ctx.xmm3.f32[0];
    if (std::isfinite(cur) && cur > 0.0f) {
        const float dt30 = std::isfinite(ctx.xmm13.f32[0]) ? (ctx.xmm13.f32[0] * 0.5f) : 1.0f;
        ctx.xmm3.f32[0]  = 1.0f - std::pow(0.60f, (std::clamp)(dt30, 0.0f, 4.0f));
    } else {
        ctx.xmm3.f32[0] = 0.0f;
    }
    ctx.rip = kAddrExtDriveGradResume;
}

void OnExtDriveBounceTargetMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-02 Site C: replace dt * 60.0f with constant 2.0f (exact 30 Hz 1.0x parity).
    ctx.xmm0.f32[0] *= 2.0f;
    ctx.rip          = kAddrExtDriveBounceTargetResume;
}

void OnGameplayShakeEpsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-03: lower 0.001f skip guard to 1e-6f so deep slow-mo never freezes 6-DOF camera shake.
    ctx.xmm8.f32[0] = 1e-6f;
    ctx.rip         = kAddrGameplayShakeEpsResume;
}

void OnGameplayShakeLoopSubDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-03: re-clamp substep dt = min(remDt, 1/60f) per loop iteration so partial frames never overshoot.
    const float rem = ctx.xmm7.f32[0];
    if (std::isfinite(rem) && rem > 0.0f) {
        ctx.xmm6.f32[0] = (std::min)(rem, 1.0f / 60.0f);
    }
}

void OnExtDriveLerp72Mid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-11: clamp dt * 7.2f to [0, 1] to prevent inversion on hitches > 139 ms.
    const float a = ctx.xmm4.f32[0];
    ctx.xmm4.f32[0] = std::isfinite(a) ? (std::clamp)(a, 0.0f, 1.0f) : 0.0f;
}

void OnExtDriveLerp60Mid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-11: clamp dt * 6.0f to [0, 1] to prevent inversion on hitches > 167 ms.
    const float a = ctx.xmm7.f32[0];
    ctx.xmm7.f32[0] = std::isfinite(a) ? (std::clamp)(a, 0.0f, 1.0f) : 0.0f;
}

void OnFpsCamDivGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-13: runs right after `divss xmm6, [rdx]` at 8B 0x1402C8A8C (`movdqa [rbx+0xe0], xmm0`)
    // with zero ctx.rip skip; zero xmm6 if div-by-zero produced NaN/Inf or |dt| <= 1e-6f.
    float dt = 0.0f;
    if (!std::isfinite(ctx.xmm6.f32[0]) ||
        !ru::seh::SafeReadF32(ctx.rdx, dt) || !std::isfinite(dt) || std::fabs(dt) <= 1e-6f) {
        ctx.xmm6.f32[0] = 0.0f;
    }
}

void OnCinebotDamperDivGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-13: guard CinebotDamperEntity `divss xmm11, xmm8` against zero dt when paused.
    const float dt = ctx.xmm8.f32[0];
    if (!std::isfinite(dt) || std::fabs(dt) <= 1e-6f) {
        ctx.xmm11.f32[0] = 0.0f;
        ctx.rip          = kAddrCinebotDamperDivResume;
    }
}

void OnCamFovDivGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    float dur = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rcx + 0x28ULL, dur) || !std::isfinite(dur) || dur < 1e-6f) {
        ctx.xmm0.f32[0] = ctx.xmm6.f32[0];
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(ctx.rcx + 0x80ULL, 1u);
        ctx.rip = kAddrCamFovDivSkip;
    }
}

void OnCamCloudClampMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-14: fix vanilla 33.0f seconds clamp typo to 0.033f seconds (33 ms).
    // SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
    constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);
    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    const float dt          = ctx.xmm1.f32[0];
    const float clampedDt   = (std::isfinite(dt) && dt < 0.033f) ? dt : 0.033f;
    (void)ru::seh::WriteFieldSafeNoProtect<float>(origRsp + 0x30ULL, dt);
    (void)ru::seh::WriteFieldSafeNoProtect<float>(origRsp + 0x34ULL, clampedDt);
    ctx.rip = kAddrCamCloudClampResume;
}

template <uintptr_t ResumeAddr>
void OnTorusSpringAlphaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCameraHookCalls);
    // CAM-16: replace linear `w * dt * 30` with exact exponential `1 - (1 - w)^(dt * 30)`.
    // Exact w at 30 Hz 1.0x; eliminates 2.44x slow-mo torus spring lag.
    const float w  = ctx.xmm9.f32[0];
    const float dt = ctx.xmm6.f32[0];
    if (!std::isfinite(w) || !std::isfinite(dt) || dt <= 0.0f || w <= 0.0f) {
        ctx.xmm9.f32[0] = 0.0f;
    } else if (w >= 1.0f) {
        ctx.xmm9.f32[0] = 1.0f;
    } else {
        ctx.xmm9.f32[0] = 1.0f - std::pow(1.0f - w, (std::clamp)(dt * 30.0f, 0.0f, 4.0f));
    }
    ctx.rip = ResumeAddr;
}

void InstallCameraShakeFixes() {
    static constexpr uint8_t kSigBouncePitchAlpha[8] = {
        0x0F, 0x58, 0xD4,                   // addps xmm2, xmm4
        0xF3, 0x44, 0x0F, 0x5C, 0xC8,       // subss xmm9, xmm0
    };
    static constexpr uint8_t kSigImpactShakeDecay[8] = {
        0xF3, 0x0F, 0x59, 0xB9, 0x58, 0x03, 0x00, 0x00, // mulss xmm7, dword ptr [rcx + 0x358]
    };
    static constexpr uint8_t kSigHighSpeedShakeClamp[9] = {
        0xF3, 0x0F, 0x5C, 0xCA,             // subss xmm1, xmm2
        0x0F, 0x2F, 0xF1,                   // comiss xmm6, xmm1
        0x76, 0x03,                         // jbe +3
    };
    static constexpr uint8_t kSigWobbleVelZ[10] = {
        0xF3, 0x44, 0x0F, 0x11, 0x4E, 0x1C, // movss dword ptr [rsi + 0x1c], xmm9
        0x41, 0x0F, 0x59, 0xC1,             // mulps xmm0, xmm9
    };
    static constexpr uint8_t kSigWobblePosZ[10] = {
        0xF3, 0x44, 0x0F, 0x11, 0x5E, 0x10, // movss dword ptr [rsi + 0x10], xmm11
        0x41, 0x0F, 0x28, 0xC3,             // movaps xmm0, xmm11
    };
    static constexpr uint8_t kSigGameplayShakeSignVel[8] = {
        0xF2, 0x0F, 0x10, 0x2D, 0x8A, 0xF2, 0x2D, 0x01, // movsd xmm5, [rip + 0x12df28a]
    };
    static constexpr uint8_t kSigTorusTransposerDt[8] = {
        0x48, 0x8D, 0x54, 0x24, 0x20,                   // lea rdx, [rsp + 0x20]
        0x48, 0x8B, 0xCB,                               // mov rcx, rbx
    };
    static constexpr uint8_t kSigExtDriveLerp[16] = {
        0xF3, 0x0F, 0x59, 0xF0, 0xF3, 0x0F, 0x5C, 0xC8,
        0x41, 0x0F, 0x28, 0xC1, 0xF3, 0x0F, 0x59, 0x8B,
    };
    static constexpr uint8_t kSigExtDriveSpringClamp[16] = {
        0xF3, 0x0F, 0x10, 0x93, 0xE8, 0x02, 0x00, 0x00,
        0x41, 0x0F, 0x28, 0xC1, 0xF3, 0x0F, 0x59, 0x05,
    };
    static constexpr uint8_t kSigExtDriveFovLerp[18] = {
        0xF3, 0x44, 0x0F, 0x5C, 0xC0, 0xF3, 0x0F, 0x59,
        0xC4, 0xF3, 0x44, 0x0F, 0x59, 0x83, 0x30, 0x03,
        0x00, 0x00,
    };
    static constexpr uint8_t kSigExtDriveCollDt[8] = {
        0x44, 0x0F, 0x28, 0xE8,                         // movaps xmm13, xmm0
        0x44, 0x0F, 0x28, 0xF0,                         // movaps xmm14, xmm0
    };
    static constexpr uint8_t kSigExtDriveBrakeDive[5] = {
        0xF3, 0x41, 0x0F, 0x59, 0xC5,                   // mulss xmm0, xmm13
    };
    static constexpr uint8_t kSigExtDriveGradSmooth[5] = {
        0xF3, 0x41, 0x0F, 0x59, 0xDD,                   // mulss xmm3, xmm13
    };
    static constexpr uint8_t kSigExtDriveBounceTarget[5] = {
        0xF3, 0x41, 0x0F, 0x59, 0xC5,                   // mulss xmm0, xmm13
    };
    static constexpr uint8_t kSigGameplayShakeEps[9] = {
        0xF3, 0x44, 0x0F, 0x10, 0x05, 0x2D, 0x67, 0x2C, 0x01, // movss xmm8, [0x1413CDC84]
    };
    static constexpr uint8_t kSigGameplayShakeLoop[7] = {
        0x48, 0x8D, 0x9D, 0x80, 0x00, 0x00, 0x00,       // lea rbx, [rbp + 0x80]
    };
    static constexpr uint8_t kSigExtDriveLerp72[7] = {
        0x0F, 0x28, 0xD9,                               // movaps xmm3, xmm1
        0x41, 0x0F, 0x28, 0xD5,                         // movaps xmm2, xmm13
    };
    static constexpr uint8_t kSigExtDriveLerp60[12] = {
        0xF3, 0x0F, 0x5C, 0xF7,                         // subss xmm6, xmm7
        0xF3, 0x0F, 0x59, 0x3D, 0xB7, 0xA8, 0x2B, 0x01, // mulss xmm7, [0x1413CDC98]
    };
    static constexpr uint8_t kSigFpsCamDiv[8] = {
        0x66, 0x0F, 0x7F, 0x83, 0xE0, 0x00, 0x00, 0x00, // movdqa [rbx + 0xe0], xmm0
    };
    static constexpr uint8_t kSigCinebotDamperDiv[5] = {
        0xF3, 0x45, 0x0F, 0x5E, 0xD8,                   // divss xmm11, xmm8
    };
    static constexpr uint8_t kSigCamFovDiv[12] = {
        0xF3, 0x0F, 0x5E, 0x41, 0x28, 0x0F, 0x2F, 0xC6, 0x76, 0x0C, 0x0F, 0x28,
    };
    static constexpr uint8_t kSigCamCloudClamp[9] = {
        0x0F, 0x2F, 0xC1,                               // comiss xmm0, xmm1
        0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x30,             // movss [rsp + 0x30], xmm1
    };
    static constexpr uint8_t kSigTorusSpring1[14] = {
        0xF3, 0x44, 0x0F, 0x59, 0xCE,                   // mulss xmm9, xmm6
        0xF3, 0x44, 0x0F, 0x59, 0x0D, 0xD4, 0x30, 0x2E, 0x01, // mulss xmm9, [0x1413CDCC8]
    };
    static constexpr uint8_t kSigTorusSpring2[14] = {
        0xF3, 0x44, 0x0F, 0x59, 0xCE,                   // mulss xmm9, xmm6
        0xF3, 0x44, 0x0F, 0x59, 0x0D, 0x79, 0x30, 0x2E, 0x01, // mulss xmm9, [0x1413CDCC8]
    };

    auto installOne = [](
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t site,
        uintptr_t pdataStart,
        uintptr_t pdataEnd,
        const uint8_t* sig,
        size_t sigLen,
        safetyhook::MidHookFn fn,
        const char* label) -> bool {
        if (!ru::hooks::VerifyFunctionPdataContaining(site, pdataStart, pdataEnd, label, true)) {
            return false;
        }
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCameraHookCalls, 200);
        if (!tx.AddMidVerified(slot, site, sig, sigLen, fn, label)) {
            return false;
        }
        tx.Commit();
        return true;
    };

    const bool bounceOk = installOne(
        g_bouncePitchClampHook, kAddrBouncePitchAlphaSite, kAddrBouncePitchChunkStart, kAddrBouncePitchChunkEnd,
        kSigBouncePitchAlpha, sizeof(kSigBouncePitchAlpha), &OnBouncePitchAlphaMid, "updatePitchAndGradient bounce clamp");
    const bool impactOk = installOne(
        g_impactShakeClampHook, kAddrImpactShakeDecaySite, kAddrImpactShakeStart, kAddrImpactShakeEnd,
        kSigImpactShakeDecay, sizeof(kSigImpactShakeDecay), &OnImpactShakeDecayMid, "applyImpactShake decay clamp");
    const bool hsOk = installOne(
        g_highSpeedShakeClampHook, kAddrHighSpeedShakeClampSite, kAddrHighSpeedShakeChunkStart, kAddrHighSpeedShakeChunkEnd,
        kSigHighSpeedShakeClamp, sizeof(kSigHighSpeedShakeClamp), &OnHighSpeedShakeClampMid, "HighSpeedCameraShake clamp");
    bool wobbleOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrWobbleShakeVelZSite, kAddrWobbleShakeStart, kAddrWobbleShakeEnd, "CameraWobbleShake::update", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCameraHookCalls, 200);
        if (tx.AddMidVerified(g_wobbleShakeVelZHook, kAddrWobbleShakeVelZSite, kSigWobbleVelZ, sizeof(kSigWobbleVelZ), &OnWobbleShakeVelZMid, "CameraWobbleShake velZ") &&
            tx.AddMidVerified(g_wobbleShakePosZHook, kAddrWobbleShakePosZSite, kSigWobblePosZ, sizeof(kSigWobblePosZ), &OnWobbleShakePosZMid, "CameraWobbleShake posZ")) {
            tx.Commit();
            wobbleOk = true;
        } else {
            tx.Rollback();
        }
    }
    const bool gameplayOk = installOne(
        g_gameplayShakeSignVelHook, kAddrGameplayShakeSignVelSite, kAddrGameplayShakeStepStart, kAddrGameplayShakeStepEnd,
        kSigGameplayShakeSignVel, sizeof(kSigGameplayShakeSignVel), &OnGameplayShakeSignVelMid, "CameraGameplayShake sign_vel");
    const bool torusOk = installOne(
        g_torusTransposerDtHook, kAddrTorusTransposerDtSite, kAddrTorusTransposerStart, kAddrTorusTransposerEnd,
        kSigTorusTransposerDt, sizeof(kSigTorusTransposerDt), &OnTorusTransposerDtMid, "TorusTransposerEntity dt");
    const bool extLerpOk = installOne(
        g_extDriveLerpClampHook, kAddrExtDriveLerpSite, kAddrExtDriveSpringChunkStart, kAddrExtDriveSpringChunkEnd,
        kSigExtDriveLerp, sizeof(kSigExtDriveLerp), &OnExtDriveAlphaClampMid, "ExternalDriving spring lerp clamp");
    const bool extSpringOk = installOne(
        g_extDriveSpringClampHook, kAddrExtDriveSpringClampSite, kAddrExtDriveSpringChunkStart, kAddrExtDriveSpringChunkEnd,
        kSigExtDriveSpringClamp, sizeof(kSigExtDriveSpringClamp), &OnExtDriveSpringClampMid, "ExternalDriving spring +/-8m clamp");
    const bool extFovOk = installOne(
        g_extDriveFovLerpClampHook, kAddrExtDriveFovLerpSite, kAddrExtDriveFovStart, kAddrExtDriveFovEnd,
        kSigExtDriveFovLerp, sizeof(kSigExtDriveFovLerp), &OnExtDriveAlphaClampMid, "ExternalDriving FOV lerp clamp");
    const bool collDtOk = installOne(
        g_extDriveCollDtHook, kAddrExtDriveCollDtSite, kAddrExtDriveCollChunkStart, kAddrExtDriveCollChunkEnd,
        kSigExtDriveCollDt, sizeof(kSigExtDriveCollDt), &OnExtDriveCollDtMid, "ExternalDriving onCollisionImpulse dt (CAM-01)");
    const bool brakeOk = installOne(
        g_extDriveBrakeDiveHook, kAddrExtDriveBrakeSite, kAddrExtDriveBrakeChunkStart, kAddrExtDriveBrakeChunkEnd,
        kSigExtDriveBrakeDive, sizeof(kSigExtDriveBrakeDive), &OnExtDriveBrakeDiveMid, "ExternalDriving brake dive (CAM-02)");
    const bool gradOk = installOne(
        g_extDriveGradSmoothHook, kAddrExtDriveGradSite, kAddrExtDriveGradChunkStart, kAddrExtDriveGradChunkEnd,
        kSigExtDriveGradSmooth, sizeof(kSigExtDriveGradSmooth), &OnExtDriveGradSmoothMid, "ExternalDriving gradient smoother (CAM-02)");
    const bool bounceTgtOk = installOne(
        g_extDriveBounceTargetHook, kAddrExtDriveBounceTargetSite, kAddrBouncePitchChunkStart, kAddrBouncePitchChunkEnd,
        kSigExtDriveBounceTarget, sizeof(kSigExtDriveBounceTarget), &OnExtDriveBounceTargetMid, "ExternalDriving bounce target (CAM-02)");
    const bool gsEpsOk = installOne(
        g_gameplayShakeEpsHook, kAddrGameplayShakeEpsSite, kAddrGameplayShakeEpsStart, kAddrGameplayShakeEpsEnd,
        kSigGameplayShakeEps, sizeof(kSigGameplayShakeEps), &OnGameplayShakeEpsMid, "CameraGameplayShake eps (CAM-03)");
    const bool gsLoopOk = installOne(
        g_gameplayShakeLoopHook, kAddrGameplayShakeLoopSite, kAddrGameplayShakeLoopStart, kAddrGameplayShakeLoopEnd,
        kSigGameplayShakeLoop, sizeof(kSigGameplayShakeLoop), &OnGameplayShakeLoopSubDtMid, "CameraGameplayShake subDt (CAM-03)");
    const bool lerp72Ok = installOne(
        g_extDriveLerp72Hook, kAddrExtDriveLerp72Site, kAddrExtDriveCamUpdStart, kAddrExtDriveCamUpdEnd,
        kSigExtDriveLerp72, sizeof(kSigExtDriveLerp72), &OnExtDriveLerp72Mid, "ExternalDriving lerp7.2 clamp (CAM-11)");
    const bool lerp60Ok = installOne(
        g_extDriveLerp60Hook, kAddrExtDriveLerp60Site, kAddrExtDriveSubStart, kAddrExtDriveSubEnd,
        kSigExtDriveLerp60, sizeof(kSigExtDriveLerp60), &OnExtDriveLerp60Mid, "ExternalDriving lerp6.0 clamp (CAM-11)");
    const bool fpsDivOk = installOne(
        g_fpsCamDivGuardHook, kAddrFpsCamDivSite, kAddrFpsCamDivStart, kAddrFpsCamDivEnd,
        kSigFpsCamDiv, sizeof(kSigFpsCamDiv), &OnFpsCamDivGuardMid, "FPSCamera zero-dt guard (CAM-13)");
    const bool damperDivOk = installOne(
        g_cinebotDamperDivGuardHook, kAddrCinebotDamperDivSite, kAddrCinebotDamperStart, kAddrCinebotDamperEnd,
        kSigCinebotDamperDiv, sizeof(kSigCinebotDamperDiv), &OnCinebotDamperDivGuardMid, "CinebotDamper zero-dt guard (CAM-13)");
    const bool fovDivOk = installOne(
        g_camFovDivGuardHook, kAddrCamFovDivSite, kAddrCamFovDivStart, kAddrCamFovDivEnd,
        kSigCamFovDiv, sizeof(kSigCamFovDiv), &OnCamFovDivGuardMid, "CameraFovController zero-duration guard (CAM-03)");
    const bool camCloudOk = installOne(
        g_camCloudClampHook, kAddrCamCloudClampSite, kAddrCamCloudChunkStart, kAddrCamCloudChunkEnd,
        kSigCamCloudClamp, sizeof(kSigCamCloudClamp), &OnCamCloudClampMid, "CameraCloudController 0.033f clamp (CAM-14)");
    const bool torusSp1Ok = installOne(
        g_torusSpring1Hook, kAddrTorusSpringSite1, kAddrTorusSpringStart, kAddrTorusSpringEnd,
        kSigTorusSpring1, sizeof(kSigTorusSpring1), &OnTorusSpringAlphaMid<kAddrTorusSpringResume1>, "TorusTransposer spring 1 (CAM-16)");
    const bool torusSp2Ok = installOne(
        g_torusSpring2Hook, kAddrTorusSpringSite2, kAddrTorusSpringStart, kAddrTorusSpringEnd,
        kSigTorusSpring2, sizeof(kSigTorusSpring2), &OnTorusSpringAlphaMid<kAddrTorusSpringResume2>, "TorusTransposer spring 2 (CAM-16)");

    ru::log::Info(
        "CameraInterpolation: shipped Cinebot/shake fixes installed (bounce=%d, impact=%d, highSpeed=%d, wobbleZ=%d, gameplaySign=%d, torusDt=%d, extSpring=%d, extLerp=%d, extFov=%d, collDt=%d, cam02=%d/%d/%d, cam03=%d/%d/%d, cam11=%d/%d, cam13=%d/%d, cam14=%d, cam16=%d/%d).",
        bounceOk ? 1 : 0, impactOk ? 1 : 0, hsOk ? 1 : 0, wobbleOk ? 1 : 0, gameplayOk ? 1 : 0, torusOk ? 1 : 0,
        extSpringOk ? 1 : 0, extLerpOk ? 1 : 0, extFovOk ? 1 : 0,
        collDtOk ? 1 : 0, brakeOk ? 1 : 0, gradOk ? 1 : 0, bounceTgtOk ? 1 : 0,
        gsEpsOk ? 1 : 0, gsLoopOk ? 1 : 0, fovDivOk ? 1 : 0,
        lerp72Ok ? 1 : 0, lerp60Ok ? 1 : 0,
        fpsDivOk ? 1 : 0, damperDivOk ? 1 : 0, camCloudOk ? 1 : 0,
        torusSp1Ok ? 1 : 0, torusSp2Ok ? 1 : 0);
}

} // namespace

void ApplyCameraInterpolation() {
    if (g_cameraHooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Always install the Hideout CinebotStateLogicEntity re-entry fix even if frame interpolation is toggled off,
    // as re-firing Start (0x0C9380A2) on an already-top-active mode is a vanilla Hideout camera bug.
    InstallVerifiedSafetyHook(
        kAddrCinebotStateLogicOnEvent,
        reinterpret_cast<void*>(&Hook_CinebotStateLogicEntity_OnEvent),
        g_stateLogicOnEventHook,
        "CinebotStateLogicEntity::onEvent",
        kPrologStateLogicOnEvent);

    // Always arm RenderView::setNearPlane (0x1405AF460) verification and ClientCameraView::postFrameUpdate
    // (0x1402C8710) in standby (zero-cost pass-through when inactive) so live GAME Settings Photo Mode
    // toggling works even if launched with EnablePhotoMode=false.
    if (ru::mem::IsMemoryReadable(kAddrRenderViewSetNearPlane, sizeof(kPrologRenderViewSetNearPlane)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRenderViewSetNearPlane),
            kPrologRenderViewSetNearPlane,
            sizeof(kPrologRenderViewSetNearPlane)) == 0) {
        g_renderViewSetNearPlaneVerified.store(true, std::memory_order_release);
    } else {
        ru::log::Warn("CameraInterpolation: RenderView::setNearPlane (0x1405AF460) prologue mismatch; near-plane override disabled.");
    }

    if (ru::mem::IsMemoryReadable(kAddrRenderViewSetAspectRatio, sizeof(kPrologRenderViewSetAspectRatio)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRenderViewSetAspectRatio),
            kPrologRenderViewSetAspectRatio,
            sizeof(kPrologRenderViewSetAspectRatio)) == 0) {
        g_renderViewSetAspectRatioVerified.store(true, std::memory_order_release);
    } else {
        ru::log::Warn("CameraInterpolation: RenderView::setAspectRatio (0x1405AF1D0) prologue mismatch; aspect sync disabled.");
    }

    if (ru::mem::IsMemoryReadable(kAddrRenderViewCopyAssign, sizeof(kPrologRenderViewCopyAssign)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRenderViewCopyAssign),
            kPrologRenderViewCopyAssign,
            sizeof(kPrologRenderViewCopyAssign)) == 0) {
        g_renderViewCopyAssignVerified.store(true, std::memory_order_release);
    } else {
        ru::log::Warn("CameraInterpolation: RenderView::operator= (0x140296420) prologue mismatch; camera-cut prevView reset disabled.");
    }

    InstallVerifiedSafetyHook(
        kAddrClientCameraViewPostFrame,
        reinterpret_cast<void*>(&Hook_ClientCameraView_PostFrameUpdate),
        g_clientCameraViewPostFrameHook,
        "ClientCameraView::postFrameUpdate",
        kPrologClientCameraViewPostFrame,
        kAddrClientCameraViewPostFrameEnd);

    InstallVerifiedSafetyHook(
        kAddrGameRendererUpdateRenderViews,
        reinterpret_cast<void*>(&Hook_GameRenderer_UpdateRenderViews),
        g_updateRenderViewsHook,
        "GameRenderer::updateRenderViews",
        kPrologGameRendererUpdateRenderViews,
        kAddrGameRendererUpdateRenderViewsEnd);

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrClientCameraViewBuildFrustumAspectSite,
            kAddrClientCameraViewBuildFrustumStart,
            kAddrClientCameraViewBuildFrustumEnd,
            "ClientCameraView::buildFrustum",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCameraHookCalls, 200);
        if (tx.AddMidVerified(
                g_buildFrustumAspectHook,
                kAddrClientCameraViewBuildFrustumAspectSite,
                kSigBuildFrustumAspect,
                sizeof(kSigBuildFrustumAspect),
                &OnBuildFrustumAspectMid,
                "ClientCameraView::buildFrustum aspect (CAM-01)")) {
            tx.Commit();
        } else {
            tx.Rollback();
        }
    }

    constexpr uintptr_t kExpectedVtDtor          = 0x1400F0790ULL; // CinebotCamera::scalarDeletingDtor
    constexpr uintptr_t kExpectedVtPostSimUpdate = 0x140169F90ULL;
    constexpr uintptr_t kExpectedVtOnActivate    = 0x1400F1510ULL;
    constexpr uintptr_t kExpectedVtOnDeactivate  = 0x1400F5740ULL;

    // Verify all 4 CinebotCamera (0x1413E79D0) vtable slots before hooking or patching.
    if (!ru::mem::IsMemoryReadable(kCinebotCameraVtDtor, (kCinebotCameraVtOnDeactivate - kCinebotCameraVtDtor) + sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtDtor) != kExpectedVtDtor ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtPostSimUpdate) != kExpectedVtPostSimUpdate ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtOnActivate) != kExpectedVtOnActivate ||
        *reinterpret_cast<const uintptr_t*>(kCinebotCameraVtOnDeactivate) != kExpectedVtOnDeactivate) {
        ru::log::Error("CameraInterpolation: CinebotCamera vtable verification failed; skipping camera interpolation.");
        return;
    }

    // Pre-populate original vtable pointers BEFORE installing all 4 CinebotCamera inline hooks and
    // patching all 4 CinebotCamera vtable slots atomically inside HookTransaction.
    void* origDtor       = reinterpret_cast<void*>(kExpectedVtDtor);
    void* origOnActivate = reinterpret_cast<void*>(kExpectedVtOnActivate);
    void* origOnDeact    = reinterpret_cast<void*>(kExpectedVtOnDeactivate);
    o_dtor.store(reinterpret_cast<DtorFn>(origDtor), std::memory_order_release);
    o_onActivate.store(reinterpret_cast<CameraActivateFn>(origOnActivate), std::memory_order_release);
    o_onDeactivate.store(reinterpret_cast<CameraDeactivateFn>(origOnDeact), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCameraHookCalls, 200);
    if (!tx.AddInlineVerified(
            g_ctorHook,
            kAddrCinebotCameraCtor,
            0x1400EFAEDULL,
            nullptr,
            0,
            reinterpret_cast<void*>(&Hook_CinebotCamera_Ctor),
            "CinebotCamera::ctor",
            true) ||
        !tx.AddInlineVerified(
            g_resetStateHook,
            kAddrCinebotCameraResetState,
            kAddrCinebotCameraResetStateEnd,
            kPrologCinebotResetState,
            sizeof(kPrologCinebotResetState),
            reinterpret_cast<void*>(&Hook_CinebotCamera_ResetState),
            "CinebotCamera::resetState",
            true) ||
        !tx.AddInlineVerified(
            g_postFrameUpdateHook,
            kAddrCinebotCameraPostFrameUpdate,
            0x1400F7DFCULL,
            kPrologCinebotPostFrameUpdate,
            sizeof(kPrologCinebotPostFrameUpdate),
            reinterpret_cast<void*>(&Hook_CinebotCamera_PostFrameUpdate),
            "CinebotCamera::postFrameUpdate",
            true) ||
        !tx.AddInlineVerified(
            g_commitShotHook,
            kAddrCinebotCameraCommitShot,
            0x1400F481CULL,
            nullptr,
            0,
            reinterpret_cast<void*>(&Hook_CinebotCamera_CommitShot),
            "CinebotCamera::commitShot",
            true) ||
        !tx.AddVtablePatch(kCinebotCameraVtDtor, reinterpret_cast<void*>(&Hook_CinebotCamera_Dtor), &origDtor, "CinebotCamera::vt[3]_dtor") ||
        !tx.AddVtablePatch(kCinebotCameraVtPostSimUpdate, reinterpret_cast<void*>(&Hook_CinebotCamera_PostSimUpdate), nullptr, "CinebotCamera::vt[15]_postSim") ||
        !tx.AddVtablePatch(kCinebotCameraVtOnActivate, reinterpret_cast<void*>(&Hook_CinebotCamera_OnActivate), &origOnActivate, "CinebotCamera::vt[21]_onActivate") ||
        !tx.AddVtablePatch(kCinebotCameraVtOnDeactivate, reinterpret_cast<void*>(&Hook_CinebotCamera_OnDeactivate), &origOnDeact, "CinebotCamera::vt[22]_onDeactivate")) {
        tx.Rollback();
        o_dtor.store(nullptr, std::memory_order_release);
        o_onActivate.store(nullptr, std::memory_order_release);
        o_onDeactivate.store(nullptr, std::memory_order_release);
        return;
    }
    tx.Commit();

    o_dtor.store(reinterpret_cast<DtorFn>(origDtor), std::memory_order_release);
    o_onActivate.store(reinterpret_cast<CameraActivateFn>(origOnActivate), std::memory_order_release);
    o_onDeactivate.store(reinterpret_cast<CameraDeactivateFn>(origOnDeact), std::memory_order_release);
    g_cameraVtablePatched.store(true, std::memory_order_release);

    InstallCameraShakeFixes();

    ru::log::Info("CameraInterpolation installed (Cinebot SideTable + Hideout camera state fix + Photo Mode hook active).");
}

void ShutdownCameraInterpolation() {
    g_photoModeCallback.store(nullptr, std::memory_order_release);
    g_activePhotoModeNearPlane.store(0.0f, std::memory_order_release);

    if (g_cameraVtablePatched.exchange(false, std::memory_order_acq_rel)) {
        auto restoreSlot = [](uintptr_t slotAddr, void* origFn) noexcept {
            if (origFn && ru::mem::IsMemoryReadable(slotAddr, sizeof(void*))) {
                (void)ru::mem::PatchVtableSlot(slotAddr, origFn, nullptr);
            }
        };
        restoreSlot(kCinebotCameraVtDtor, reinterpret_cast<void*>(o_dtor.load(std::memory_order_acquire)));
        restoreSlot(kCinebotCameraVtPostSimUpdate, reinterpret_cast<void*>(0x140169F90ULL));
        restoreSlot(kCinebotCameraVtOnActivate, reinterpret_cast<void*>(o_onActivate.load(std::memory_order_acquire)));
        restoreSlot(kCinebotCameraVtOnDeactivate, reinterpret_cast<void*>(o_onDeactivate.load(std::memory_order_acquire)));
    }

    ru::NoDestruct<SafetyHookInline>* const inlineHooks[] = {
        &g_ctorHook,
        &g_resetStateHook,
        &g_postFrameUpdateHook,
        &g_commitShotHook,
        &g_stateLogicOnEventHook,
        &g_clientCameraViewPostFrameHook,
        &g_updateRenderViewsHook,
    };
    ru::NoDestruct<SafetyHookMid>* const midHooks[] = {
        &g_buildFrustumAspectHook,
        &g_bouncePitchClampHook,
        &g_impactShakeClampHook,
        &g_highSpeedShakeClampHook,
        &g_wobbleShakeVelZHook,
        &g_wobbleShakePosZHook,
        &g_gameplayShakeSignVelHook,
        &g_torusTransposerDtHook,
        &g_extDriveLerpClampHook,
        &g_extDriveSpringClampHook,
        &g_extDriveFovLerpClampHook,
        &g_extDriveCollDtHook,
        &g_extDriveBrakeDiveHook,
        &g_extDriveGradSmoothHook,
        &g_extDriveBounceTargetHook,
        &g_gameplayShakeEpsHook,
        &g_gameplayShakeLoopHook,
        &g_extDriveLerp72Hook,
        &g_extDriveLerp60Hook,
        &g_fpsCamDivGuardHook,
        &g_cinebotDamperDivGuardHook,
        &g_camFovDivGuardHook,
        &g_camCloudClampHook,
        &g_torusSpring1Hook,
        &g_torusSpring2Hook,
    };
    for (auto* h : inlineHooks) {
        if (**h) {
            (void)(*h)->disable();
        }
    }
    for (auto* h : midHooks) {
        if (**h) {
            (void)(*h)->disable();
        }
    }

    if (ru::hooks::DrainActiveCalls(g_activeCameraHookCalls, 200)) {
        for (auto* h : inlineHooks) {
            (*h)->reset();
        }
        for (auto* h : midHooks) {
            (*h)->reset();
        }
        s_cameraStates->Clear();
    }
    g_lastPrimaryActiveCamera.store(0, std::memory_order_release);
    g_cameraCutPending.store(false, std::memory_order_release);
    g_cameraHooksInstalled.store(false, std::memory_order_release);
}

bool IsActiveCameraTimelineCutscene() noexcept {
    return IsPrimaryViewTimelineCutsceneSeh();
}

void SetPhotoModeCameraCallback(PhotoModeCameraCallback callback) noexcept {
    g_photoModeCallback.store(callback, std::memory_order_release);
    if (callback == nullptr) {
        g_activePhotoModeNearPlane.store(0.0f, std::memory_order_release);
        g_pmLastFrameQpc.store(0, std::memory_order_relaxed);
    }
}

void NotifyPhotoModeCameraExit() noexcept {
    g_activePhotoModeNearPlane.store(0.0f, std::memory_order_release);
    g_pmLastFrameQpc.store(0, std::memory_order_relaxed);
    g_photoModeExitGen.fetch_add(1ULL, std::memory_order_acq_rel);
}

bool GetLastGameplayCameraPose(fb::LinearTransform& outTransform, float& outFovDegrees) noexcept {
    AcquireSRWLockShared(&g_gameplayPoseLock);
    const bool valid = g_hasGameplayPose;
    if (valid) {
        outTransform  = g_lastGameplayTransform;
        outFovDegrees = g_lastGameplayFovDeg;
    }
    ReleaseSRWLockShared(&g_gameplayPoseLock);
    return valid;
}

bool GetLastCinebotFocus(
    fb::Vec3& outFocusWorld,
    float& outFocusDist,
    bool* outIsExternalDriving) noexcept {
    AcquireSRWLockShared(&g_gameplayPoseLock);
    const bool valid = g_hasCinebotFocus;
    if (valid) {
        outFocusWorld = g_lastCinebotFocusWorld;
        outFocusDist  = g_lastCinebotFocusDist;
    }
    if (outIsExternalDriving) {
        *outIsExternalDriving = g_lastCinebotIsExternalDriving;
    }
    ReleaseSRWLockShared(&g_gameplayPoseLock);
    return valid;
}

float GetLastCinebotTargetDistance() noexcept {
    return g_lastCinebotTargetDist.load(std::memory_order_acquire);
}

bool TryEvaluateInterpolatedCameraTransform(
    const void* cameraPtr,
    float interpolationFactor,
    fb::LinearTransform& outTransform) noexcept {
    if (!cameraPtr ||
        g_photoModeCallback.load(std::memory_order_acquire) != nullptr ||
        ru::engine::IsSimulationPaused()) {
        return false;
    }
    const auto stPtr = s_cameraStates->FindShared(
        const_cast<CinebotCameraNative*>(reinterpret_cast<const CinebotCameraNative*>(cameraPtr)));
    if (!stPtr) {
        return false;
    }
    const CinebotInterpState& st = *stPtr;
    if (!st.useFrameInterpolation || !st.hasValidShot) {
        return false;
    }
    const float rawFactor = std::isfinite(interpolationFactor) ? interpolationFactor : 1.0f;
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec3 interpPos = LerpVec3(st.prevPosition, st.currentPosition, t);
    const fb::Quat interpRot = fb::slerp(st.prevOrientation, st.currentOrientation, t);
    const fb::LinearTransform interpTransform(interpRot, interpPos);
    if (!fb::IsFiniteLinearTransform(interpTransform)) {
        return false;
    }
    outTransform = interpTransform;
    return true;
}

} // namespace ru::interp
