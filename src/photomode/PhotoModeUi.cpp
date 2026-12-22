// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeUi.h"
#include "photomode/PhotoModeUiInternal.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <winnt.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ru::photomode::detail {

// Shared state externs declared in PhotoModeUiInternal.h
uint8_t*  g_elementArena = nullptr;
uintptr_t g_arenaBegin   = 0;
uintptr_t g_arenaEnd     = 0;
std::array<UiElementSlot, kMaxUiSlots> g_slots{};
std::atomic<size_t> g_slotCount{0};
std::atomic<int32_t> g_activeHookCalls{0};
PhotoModeUiLayout g_layout{};
SRWLOCK g_screenStateLock = SRWLOCK_INIT;

void LockScreenState() noexcept {
    AcquireSRWLockExclusive(&g_screenStateLock);
}

void UnlockScreenState() noexcept {
    ReleaseSRWLockExclusive(&g_screenStateLock);
}

std::atomic<bool>        g_shuttingDown{false};
std::atomic<bool>        g_currentHudIsCop{false};
std::atomic<const void*> g_photoModeScreenDataPersistent{nullptr};
std::atomic<const void*> g_racerHudScreenData{nullptr};
std::atomic<const void*> g_copHudScreenData{nullptr};
std::atomic<void*>       g_persistentPhotoEntity{nullptr};
std::atomic<bool>        g_persistentScreenReady{false};
std::atomic<bool>        g_hasFullHarvestedResources{false};

namespace {

// Hooked Native Frostbite 3 UI Methods (.pdata exact BeginAddress + 16B prologue verified)
constexpr uintptr_t kAddrScreenRenderEntityRender   = 0x14039AAA0ULL; // .pdata chunk 1 ..0x14039AAC4 (end ..0x14039AB1E)
constexpr uintptr_t kAddrScreenRenderDestroyScreen  = 0x14038B8F0ULL; // .pdata 0x14038B8F0..0x14038B924 (Release & dtor)
constexpr uintptr_t kAddrScreenRenderInitMembers    = 0x14038A1B0ULL; // .pdata 0x14038A1B0..0x14038A3F3 (FadePrefab entity capture)
constexpr uintptr_t kAddrScreenRenderDtor           = 0x1403868B0ULL; // .pdata 0x1403868B0..0x14038692A (Freedrive unload cleanup)
constexpr uintptr_t kAddrScreenRenderOnEvent        = 0x1403916C0ULL; // .pdata 0x1403916C0..0x140391996 (Enable trigger)
constexpr uintptr_t kAddrUICppScreenRegMappings     = 0x1403703A0ULL; // .pdata 0x1403703A0..0x1403703D7 (compartmentId override)
constexpr uintptr_t kAddrWaypointRenderEntityRender = 0x1407B1880ULL; // .pdata 0x1407B1880..0x1407B1906
constexpr uintptr_t kAddrUIElementEntityInit        = 0x1403790C0ULL; // .pdata chunk 1 ..0x1403790DB
constexpr int32_t   kUiEventEnable                  = static_cast<int32_t>(0x8BA423E4U);

constexpr uintptr_t kAddrEntityFactoryBegin       = 0x1402BA130ULL; // .pdata 0x1402BA130..0x1402BA1EC
constexpr uintptr_t kAddrEntityFactoryEnd         = 0x1402BA1ECULL;
constexpr uintptr_t kAddrEntityFactoryActiveCheck = 0x1402BA167ULL; // cmp byte ptr [rip+0x1A4B732], r10b
constexpr uintptr_t kGlobalEntityFactoryActive    = 0x141D058A0ULL; // 1 while ClientLevel is active
constexpr uint8_t   kBytesEntityFactoryActiveCheck[7] = {
    0x44, 0x38, 0x15, 0x32, 0xB7, 0xA4, 0x01,
};
constexpr uint32_t  kEntityFlagInitialized    = 0x0008U; // Entity::onInit (0x1402226F0), cleared in onDeinit (0x140221FC0)
constexpr uint32_t  kEntityFlagPendingDestroy = 0x0400U; // Queued for deferred destroy (0x140227570)

// Native Frostbite 3 UI Audio Broadcast (permanently resident in HP2/HP2 levels/hp2/hp2/layer5_audio_schematic -> audio/ui/ui_playback)
// Verified via ClientEventBroadcasterEntity::onEvent (0x140898DB0) -> getInstance (0x14089A030) -> broadcast (0x140897FE0)
constexpr uintptr_t kGlobalEventBroadcasterMgr      = 0x141D8F948ULL; // EventBroadcasterManager*
constexpr uintptr_t kDx11RenderDeviceGlobalPtr      = 0x141D37490ULL; // Dx11RenderDevice* (+0x30 count, +0x38 Dx11Screen[stride 0xF0])
constexpr uintptr_t kAddrEventBroadcasterBroadcast  = 0x140897FE0ULL; // .pdata 0x140897FE0..0x140898052
constexpr uint32_t  kUiAudioAssetHash               = 0xCF9CDE5CU;    // FNV1("Audio/EventBroadcasters/UiEventBroadcaster")
constexpr uint32_t  kUiSfxMenuOpen                  = 0x6F309B20U;    // UEB[35] -> audio/ui/fe/fe_menu_popupwindowshow_config
constexpr uint32_t  kUiSfxMenuBack                  = 0x7C80A7CEU;    // UEB[11] -> audio/ui/fe/fe_menu_back_config
constexpr uint32_t  kUiSfxNavUpDown                 = 0xAF0C2112U;    // UEB[25] -> audio/ui/fe/fe_menu_menuup_config
constexpr uint32_t  kUiSfxTabSwitch                 = 0xA716EC1EU;    // UEB[10] -> audio/ui/fe/fe_menu_menuleft_config
constexpr uint32_t  kUiSfxSelectorAdjust            = 0x469552A1U;    // UEB[24] -> audio/ui/fe/fe_menu_menuleftrightsmall_config
constexpr uint32_t  kUiSfxSliderAdjust              = 0x1933E8DBU;    // UEB[ 6] -> audio/ui/fe/fe_menu_menuleftrightslider_config
constexpr uint32_t  kUiSfxToggle                    = 0xDDFC1832U;    // UEB[ 7] -> audio/ui/fe/fe_menu_selectsmall_config
constexpr uint32_t  kUiSfxShutter                   = 0x840F210FU;    // UEB[ 2] -> audio/ui/fe/fe_menu_select_config

constexpr uint8_t kPrologEventBroadcasterBroadcast[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};

constexpr uint8_t kPrologScreenRenderEntityRender[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x83,
    0x79, 0x40, 0x00, 0x48, 0x8B, 0xD9, 0x74, 0x68,
};
constexpr uint8_t kPrologScreenRenderDestroyScreen[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x79,
    0x49, 0x00, 0x48, 0x8B, 0xD9, 0x74, 0x0A, 0xC6,
};
constexpr uint8_t kPrologScreenRenderInitMembers[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
    0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57,
};
constexpr uint8_t kPrologScreenRenderDtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
};
constexpr uint8_t kPrologScreenRenderOnEvent[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xB0,
};
constexpr uint8_t kPrologUICppScreenRegMappings[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x49,
};
constexpr uint8_t kPrologWaypointRenderEntityRender[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kPrologUIElementEntityInit[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x8B,
    0xE9, 0xE8, 0x22, 0x96, 0xEA, 0xFF, 0x48, 0x8B,
};

float EaseOutCubic(float t) noexcept {
    const float c = std::clamp(t, 0.0f, 1.0f);
    const float inv = 1.0f - c;
    return 1.0f - inv * inv * inv;
}

float ExpSmoothFactor(float speed, float dt) noexcept {
    return 1.0f - std::exp(-speed * dt);
}

RgbColor LerpColor(RgbColor a, RgbColor b, float t) noexcept {
    const float c = std::clamp(t, 0.0f, 1.0f);
    return {
        a.r + (b.r - a.r) * c,
        a.g + (b.g - a.g) * c,
        a.b + (b.b - a.b) * c,
    };
}

int FindNearestApertureIndex(float fStop) noexcept {
    const float clamped = std::clamp((fStop > 0.0f) ? fStop : 5.6f, 1.0f, 32.0f);
    const float logVal  = std::log2(clamped);
    int bestIdx         = 4; // f/5.6 default
    float bestDiff      = 1e9f;
    for (int i = 0; i < kApertureCount; ++i) {
        const float d = std::fabs(logVal - std::log2(kApertureValues[i]));
        if (d < bestDiff) {
            bestDiff = d;
            bestIdx  = i;
        }
    }
    return bestIdx;
}

// Evaluates exact shipped UIMenuSelectorButton / UIMenuSliderButton 500ms selection WidgetAlpha track:
// FloatPropertyTrackData (CatmullRom, clamped zero endpoint slopes): 0ms -> 0.0, 200ms -> 1.0 (smoothstep 3u^2 - 2u^3).
float EvalVanillaSelectionAlpha(float tSec) noexcept {
    const float u = std::clamp(tSec / 0.200f, 0.0f, 1.0f);
    return u * u * (3.0f - 2.0f * u);
}

// Evaluates exact shipped UIMenuSelectorButton / UIMenuSliderButton 500ms selection WidgetScale.y track:
// Vec3PropertyTrackData (CatmullRom): 0ms: 0.0 -> 200ms: 1.0 -> 300ms: 0.95 -> 400ms: 1.0 -> 500ms: 1.0
float EvalVanillaSelectionScaleY(float tSec) noexcept {
    if (tSec <= 0.0f) {
        return 0.001f;
    }
    if (tSec >= 0.500f) {
        return 1.0f;
    }
    constexpr int kCount = 5;
    constexpr float kTimes[kCount] = {0.000f, 0.200f, 0.300f, 0.400f, 0.500f};
    constexpr float kVals[kCount]  = {0.000f, 1.000f, 0.950f, 1.000f, 1.000f};
    // Clamped Catmull-Rom tangents (0 at endpoints, 0.5 * (v[i+1] - v[i-1]) at interior knots)
    constexpr float kTangents[kCount] = {
        0.0f,
        0.5f * (kVals[2] - kVals[0]),
        0.5f * (kVals[3] - kVals[1]),
        0.5f * (kVals[4] - kVals[2]),
        0.0f,
    };

    for (int i = 0; i < kCount - 1; ++i) {
        if (tSec >= kTimes[i] && tSec <= kTimes[i + 1]) {
            const float u   = (tSec - kTimes[i]) / (kTimes[i + 1] - kTimes[i]);
            const float u2  = u * u;
            const float u3  = u2 * u;
            const float h00 =  2.0f * u3 - 3.0f * u2 + 1.0f;
            const float h10 =  u3 - 2.0f * u2 + u;
            const float h01 = -2.0f * u3 + 3.0f * u2;
            const float h11 =  u3 - u2;
            const float val = h00 * kVals[i] + h10 * kTangents[i] + h01 * kVals[i + 1] + h11 * kTangents[i + 1];
            return std::clamp(val, 0.001f, 1.15f);
        }
    }
    return 1.0f;
}

// Evaluates exact shipped UI/Menu/UIMenuButtonBackground RGB outline offset tracks (restarted at t = 0 on selection):
//   - red_outline_bg   (OBJ[11]/OBJ[17]): 1000ms Catmull-Rom loop (0,0) -> (-1,-1) -> (0,0)
//   - blue_outline_bg  (OBJ[12]/OBJ[16]): 1000ms Linear loop      (0,0) -> (+1,+1) -> (0,0)
//   - green_outline_bg (OBJ[13]/OBJ[15]): 8000ms Linear vertical glitch burst at 3.987..4.634s (-8, +6, -4 px Y)
void EvalVanillaButtonChromaticOffsets(
    float bgClockSec,
    float& outRedX,
    float& outRedY,
    float& outGreenX,
    float& outGreenY,
    float& outBlueX,
    float& outBlueY) noexcept {
    constexpr float kTwoPi = 6.28318530718f;
    const float t1 = std::fmod(std::max(0.0f, bgClockSec), 1.0f);
    // OBJ[17] 1000ms Catmull-Rom smooth bell [0 -> 500ms (-1,-1) -> 1000ms (0,0)]
    const float redWave = 0.5f * (1.0f - std::cos(kTwoPi * t1));
    // OBJ[16] 1000ms linear triangle [0 -> 500ms (+1,+1) -> 1000ms (0,0)]
    const float blueWave = (t1 <= 0.5f) ? (t1 * 2.0f) : ((1.0f - t1) * 2.0f);

    outRedX   = -redWave;
    outRedY   = -redWave;
    outBlueX  =  blueWave;
    outBlueY  =  blueWave;
    outGreenX =  0.0f;
    outGreenY =  0.0f;

    // OBJ[15] exact 8000ms green channel vertical phosphor glitch keyframes
    constexpr int kKeyCount = 7;
    constexpr float kTimes[kKeyCount]  = {3.987f, 4.002f, 4.123f, 4.146f, 4.322f, 4.357f, 4.634f};
    constexpr float kValues[kKeyCount] = { 0.0f,  -8.0f,   0.0f,   6.0f,   0.0f,  -4.0f,   0.0f};
    const float t8 = std::fmod(std::max(0.0f, bgClockSec), 8.0f);
    if (t8 > kTimes[0] && t8 < kTimes[kKeyCount - 1]) {
        for (int i = 0; i < kKeyCount - 1; ++i) {
            if (t8 >= kTimes[i] && t8 <= kTimes[i + 1]) {
                const float span = std::max(0.0001f, kTimes[i + 1] - kTimes[i]);
                const float u    = (t8 - kTimes[i]) / span;
                outGreenY        = kValues[i] + (kValues[i + 1] - kValues[i]) * u;
                break;
            }
        }
    }
}

// Evaluates exact shipped UI/Menu/UIMenuButtonBackground Flash track (OBJ[2]/OBJ[10]/OBJ[8]):
// AlphaBlend, Rgb=(1,1,1): holds 0.25 for 0..200ms, linear decay 0.25 -> 0.0 at 500ms, repeats every 3000ms.
float EvalVanillaButtonFlashAlpha(float bgClockSec) noexcept {
    const float t3 = std::fmod(std::max(0.0f, bgClockSec), 3.0f);
    if (t3 <= 0.200f) {
        return 0.25f;
    }
    if (t3 < 0.500f) {
        return 0.25f * (1.0f - (t3 - 0.200f) / 0.300f);
    }
    return 0.0f;
}


bool SafeWriteVec3(uintptr_t addr, float x, float y, float z) noexcept {
    if (!IsPlausibleUserPtr(addr) || (addr & 0x3ULL) != 0) {
        return false;
    }
    __try {
        auto* f = reinterpret_cast<float*>(addr);
        f[0] = x;
        f[1] = y;
        f[2] = z;
        f[3] = 0.0f;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Exact Shipped Vanilla Rivals Animation State (Render Thread Only, Zero TLS)
// ============================================================================

struct UiAnimState {
    int64_t lastQpc               = 0;
    bool    wasActive             = false;
    bool    wasHideAllForCapture  = false;
    bool    wasDrawerShown        = false;
    int     lastTab               = -1;
    int     lastSelectedRow       = -1;
    int     lastPrimeIndex        = -1;
    int     lastApertureIndex     = -1;
    float              lastFocusDist         = -1.0f;
    PhotoModeFocusMode lastFocusMode         = PhotoModeFocusMode::Auto;
    bool               lastAfLocked          = false;
    float              lastExposureEv        = 0.0f;

    // Exact shipped UIMenuSelectorButton/SliderButton + UIMenuButtonBackground timers (restarted at t = 0 on row switch)
    float   selAnimTimer          = 1.0f; // 0..0.50s: drives exact Catmull-Rom WidgetAlpha (0..200ms) & WidgetScale.y (unfold + 0.95 recoil)
    float   bgAnimClock           = 0.0f; // Drives exact shipped UIMenuButtonBackground 1s R/B, 3s Flash, 8s G glitch sequences

    float   hudProgress           = 0.0f; // 0..1 master HUD chrome open/hide transition
    float   drawerProgress        = 0.0f; // 0..1 left borderless settings list open/close transition

    // Combined Visual Optical Compass damped needle glide (exp(-24 * dt)) + active track flashes
    float   compassFocalSmoothX    = 0.0f;
    bool    compassFocalInit       = false;
    float   compassFocalFlashAlpha = 0.0f;

    float   compassApertureSmoothX    = 0.0f;
    float   compassApertureIrisSmoothW = 240.0f;
    bool    compassApertureInit       = false;
    float   compassApertureFlashAlpha = 0.0f;

    float   focusLockPulse        = 0.0f;  // 0..1 crisp AF-lock corner contraction & frost glint (decays smoothly)
    float   focusTagActivity      = 0.0f;  // 0..1 brightens compass Focus readout during focus activity
    float   evActivity            = 0.0f;  // 0..1 brightens compass EV readout briefly when stepping exposure
    float   focusQuietTimer       = 1.0f;  // Elapsed steady time since last focus distance change (triggers AF lock on settle)
    bool    focusPendingLock      = false; // True while AF distance is changing; fires lock confirmation on settle
    float   shutterFlashAlpha     = 0.0f;  // 0..1 camera shutter white flash decay
};

UiAnimState g_anim{};

// ============================================================================
// Runtime Synchronization & Hook State (Zero thread_local)
// ============================================================================

SRWLOCK g_stateLock = SRWLOCK_INIT;
PhotoModeUiViewModel g_viewModel{};
char    g_toastText[128]{};
int64_t g_toastStartQpc  = 0;
int64_t g_toastExpireQpc = 0;
int64_t g_qpcFreq        = 0;

std::atomic<bool>        g_installed{false};
std::atomic<bool>        g_uiAudioReady{false};
std::atomic<DWORD>       g_mainAudioThreadId{0};
std::atomic<bool>        g_uiActive{false};

std::atomic<bool>        g_pendingShutterFlash{false};
std::atomic<bool>        g_pendingFocusLockPulse{false};
std::atomic<bool>        g_pendingFocusLockAudio{false};
std::atomic<void*>       g_photoModeScreenEntity{nullptr};
std::atomic<uint16_t>    g_drivingCompartmentId{0};
std::atomic<bool>        g_enablingPhotoScreen{false};
std::atomic<DWORD>       g_enablingPhotoScreenTid{0};
std::atomic<bool>        g_entityFactoryFlagVerified{false};
std::atomic<uint32_t>    g_skippedScreenEnableLogs{0};

struct UiAudioPrevState {
    bool    initialized        = false;
    bool    active             = false;
    bool    hideAllForCapture  = false;
    bool    showEffectsDrawer  = false;
    int     activeTab          = -1;
    int     selectedRow        = -1;
    int     activePrimeIndex   = -1;
    float   fStop              = -1.0f;
    char    selectedVal[64]{};
    int64_t lastSliderSfxQpc   = 0;
};
UiAudioPrevState g_audioPrev{};

void TryBroadcastUiSoundMainThread(uint32_t eventNameHash) noexcept {
    if (eventNameHash == 0U ||
        !g_uiAudioReady.load(std::memory_order_acquire) ||
        g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    uintptr_t mgrAddr = 0;
    if (!SafeReadPtr(kGlobalEventBroadcasterMgr, mgrAddr) || !IsPlausibleUserPtr(mgrAddr)) {
        return;
    }
    uintptr_t vecBegin = 0;
    uintptr_t vecEnd   = 0;
    if (!SafeReadPtr(mgrAddr + 0x00, vecBegin) || !SafeReadPtr(mgrAddr + 0x08, vecEnd) ||
        !IsPlausibleUserPtr(vecBegin) || !IsPlausibleUserPtr(vecEnd) ||
        vecEnd <= vecBegin || ((vecEnd - vecBegin) & 0x7ULL) != 0 ||
        (vecEnd - vecBegin) > (4096ULL * sizeof(void*))) {
        return;
    }
    using FnBroadcast = void(__fastcall*)(void* mgr, uint32_t assetHash, uint32_t eventNameHash);
    const auto fn = reinterpret_cast<FnBroadcast>(kAddrEventBroadcasterBroadcast);
    __try {
        fn(reinterpret_cast<void*>(mgrAddr), kUiAudioAssetHash, eventNameHash);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Swallow cleanly if level audio schematic is tearing down mid-transition
    }
}

// Persistent inline hooks (NoDestruct skips ExitProcess CRT teardown)
ru::NoDestruct<SafetyHookInline> g_screenRenderHook{};
ru::NoDestruct<SafetyHookInline> g_screenDestroyHook{};
ru::NoDestruct<SafetyHookInline> g_screenInitMembersHook{};
ru::NoDestruct<SafetyHookInline> g_screenDtorHook{};
ru::NoDestruct<SafetyHookInline> g_screenOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_uiCppScreenRegMappingsHook{};
ru::NoDestruct<SafetyHookInline> g_waypointRenderHook{};
ru::NoDestruct<SafetyHookInline> g_uiElementInitHook{};

using ScopedHookCall = ru::hooks::ScopedActiveCall<int32_t>;

int64_t QueryNowQpc() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

bool HasActiveToastLocked(
    int64_t nowQpc,
    char (&outBuf)[128],
    float& outFadeAlpha,
    float& outFlashAlpha,
    float& outSlideProgress) noexcept {
    outBuf[0]        = '\0';
    outFadeAlpha     = 0.0f;
    outFlashAlpha    = 0.0f;
    outSlideProgress = 0.0f;
    if (g_toastExpireQpc <= 0 || nowQpc >= g_toastExpireQpc || g_toastText[0] == '\0' || g_qpcFreq <= 0) {
        return false;
    }
    const double freq      = static_cast<double>(g_qpcFreq);
    const double elapsedS  = std::max(0.0, static_cast<double>(nowQpc - g_toastStartQpc) / freq);
    const double remainSec = static_cast<double>(g_toastExpireQpc - nowQpc) / freq;
    const float enterEase  = EaseOutCubic(static_cast<float>(elapsedS / 0.18));
    const float exitFade   = (remainSec < 0.35) ? std::clamp(static_cast<float>(remainSec / 0.35), 0.0f, 1.0f) : 1.0f;
    outFadeAlpha           = enterEase * exitFade;
    outSlideProgress       = (remainSec < 0.35) ? EaseOutCubic(exitFade) : enterEase;
    // Exact SharedTier1NotificationOneLineWidget additive Flash burst over first 260ms
    outFlashAlpha          = (elapsedS < 0.26) ? static_cast<float>(1.0 - elapsedS / 0.26) * 0.65f : 0.0f;
    std::snprintf(outBuf, sizeof(outBuf), "%s", g_toastText);
    return true;
}

void ClearAllLiveEntities() noexcept {
    const size_t slotCount = g_slotCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < slotCount && i < kMaxUiSlots; ++i) {
        g_slots[i].liveEntity.store(nullptr, std::memory_order_release);
    }
}


// ============================================================================
// Live Per-Frame Entity Mutation Helpers (Works While Main::m_isPaused == true)
// ============================================================================

void SetSlotVisible(int slotIdx, bool visible) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr) {
        return;
    }
    const uint8_t v = visible ? 1 : 0;
    if (s.lastVisible != visible) {
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(s.dataPtr) + 0xC8) = v;
        s.lastVisible = visible;
    }
    if (void* ent = s.liveEntity.load(std::memory_order_acquire); ent != nullptr) {
        (void)SafeWriteU8(reinterpret_cast<uintptr_t>(ent) + 0x58, v);
    }
}

void SetSlotRect(int slotIdx, float x, float y, float w, float h) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr) {
        return;
    }
    if (std::fabs(s.lastOffsetX - x) < 0.05f &&
        std::fabs(s.lastOffsetY - y) < 0.05f &&
        std::fabs(s.lastSizeX - w) < 0.05f &&
        std::fabs(s.lastSizeY - h) < 0.05f) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    *reinterpret_cast<float*>(dAddr + 0x94) = w;
    *reinterpret_cast<float*>(dAddr + 0x98) = h;
    *reinterpret_cast<float*>(dAddr + 0xA0) = x;
    *reinterpret_cast<float*>(dAddr + 0xA4) = y;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
}

void SetSlotPositionOffset(int slotIdx, float dx, float dy) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr) {
        return;
    }
    if (std::fabs(s.lastPosOffX - dx) > 0.02f || std::fabs(s.lastPosOffY - dy) > 0.02f) {
        const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
        *reinterpret_cast<float*>(dAddr + 0x70) = dx;
        *reinterpret_cast<float*>(dAddr + 0x74) = dy;
        *reinterpret_cast<float*>(dAddr + 0x78) = 0.0f;
        s.lastPosOffX = dx;
        s.lastPosOffY = dy;
    }
    if (void* ent = s.liveEntity.load(std::memory_order_acquire); ent != nullptr) {
        (void)SafeWriteVec3(reinterpret_cast<uintptr_t>(ent) + 0x60, dx, dy, 0.0f);
    }
}

// Live per-frame RotationOffset.z mutation (units = DEGREES, verified in 0x1403713D0:
//   mulss angle, pi * (1/180); positive RotationOffset.z = CLOCKWISE on screen (+X right, +Y down)).
// UIElementEntity::init (0x1403791B7) copies m_data+0x80 into entity+0x70 once; draw (0x14037080D)
// reads entity+0x70 every frame, so we update BOTH m_data+0x88 (persistence) and entity+0x70 (live).
void SetSlotRotationZ(int slotIdx, float deg) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr) {
        return;
    }
    if (std::fabs(s.lastRotZDeg - deg) > 0.01f) {
        const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
        *reinterpret_cast<float*>(dAddr + 0x80) = 0.0f;
        *reinterpret_cast<float*>(dAddr + 0x84) = 0.0f;
        *reinterpret_cast<float*>(dAddr + 0x88) = deg;
        s.lastRotZDeg = deg;
    }
    if (void* ent = s.liveEntity.load(std::memory_order_acquire); ent != nullptr) {
        (void)SafeWriteVec3(reinterpret_cast<uintptr_t>(ent) + 0x70, 0.0f, 0.0f, deg);
    }
}

void SetSlotColor(int slotIdx, RgbColor tint, float alpha) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind == ElementKind::LetterBox) {
        return;
    }
    const float clampedAlpha = std::clamp(alpha, 0.0f, 1.0f);
    const bool changed =
        (std::fabs(s.lastTint.r - tint.r) > 0.002f) ||
        (std::fabs(s.lastTint.g - tint.g) > 0.002f) ||
        (std::fabs(s.lastTint.b - tint.b) > 0.002f) ||
        (std::fabs(s.lastAlpha - clampedAlpha) > 0.002f);
    if (!changed) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    *reinterpret_cast<float*>(dAddr + 0xD0) = tint.r;
    *reinterpret_cast<float*>(dAddr + 0xD4) = tint.g;
    *reinterpret_cast<float*>(dAddr + 0xD8) = tint.b;
    *reinterpret_cast<float*>(dAddr + 0xF0) = clampedAlpha;
    s.lastTint  = tint;
    s.lastAlpha = clampedAlpha;

    if (s.kind == ElementKind::TextField) {
        if (void* ent = s.liveEntity.load(std::memory_order_acquire); ent != nullptr) {
            (void)SafeWriteU8(reinterpret_cast<uintptr_t>(ent) + 0xC1, 1); // m_colorDirty
        }
    }
}

void SetSlotText(int slotIdx, const char* text) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind != ElementKind::TextField) {
        return;
    }
    const char* safeText = text ? text : "";
    if (std::strcmp(s.textBuf, safeText) == 0) {
        return;
    }
    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", safeText);
    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(s.dataPtr) + 0x120) = s.textBuf;

    if (void* ent = s.liveEntity.load(std::memory_order_acquire); ent != nullptr) {
        (void)SafeWriteU8(reinterpret_cast<uintptr_t>(ent) + 0xC0, 1); // m_textDirty
    }
}

void SetSlotAnchor(int slotIdx, float anchorX, float anchorY) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr) {
        return;
    }
    if (std::fabs(s.lastAnchorX - anchorX) < 0.0005f && std::fabs(s.lastAnchorY - anchorY) < 0.0005f) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    *reinterpret_cast<float*>(dAddr + 0xA8) = anchorX;
    *reinterpret_cast<float*>(dAddr + 0xAC) = anchorY;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
}

void SetSlotTextureId(int slotIdx, const char* textureId) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind != ElementKind::Bitmap) {
        return;
    }
    const char* safeId = textureId ? textureId : "";
    if (std::strcmp(s.textBuf, safeId) == 0) {
        return;
    }
    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", safeId);
    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(s.dataPtr) + 0x100) =
        (s.textBuf[0] != '\0') ? s.textBuf : GetEmptyFbCString();
}

// Live per-frame Scale mutation (m_data + 0xE0 = Vec3{sx, sy, sz}), verified read every frame in
// ClientRaceUIWidgetEntity::vt[27] (0x140999150 -> BuildElementTransform 0x140869D40) around RotationPivot={0.5, 0.5, 0}.
void SetSlotScale(int slotIdx, float sx, float sy) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind == ElementKind::LetterBox) {
        return;
    }
    if (std::fabs(s.lastScaleX - sx) < 0.0005f && std::fabs(s.lastScaleY - sy) < 0.0005f) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    *reinterpret_cast<float*>(dAddr + 0xE0) = sx;
    *reinterpret_cast<float*>(dAddr + 0xE4) = sy;
    *reinterpret_cast<float*>(dAddr + 0xE8) = 1.0f;
    s.lastScaleX = sx;
    s.lastScaleY = sy;
}

void SetChromaticPanelVisible(const RivalsChromaticPanelSlots& p, bool visible) noexcept {
    SetSlotVisible(p.shadow, visible);
    SetSlotVisible(p.bg, visible);
    SetSlotVisible(p.lineR, visible);
    SetSlotVisible(p.lineG, visible);
    SetSlotVisible(p.lineB, visible);
}

void SetChromaticPanelScale(const RivalsChromaticPanelSlots& p, float sx, float sy) noexcept {
    SetSlotScale(p.shadow, sx, sy);
    SetSlotScale(p.bg, sx, sy);
    SetSlotScale(p.lineR, sx, sy);
    SetSlotScale(p.lineG, sx, sy);
    SetSlotScale(p.lineB, sx, sy);
}

// Applies exact independent 3-channel RGB offsets matching UI/Menu/UIMenuButtonBackground OBJ[15..17]
void SetChromaticPanelPositionOffsetRGB(
    const RivalsChromaticPanelSlots& p,
    float dx,
    float dy,
    float redX,
    float redY,
    float greenX,
    float greenY,
    float blueX,
    float blueY) noexcept {
    SetSlotPositionOffset(p.shadow, dx, dy);
    SetSlotPositionOffset(p.bg, dx, dy);
    SetSlotPositionOffset(p.lineR, dx + redX, dy + redY);
    SetSlotPositionOffset(p.lineG, dx + greenX, dy + greenY);
    SetSlotPositionOffset(p.lineB, dx + blueX, dy + blueY);
}

void SetChromaticPanelColor(
    const RivalsChromaticPanelSlots& p,
    RgbColor fillTint,
    float fillAlpha,
    float outlineAlpha,
    float shadowAlpha) noexcept {
    SetSlotColor(p.shadow, kColorBlack, shadowAlpha);
    SetSlotColor(p.bg, fillTint, fillAlpha);
    SetSlotColor(p.lineR, kColorRedChan, outlineAlpha);
    SetSlotColor(p.lineG, kColorGreenChan, outlineAlpha);
    SetSlotColor(p.lineB, kColorBlueChan, outlineAlpha);
}

void QueryVirtualScreenCanvasSeh(uintptr_t mScreen, float& outVirtW, float& outVirtH) noexcept {
    outVirtW = 1920.0f;
    outVirtH = 1080.0f;
    __try {
        float layoutW = 1920.0f;
        float layoutH = 1080.0f;
        bool  scaleUp = true;
        if (IsPlausibleUserPtr(mScreen)) {
            const uintptr_t screenData = *reinterpret_cast<const uintptr_t*>(mScreen + 0x10ULL);
            if (IsPlausibleUserPtr(screenData)) {
                const float lw = *reinterpret_cast<const float*>(screenData + 0x1CULL);
                const float lh = *reinterpret_cast<const float*>(screenData + 0x20ULL);
                if (std::isfinite(lw) && std::isfinite(lh) && lw >= 320.0f && lh >= 200.0f) {
                    layoutW = lw;
                    layoutH = lh;
                    scaleUp = (*reinterpret_cast<const uint8_t*>(screenData + 0x24ULL) != 0u);
                }
            }
        }

        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kDx11RenderDeviceGlobalPtr);
        if (!IsPlausibleUserPtr(dev)) {
            return;
        }
        const uint32_t screenCount = *reinterpret_cast<const uint32_t*>(dev + 0x30ULL);
        const uintptr_t screens    = *reinterpret_cast<const uintptr_t*>(dev + 0x38ULL);
        if (screenCount == 0u || screenCount > 8u || !IsPlausibleUserPtr(screens)) {
            return;
        }
        const auto* scr     = reinterpret_cast<const uint8_t*>(screens);
        const uint8_t isFs  = *reinterpret_cast<const uint8_t*>(scr + 0x14ULL);
        const uint32_t bbW  = *reinterpret_cast<const uint32_t*>(scr + 0x20ULL);
        const uint32_t bbH  = *reinterpret_cast<const uint32_t*>(scr + 0x24ULL);
        const uint32_t winW = *reinterpret_cast<const uint32_t*>(scr + 0x28ULL);
        const uint32_t winH = *reinterpret_cast<const uint32_t*>(scr + 0x2CULL);
        const bool useWin   = (isFs == 0u && winW >= 320u && winH >= 200u && winW <= 16384u && winH <= 16384u);
        const uint32_t rawW = useWin ? winW : bbW;
        const uint32_t rawH = useWin ? winH : bbH;
        if (rawW < 320u || rawH < 200u || rawW > 16384u || rawH > 16384u) {
            return;
        }

        // Exact mirror of UICppScreen::setupViewport (0x14037C959) + OnUICppScreenSetupViewportMid:
        float virtW = static_cast<float>(rawW);
        float virtH = static_cast<float>(rawH);
        const bool wSmall = (virtW < layoutW);
        if (wSmall) {
            virtH = (layoutW * virtH) / virtW;
            virtW = layoutW;
        }
        const bool hSmall = (virtH < layoutH);
        if (hSmall) {
            virtW = (layoutH * virtW) / virtH;
            virtH = layoutH;
        }
        if (scaleUp && !wSmall && !hSmall && virtW > layoutW && virtH > layoutH) {
            const float scaleX = virtW / layoutW;
            const float scaleY = virtH / layoutH;
            const float scale  = (scaleX < scaleY) ? scaleX : scaleY;
            if (std::isfinite(scale) && scale > 0.0f) {
                virtW /= scale;
                virtH /= scale;
            }
        }
        if (std::isfinite(virtW) && std::isfinite(virtH) && virtW >= 320.0f && virtH >= 200.0f) {
            outVirtW = virtW;
            outVirtH = virtH;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outVirtW = 1920.0f;
        outVirtH = 1080.0f;
    }
}

void SetLetterBoxMode(
    int slotIdx,
    CompositionGuide guide,
    bool visible,
    float virtW,
    float virtH) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount.load(std::memory_order_acquire)) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind != ElementKind::LetterBox) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    if (!visible || (guide != CompositionGuide::Cinemascope239 && guide != CompositionGuide::Portrait45) ||
        !std::isfinite(virtW) || !std::isfinite(virtH) || virtW < 1.0f || virtH < 1.0f) {
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 0.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
        SetSlotVisible(slotIdx, false);
        return;
    }

    // Match PhotoModeCapture::ComputeCenterCropRect across every aspect ratio (4:3, 16:10, 16:9, 21:9, 32:9).
    const float screenAspect = virtW / virtH;
    const float targetAspect = (guide == CompositionGuide::Cinemascope239) ? 2.39f : 0.80f;
    if (targetAspect < screenAspect - 1e-4f) {
        // Pillarbox (left & right bars): e.g. 4:5 Portrait on any landscape, or 2.39:1 on 32:9.
        const float boxW = std::clamp(virtH * targetAspect, 1.0f, virtW);
        SetSlotRect(slotIdx, 0.0f, 0.0f, boxW, virtH);
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 1.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 1;
        SetSlotVisible(slotIdx, true);
    } else if (targetAspect > screenAspect + 1e-4f) {
        // Letterbox (top & bottom bars): e.g. 2.39:1 on 16:9, 16:10, 4:3, or 2560x1080.
        const float boxH = std::clamp(virtW / targetAspect, 1.0f, virtH);
        SetSlotRect(slotIdx, 0.0f, 0.0f, virtW, boxH);
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 1.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
        SetSlotVisible(slotIdx, true);
    } else {
        // Native viewport already matches target aspect: draw no fake bars.
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 0.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
        SetSlotVisible(slotIdx, false);
    }
}

void HideAllPhotoModeLayersExceptToastAndFlash() noexcept {
    // Layer 1: Guides & Scrims
    SetLetterBoxMode(g_layout.letterBox, CompositionGuide::Off, false, 1920.0f, 1080.0f);
    for (int id : g_layout.gridLines) SetSlotVisible(id, false);
    SetSlotVisible(g_layout.headerFade, false);
    SetSlotVisible(g_layout.footerFade, false);
    SetSlotVisible(g_layout.drawerLeftFade, false);

    // Layer 2: Header, Paginator, Combined Visual Optical Compass, Status & Reticle
    SetSlotVisible(g_layout.headerRule, false);
    SetSlotVisible(g_layout.headerRuleFall, false);
    SetSlotVisible(g_layout.headerTitle, false);
    SetSlotVisible(g_layout.headerLbBg, false);
    SetSlotVisible(g_layout.headerLbText, false);
    SetSlotVisible(g_layout.headerLbIcon, false);
    for (int id : g_layout.headerTabPips) SetSlotVisible(id, false);
    SetSlotVisible(g_layout.headerTabHi, false);
    SetSlotVisible(g_layout.headerRbBg, false);
    SetSlotVisible(g_layout.headerRbText, false);
    SetSlotVisible(g_layout.headerRbIcon, false);

    SetSlotVisible(g_layout.compassBackdrop, false);
    SetSlotVisible(g_layout.compassTopRule, false);
    SetSlotVisible(g_layout.compassBotRule, false);
    SetSlotVisible(g_layout.compassSpine, false);
    SetSlotVisible(g_layout.compassFocalFlash, false);
    SetSlotVisible(g_layout.compassApertureFlash, false);
    SetSlotVisible(g_layout.compassIrisBar, false);
    SetSlotVisible(g_layout.compassIrisLeftCap, false);
    SetSlotVisible(g_layout.compassIrisRightCap, false);
    SetSlotVisible(g_layout.compassFocalUnit, false);
    SetSlotVisible(g_layout.compassFocalGlow, false);
    SetSlotVisible(g_layout.compassFocalNeedle, false);
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.compassPrimeTicks[i], false);
        SetSlotVisible(g_layout.compassPrimeLabels[i], false);
    }
    SetSlotVisible(g_layout.compassApertureUnit, false);
    SetSlotVisible(g_layout.compassApertureGlow, false);
    SetSlotVisible(g_layout.compassApertureNeedle, false);
    for (int i = 0; i < kApertureCount; ++i) {
        SetSlotVisible(g_layout.compassApertureTicks[i], false);
        SetSlotVisible(g_layout.compassApertureLabels[i], false);
    }
    SetSlotVisible(g_layout.compassFocusText, false);
    SetSlotVisible(g_layout.compassEvText, false);

    SetSlotVisible(g_layout.statusModeText, false);
    SetSlotVisible(g_layout.statusStateText, false);
    for (int id : g_layout.reticleCorners) { SetSlotVisible(id, false); SetSlotColor(id, kColorWhite, 0.0f); }
    SetSlotVisible(g_layout.reticleCenterDot, false);
    SetSlotColor(g_layout.reticleCenterDot, kColorWhite, 0.0f);
    for (int id : g_layout.horizonRef) { SetSlotVisible(id, false); SetSlotColor(id, kColorWhite, 0.0f); }
    for (int id : g_layout.horizonBars) { SetSlotVisible(id, false); SetSlotColor(id, kColorWhite, 0.0f); }

    // Layer 3: Borderless Settings List
    SetChromaticPanelVisible(g_layout.drawerSel, false);
    SetSlotVisible(g_layout.drawerSelFlash, false);
    SetSlotVisible(g_layout.drawerSelLabel, false);
    SetSlotVisible(g_layout.drawerSelLeftArrow, false);
    SetSlotVisible(g_layout.drawerSelRightArrow, false);
    SetSlotVisible(g_layout.drawerSelSliderTrack, false);
    SetSlotVisible(g_layout.drawerSelSliderFill, false);
    SetSlotVisible(g_layout.drawerSelSliderZeroTick, false);
    SetSlotVisible(g_layout.drawerSelSliderVal, false);
    SetSlotVisible(g_layout.drawerScrollUp, false);
    SetSlotVisible(g_layout.drawerScrollDown, false);
    for (const auto& r : g_layout.drawerRows) {
        SetSlotVisible(r.label, false);
        SetSlotVisible(r.value, false);
        SetSlotVisible(r.lockIcon, false);
    }

    // Layer 4: Footer & Prompts
    SetSlotVisible(g_layout.footerRule, false);
    SetSlotVisible(g_layout.footerRuleFall, false);
    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        SetSlotVisible(g_layout.promptKeyBg[i], false);
        SetSlotVisible(g_layout.promptKeyText[i], false);
        SetSlotVisible(g_layout.promptKeyIcon[i], false);
        SetSlotVisible(g_layout.promptLabelText[i], false);
    }
}

void ApplyToastAndShutterFlash(
    const char* toastMsg,
    float toastAlpha,
    float toastFlashAlpha,
    float toastSlideProgress,
    float shutterFlashAlpha) noexcept {
    // Exact SharedTier1NotificationOneLineWidget top-center bilateral-fading banner
    const bool showToast = (toastMsg != nullptr && toastMsg[0] != '\0' && toastAlpha > 0.01f);
    SetSlotVisible(g_layout.toastBg, showToast);
    SetSlotVisible(g_layout.toastTopShadow, showToast);
    SetSlotVisible(g_layout.toastBotShadow, showToast);
    SetSlotVisible(g_layout.toastTopLine, showToast);
    SetSlotVisible(g_layout.toastBotLine, showToast);
    SetSlotVisible(g_layout.toastFlash, showToast && toastFlashAlpha > 0.005f);
    SetSlotVisible(g_layout.toastText, showToast);

    if (showToast) {
        const float slideY = (1.0f - std::clamp(toastSlideProgress, 0.0f, 1.0f)) * -18.0f;
        SetSlotPositionOffset(g_layout.toastBg,        0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastTopShadow, 0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastBotShadow, 0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastTopLine,   0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastBotLine,   0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastFlash,     0.0f, slideY);
        SetSlotPositionOffset(g_layout.toastText,      0.0f, slideY);

        SetSlotColor(g_layout.toastBg,        kColorBlack, 0.52f * toastAlpha);
        SetSlotColor(g_layout.toastTopShadow, kColorBlack, 0.28f * toastAlpha);
        SetSlotColor(g_layout.toastBotShadow, kColorBlack, 0.28f * toastAlpha);
        SetSlotColor(g_layout.toastTopLine,   kColorWhite, 0.45f * toastAlpha);
        SetSlotColor(g_layout.toastBotLine,   kColorWhite, 0.45f * toastAlpha);
        if (toastFlashAlpha > 0.005f) {
            SetSlotColor(g_layout.toastFlash, kColorWhite, toastFlashAlpha * toastAlpha);
        }
        SetSlotColor(g_layout.toastText, kColorWhite, 1.00f * toastAlpha);
        SetSlotText(g_layout.toastText, toastMsg);
    }

    // Camera Shutter White Flash Overlay (fires strictly AFTER capture completes)
    const bool showFlash = (shutterFlashAlpha > 0.005f);
    SetSlotVisible(g_layout.shutterFlash, showFlash);
    if (showFlash) {
        SetSlotColor(g_layout.shutterFlash, kColorWhite, shutterFlashAlpha);
    }
}

float ComputeFrameDeltaSeconds(int64_t nowQpc) noexcept {
    float dt = 1.0f / 60.0f;
    if (g_anim.lastQpc > 0 && g_qpcFreq > 0 && nowQpc > g_anim.lastQpc) {
        const double raw = static_cast<double>(nowQpc - g_anim.lastQpc) / static_cast<double>(g_qpcFreq);
        dt = std::clamp(static_cast<float>(raw), 0.0005f, 0.05f);
    }
    g_anim.lastQpc = nowQpc;
    return dt;
}

void AdvanceUiAnimations(const PhotoModeUiViewModel& vm, float dt) noexcept {
    if (g_pendingShutterFlash.exchange(false, std::memory_order_acq_rel)) {
        g_anim.shutterFlashAlpha = 0.62f;
    }
    // Auto-fire camera shutter flash right when capture completes (hideAllForCapture true -> false)
    if (g_anim.wasHideAllForCapture && !vm.hideAllForCapture) {
        g_anim.shutterFlashAlpha = 0.62f;
    }
    g_anim.wasHideAllForCapture = vm.hideAllForCapture;

    if (g_anim.shutterFlashAlpha > 0.001f) {
        g_anim.shutterFlashAlpha *= std::exp(-12.0f * dt);
        if (g_anim.shutterFlashAlpha < 0.004f) {
            g_anim.shutterFlashAlpha = 0.0f;
        }
    }

    if (!vm.active) {
        g_anim.wasActive                 = false;
        g_anim.wasDrawerShown            = false;
        g_anim.hudProgress               = 0.0f;
        g_anim.drawerProgress            = 0.0f;
        g_anim.selAnimTimer              = 1.0f;
        g_anim.bgAnimClock               = 0.0f;
        g_anim.compassFocalInit          = false;
        g_anim.compassFocalFlashAlpha    = 0.0f;
        g_anim.compassApertureInit       = false;
        g_anim.compassApertureFlashAlpha = 0.0f;
        g_anim.focusLockPulse            = 0.0f;
        g_anim.focusTagActivity          = 0.0f;
        g_anim.evActivity                = 0.0f;
        g_anim.focusQuietTimer           = 1.0f;
        g_anim.focusPendingLock          = false;
        g_anim.lastTab                   = -1;
        g_anim.lastSelectedRow           = -1;
        g_anim.lastPrimeIndex            = -1;
        g_anim.lastApertureIndex         = -1;
        g_anim.lastFocusDist             = -1.0f;
        g_anim.lastAfLocked              = false;
        g_anim.lastExposureEv            = 0.0f;
        return;
    }

    const bool justEntered = !g_anim.wasActive;
    g_anim.wasActive       = true;
    const int primeIdx     = std::clamp(vm.activePrimeIndex, 0, PhotoModeUiViewModel::kPrimeCount - 1);
    const int apIdx        = FindNearestApertureIndex(vm.fStop);
    const int kTabCount    = static_cast<int>(PhotoModeTab::Count);
    const int curTab       = std::clamp(static_cast<int>(vm.activeTab), 0, kTabCount - 1);
    const int totalRows    = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
    const int selIdx       = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : 0;

    if (justEntered) {
        g_anim.hudProgress               = 0.0f;
        g_anim.drawerProgress            = 0.0f;
        g_anim.selAnimTimer              = 0.0f;
        g_anim.bgAnimClock               = 0.0f;
        g_anim.compassFocalInit          = false;
        g_anim.compassFocalFlashAlpha    = 0.0f;
        g_anim.compassApertureInit       = false;
        g_anim.compassApertureFlashAlpha = 0.0f;
        g_anim.focusLockPulse            = 0.75f; // Crisp optical acquire pulse on Photo Mode entry
        g_anim.focusTagActivity          = 0.85f;
        g_anim.evActivity                = 0.0f;
        g_anim.focusQuietTimer           = 1.0f;
        g_anim.focusPendingLock          = false;
        g_anim.lastTab                   = curTab;
        g_anim.lastSelectedRow           = selIdx;
        g_anim.lastPrimeIndex            = primeIdx;
        g_anim.lastApertureIndex         = apIdx;
        g_anim.lastFocusDist             = vm.focusDistanceMeters;
        g_anim.lastFocusMode             = vm.focusMode;
        g_anim.lastAfLocked              = vm.afLocked;
        g_anim.lastExposureEv            = vm.exposureEv;
    }

    // Master HUD chrome fade/slide (180ms open, 140ms hide)
    const bool wantHud = !vm.hideUi;
    if (wantHud) {
        g_anim.hudProgress = std::min(1.0f, g_anim.hudProgress + dt / 0.18f);
    } else {
        g_anim.hudProgress = std::max(0.0f, g_anim.hudProgress - dt / 0.14f);
    }

    // Left borderless settings list open/close transition (180ms open, 140ms close)
    const bool wantDrawer = wantHud && vm.showEffectsDrawer;
    bool restartSelectionSeq = false;
    if (wantDrawer && !g_anim.wasDrawerShown) {
        restartSelectionSeq = true;
    }
    g_anim.wasDrawerShown = wantDrawer;
    if (wantDrawer) {
        g_anim.drawerProgress = std::min(1.0f, g_anim.drawerProgress + dt / 0.18f);
    } else {
        g_anim.drawerProgress = std::max(0.0f, g_anim.drawerProgress - dt / 0.14f);
    }

    // Crisp vanilla tab switch & row switch: ZERO sliding, ZERO paginator/page-swap animation.
    // Every selection change restarts the exact shipped 500ms UIMenuButtonBackground unfold/recoil + 4 looping tracks at t = 0.
    if (curTab != g_anim.lastTab) {
        g_anim.lastTab         = curTab;
        g_anim.lastSelectedRow = selIdx;
        restartSelectionSeq    = true;
    } else if (selIdx != g_anim.lastSelectedRow) {
        g_anim.lastSelectedRow = selIdx;
        restartSelectionSeq    = true;
    }

    if (restartSelectionSeq) {
        g_anim.selAnimTimer = 0.0f;
        g_anim.bgAnimClock  = 0.0f;
    } else {
        g_anim.selAnimTimer = std::min(1.0f, g_anim.selAnimTimer + dt);
        g_anim.bgAnimClock  = std::fmod(g_anim.bgAnimClock + dt, 24.0f); // LCM(1s, 3s, 8s) = 24s continuous loop.
    }

    // Combined Visual Optical Compass: detect Focal Length (D-Pad Up/Down or drawer) & Aperture (D-Pad Left/Right or drawer) changes.
    if (g_anim.lastPrimeIndex >= 0 && primeIdx != g_anim.lastPrimeIndex) {
        g_anim.compassFocalFlashAlpha = 0.90f;
    }
    g_anim.lastPrimeIndex = primeIdx;

    if (g_anim.lastApertureIndex >= 0 && apIdx != g_anim.lastApertureIndex) {
        g_anim.compassApertureFlashAlpha = 0.90f;
    }
    g_anim.lastApertureIndex = apIdx;

    // Mirrorless optical focus-lock feedback:
    //   - Mode switch (Auto <-> Car <-> Manual) or AF-L toggle: immediate crisp contraction + frost glint
    //   - Auto/Car panning (distance changing): brighten micro focus tag & arm lock confirmation; fire crisp lock contraction when settled (~85ms)
    //   - AF-L recompose (planar Z changing while orbiting/panning): calmly brighten distance readout without re-hunting pulse
    //   - Manual Focus adjusting: immediate live tactile response & bright distance readout
    const float focusDistDelta =
        (g_anim.lastFocusDist > 0.0f) ? std::fabs(vm.focusDistanceMeters - g_anim.lastFocusDist) : 0.0f;
    const bool focusModeChanged = (vm.focusMode != g_anim.lastFocusMode) ||
                                  (vm.afLocked != g_anim.lastAfLocked);
    const bool focusDistChanged = (focusDistDelta > 0.08f);
    const bool manualSpotLock   = g_pendingFocusLockPulse.exchange(false, std::memory_order_acq_rel);
    if (manualSpotLock || focusModeChanged) {
        g_anim.focusLockPulse   = 1.0f;
        g_anim.focusTagActivity = 1.0f;
        g_anim.focusQuietTimer  = 1.0f;
        g_anim.focusPendingLock = false;
    } else if (focusDistChanged) {
        g_anim.focusTagActivity = 1.0f;
        g_anim.focusQuietTimer  = 0.0f;
        if (vm.focusMode == PhotoModeFocusMode::Manual) {
            g_anim.focusLockPulse   = std::max(g_anim.focusLockPulse, 0.55f);
            g_anim.focusPendingLock = false;
        } else if (vm.afLocked) {
            g_anim.focusPendingLock = false;
        } else {
            g_anim.focusLockPulse   = std::max(g_anim.focusLockPulse, 0.24f);
            g_anim.focusPendingLock = true;
        }
    } else {
        g_anim.focusQuietTimer = std::min(1.0f, g_anim.focusQuietTimer + dt);
        if (g_anim.focusPendingLock && g_anim.focusQuietTimer >= 0.085f) {
            g_anim.focusLockPulse   = 1.0f;
            g_anim.focusTagActivity = 1.0f;
            g_anim.focusPendingLock = false;
        }
    }
    g_anim.lastFocusDist = vm.focusDistanceMeters;
    g_anim.lastFocusMode = vm.focusMode;
    g_anim.lastAfLocked  = vm.afLocked;

    if (std::fabs(vm.exposureEv - g_anim.lastExposureEv) > 0.02f) {
        g_anim.evActivity = 1.0f;
    }
    g_anim.lastExposureEv = vm.exposureEv;

    if (g_anim.compassFocalFlashAlpha > 0.001f) {
        g_anim.compassFocalFlashAlpha *= std::exp(-8.5f * dt);
        if (g_anim.compassFocalFlashAlpha < 0.004f) g_anim.compassFocalFlashAlpha = 0.0f;
    }
    if (g_anim.compassApertureFlashAlpha > 0.001f) {
        g_anim.compassApertureFlashAlpha *= std::exp(-8.5f * dt);
        if (g_anim.compassApertureFlashAlpha < 0.004f) g_anim.compassApertureFlashAlpha = 0.0f;
    }
    if (g_anim.focusLockPulse > 0.001f) {
        g_anim.focusLockPulse *= std::exp(-7.2f * dt);
        if (g_anim.focusLockPulse < 0.004f) g_anim.focusLockPulse = 0.0f;
    }
    if (g_anim.focusTagActivity > 0.001f) {
        g_anim.focusTagActivity *= std::exp(-1.8f * dt);
        if (g_anim.focusTagActivity < 0.004f) g_anim.focusTagActivity = 0.0f;
    }
    if (g_anim.evActivity > 0.001f) {
        g_anim.evActivity *= std::exp(-2.2f * dt);
        if (g_anim.evActivity < 0.004f) g_anim.evActivity = 0.0f;
    }

    // Smooth damped compass needle & iris bar glide (exp(-24 * dt))
    const float compassSmooth = ExpSmoothFactor(24.0f, dt);
    const float targetFocalX  = static_cast<float>(primeIdx - 5) * kCompassFocalPitch;
    if (!g_anim.compassFocalInit) {
        g_anim.compassFocalSmoothX = targetFocalX;
        g_anim.compassFocalInit    = true;
    } else {
        g_anim.compassFocalSmoothX += (targetFocalX - g_anim.compassFocalSmoothX) * compassSmooth;
        if (std::fabs(targetFocalX - g_anim.compassFocalSmoothX) < 0.08f) {
            g_anim.compassFocalSmoothX = targetFocalX;
        }
    }

    const float targetApX   = static_cast<float>(apIdx - 4) * kCompassAperturePitch;
    const float apNorm      = static_cast<float>(apIdx) / static_cast<float>(kApertureCount - 1);
    const float targetIrisW = 456.0f - apNorm * 408.0f; // Wide open f/1.4 -> 456px; stopped down f/22 -> 48px
    if (!g_anim.compassApertureInit) {
        g_anim.compassApertureSmoothX     = targetApX;
        g_anim.compassApertureIrisSmoothW = targetIrisW;
        g_anim.compassApertureInit        = true;
    } else {
        g_anim.compassApertureSmoothX     += (targetApX - g_anim.compassApertureSmoothX) * compassSmooth;
        g_anim.compassApertureIrisSmoothW += (targetIrisW - g_anim.compassApertureIrisSmoothW) * compassSmooth;
        if (std::fabs(targetApX - g_anim.compassApertureSmoothX) < 0.08f) {
            g_anim.compassApertureSmoothX = targetApX;
        }
        if (std::fabs(targetIrisW - g_anim.compassApertureIrisSmoothW) < 0.2f) {
            g_anim.compassApertureIrisSmoothW = targetIrisW;
        }
    }
}

void ApplyLiveVisualsToEntities(
    const PhotoModeUiViewModel& vm,
    float dt,
    float virtW,
    float virtH,
    bool hasToast,
    const char* toastMsg,
    float toastFadeAlpha,
    float toastFlashAlpha,
    float toastSlideProgress) noexcept {
    if (!g_layout.built) {
        return;
    }

    AdvanceUiAnimations(vm, dt);

    if (!vm.active) {
        HideAllPhotoModeLayersExceptToastAndFlash();
        ApplyToastAndShutterFlash(
            hasToast ? toastMsg : "",
            toastFadeAlpha,
            toastFlashAlpha,
            toastSlideProgress,
            g_anim.shutterFlashAlpha);
        return;
    }

    const float hudEase      = EaseOutCubic(g_anim.hudProgress);
    const float drawerEase   = EaseOutCubic(g_anim.drawerProgress);
    const bool showHudChrome = (hudEase > 0.01f);
    const bool showDrawer    = (drawerEase > 0.01f);
    const bool useMenuTex    = g_layout.hasMenuTextures;
    const bool use360Icons   = vm.usingController && g_layout.has360ButtonIcons;
    const bool usePcIcons    = !vm.usingController && g_layout.hasPcButtonIcons;

    const float headerSlideY = (1.0f - hudEase) * -24.0f;
    const float footerSlideY = (1.0f - hudEase) *  24.0f;
    const float drawerSlideX = (1.0f - drawerEase) * -36.0f;

    // ------------------------------------------------------------------------
    // Layer 1: Composition Guides + ALL Background Scrims (strictly BEHIND Layers 2/3/4)
    // ------------------------------------------------------------------------
    const bool showLetterBox =
        (vm.guide == CompositionGuide::Cinemascope239 || vm.guide == CompositionGuide::Portrait45);
    SetLetterBoxMode(g_layout.letterBox, vm.guide, showLetterBox, virtW, virtH);

    const bool showGrid =
        (vm.guide == CompositionGuide::RuleOfThirds || vm.guide == CompositionGuide::GoldenRatio);
    if (showGrid) {
        const float ratioA = (vm.guide == CompositionGuide::GoldenRatio) ? 0.382f : (1.0f / 3.0f);
        const float ratioB = 1.0f - ratioA;
        SetSlotAnchor(g_layout.gridLines[0], ratioA, 0.5f);
        SetSlotRect(g_layout.gridLines[0], 0.0f, 0.0f, 2.0f, virtH);
        SetSlotAnchor(g_layout.gridLines[1], ratioB, 0.5f);
        SetSlotRect(g_layout.gridLines[1], 0.0f, 0.0f, 2.0f, virtH);
        SetSlotAnchor(g_layout.gridLines[2], 0.5f, ratioA);
        SetSlotRect(g_layout.gridLines[2], 0.0f, 0.0f, virtW, 2.0f);
        SetSlotAnchor(g_layout.gridLines[3], 0.5f, ratioB);
        SetSlotRect(g_layout.gridLines[3], 0.0f, 0.0f, virtW, 2.0f);
    }
    for (int id : g_layout.gridLines) {
        SetSlotVisible(id, showGrid);
    }

    SetSlotVisible(g_layout.headerFade, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.footerFade, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.drawerLeftFade, showDrawer && useMenuTex);
    if (showHudChrome && useMenuTex) {
        SetSlotPositionOffset(g_layout.headerFade, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerFade, kColorBlack, 0.50f * hudEase);
        SetSlotPositionOffset(g_layout.footerFade, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerFade, kColorBlack, 0.50f * hudEase);
    }
    if (showDrawer && useMenuTex) {
        SetSlotColor(g_layout.drawerLeftFade, kColorBlack, 0.50f * hudEase * drawerEase);
    }

    // ------------------------------------------------------------------------
    // Layer 2: Exact Vanilla Pure-White Header, Instant-Snap Paginator,
    //          Unified Dual-Axis Visual Optical Compass, Top-Right Status & Reticle
    // ------------------------------------------------------------------------
    SetSlotVisible(g_layout.headerRule, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.headerRuleFall, showHudChrome && !useMenuTex);
    SetSlotVisible(g_layout.headerTitle, showHudChrome);
    SetSlotVisible(g_layout.statusModeText, showHudChrome);
    SetSlotVisible(g_layout.statusStateText, showHudChrome);

    const int tabIdx       = std::clamp(static_cast<int>(vm.activeTab), 0, static_cast<int>(PhotoModeTab::Count) - 1);
    const float pagerAlpha = hudEase * drawerEase;
    const bool showPager   = (pagerAlpha > 0.01f);
    // Exact MenuOverlayWidget TabLeftButtonPrompt spacing:
    //   Controller (LB 40px): pips start at X=238 (RB at X=328); fallback (LB pill 40px): pips start at X=244 (RB at X=340);
    //   PC ("Page Up" 78px visible ButtonText pill): pips start at X=282 ("Page Down" at X=378).
    const float pipsStartX = vm.usingController ? (use360Icons ? 238.0f : 244.0f) : 282.0f;

    SetSlotVisible(g_layout.headerLbIcon, showPager && use360Icons);
    SetSlotVisible(g_layout.headerLbBg,   showPager && !use360Icons);
    SetSlotVisible(g_layout.headerLbText, showPager && !use360Icons);
    SetSlotVisible(g_layout.headerRbIcon, showPager && use360Icons);
    SetSlotVisible(g_layout.headerRbBg,   showPager && !use360Icons);
    SetSlotVisible(g_layout.headerRbText, showPager && !use360Icons);
    SetSlotVisible(g_layout.headerTabHi,  showPager && useMenuTex);
    for (int t = 0; t < static_cast<int>(PhotoModeTab::Count); ++t) {
        SetSlotVisible(g_layout.headerTabPips[t], showPager && useMenuTex);
        if (showPager && useMenuTex) {
            SetSlotRect(g_layout.headerTabPips[t], pipsStartX + static_cast<float>(t) * 30.0f, 122.0f, 24.0f, 24.0f);
            SetSlotPositionOffset(g_layout.headerTabPips[t], 0.0f, headerSlideY);
            SetSlotColor(g_layout.headerTabPips[t], kColorWhite, 0.50f * pagerAlpha);
        }
    }
    if (showPager && useMenuTex) {
        // Exact MenuOverlayWidget OBJ[6]: INSTANT 0ms snap to activeTab * 30.0 (ZERO gliding)
        SetSlotRect(g_layout.headerTabHi, pipsStartX, 122.0f, 24.0f, 24.0f);
        SetSlotPositionOffset(g_layout.headerTabHi, static_cast<float>(tabIdx) * 30.0f, headerSlideY);
        SetSlotColor(g_layout.headerTabHi, kColorWhite, 1.00f * pagerAlpha);
    }

    for (int id : g_layout.reticleCorners) SetSlotVisible(id, showHudChrome);
    SetSlotVisible(g_layout.reticleCenterDot, showHudChrome);
    for (int id : g_layout.horizonRef) SetSlotVisible(id, showHudChrome);
    for (int id : g_layout.horizonBars) SetSlotVisible(id, showHudChrome);
    if (!showHudChrome) {
        for (int id : g_layout.reticleCorners) SetSlotColor(id, kColorWhite, 0.0f);
        SetSlotColor(g_layout.reticleCenterDot, kColorWhite, 0.0f);
        for (int id : g_layout.horizonRef) SetSlotColor(id, kColorWhite, 0.0f);
        for (int id : g_layout.horizonBars) SetSlotColor(id, kColorWhite, 0.0f);
    }

    // Combined Visual Optical Compass visibility
    SetSlotVisible(g_layout.compassBackdrop,      showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassTopRule,       showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassBotRule,       showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassSpine,         showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassFocalFlash,    showHudChrome && useMenuTex && g_anim.compassFocalFlashAlpha > 0.005f);
    SetSlotVisible(g_layout.compassApertureFlash, showHudChrome && useMenuTex && g_anim.compassApertureFlashAlpha > 0.005f);
    SetSlotVisible(g_layout.compassIrisBar,       showHudChrome);
    SetSlotVisible(g_layout.compassIrisLeftCap,   showHudChrome);
    SetSlotVisible(g_layout.compassIrisRightCap,  showHudChrome);
    SetSlotVisible(g_layout.compassFocalUnit,     showHudChrome);
    SetSlotVisible(g_layout.compassFocalGlow,     showHudChrome);
    SetSlotVisible(g_layout.compassFocalNeedle,   showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassApertureUnit,  showHudChrome);
    SetSlotVisible(g_layout.compassApertureGlow,  showHudChrome);
    SetSlotVisible(g_layout.compassApertureNeedle, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.compassFocusText,     showHudChrome);
    SetSlotVisible(g_layout.compassEvText,        showHudChrome);

    const int primeIdx = std::clamp(vm.activePrimeIndex, 0, PhotoModeUiViewModel::kPrimeCount - 1);
    const int apIdx    = FindNearestApertureIndex(vm.fStop);

    auto evalScaleNeighborAlpha = [](int dist) noexcept -> float {
        switch (dist) {
            case 0:  return 1.00f;
            case 1:  return 0.62f;
            case 2:  return 0.42f;
            case 3:  return 0.28f;
            default: return 0.20f;
        }
    };

    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.compassPrimeTicks[i], showHudChrome);
        SetSlotVisible(g_layout.compassPrimeLabels[i], showHudChrome);
        if (showHudChrome) {
            const int dist      = std::abs(i - primeIdx);
            const float lblA    = evalScaleNeighborAlpha(dist);
            const float tickA   = (dist == 0) ? 1.00f : (kPrimeIsMajor[i] ? std::max(0.26f, lblA * 0.78f) : std::max(0.18f, lblA * 0.56f));
            const RgbColor col  = (dist == 0) ? kColorWhite : kColorSoftWhite;
            SetSlotPositionOffset(g_layout.compassPrimeTicks[i], 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.compassPrimeLabels[i], 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassPrimeTicks[i], col, tickA * hudEase);
            SetSlotColor(g_layout.compassPrimeLabels[i], col, lblA * hudEase);
        }
    }

    for (int i = 0; i < kApertureCount; ++i) {
        SetSlotVisible(g_layout.compassApertureTicks[i], showHudChrome);
        SetSlotVisible(g_layout.compassApertureLabels[i], showHudChrome);
        if (showHudChrome) {
            const int dist      = std::abs(i - apIdx);
            const float lblA    = evalScaleNeighborAlpha(dist);
            const float tickA   = (dist == 0) ? 1.00f : (kApertureIsMajor[i] ? std::max(0.26f, lblA * 0.78f) : std::max(0.18f, lblA * 0.56f));
            const RgbColor col  = (dist == 0) ? kColorWhite : kColorSoftWhite;
            SetSlotPositionOffset(g_layout.compassApertureTicks[i], 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.compassApertureLabels[i], 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassApertureTicks[i], col, tickA * hudEase);
            SetSlotColor(g_layout.compassApertureLabels[i], col, lblA * hudEase);
        }
    }

    if (showHudChrome) {
        SetSlotPositionOffset(g_layout.headerRule, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerRule, kColorWhite, 0.50f * hudEase);
        SetSlotPositionOffset(g_layout.headerRuleFall, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerRuleFall, kColorWhite, 0.50f * hudEase);

        // Pure white {1,1,1} @ 1.00 Top-Left Header Breadcrumb (never occluded by dark scrim)
        SetSlotPositionOffset(g_layout.headerTitle, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerTitle, kColorWhite, 1.00f * hudEase);
        SetSlotText(g_layout.headerTitle, vm.showEffectsDrawer ? kTabBreadcrumbTitles[tabIdx] : "PHOTO MODE");

        if (showPager) {
            // Static pure white LB/RB at exact vanilla coordinates (ZERO bumper nudge/kick)
            SetSlotPositionOffset(g_layout.headerLbIcon, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerLbBg,   0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerLbText, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbIcon, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbBg,   0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbText, 0.0f, headerSlideY);

            SetSlotColor(g_layout.headerLbIcon, kColorWhite, 1.00f * pagerAlpha);
            SetSlotColor(g_layout.headerLbBg,   kColorWhite, 1.00f * pagerAlpha);
            SetSlotColor(g_layout.headerLbText, kColorBlack, 1.00f * pagerAlpha);
            SetSlotColor(g_layout.headerRbIcon, kColorWhite, 1.00f * pagerAlpha);
            SetSlotColor(g_layout.headerRbBg,   kColorWhite, 1.00f * pagerAlpha);
            SetSlotColor(g_layout.headerRbText, kColorBlack, 1.00f * pagerAlpha);

            if (!use360Icons) {
                const float lbVisW = vm.usingController ? 40.0f : 78.0f;
                const float rbX    = vm.usingController ? 340.0f : 378.0f;
                const float rbVisW = vm.usingController ? 40.0f : 100.0f;
                SetSlotRect(g_layout.headerLbBg,   kMarginX - kNineSliceBleed, 114.0f, lbVisW + 2.0f * kNineSliceBleed, 42.0f);
                SetSlotRect(g_layout.headerLbText, kMarginX + 2.0f,            118.0f, lbVisW - 4.0f,                   32.0f);
                SetSlotRect(g_layout.headerRbBg,   rbX - kNineSliceBleed,      114.0f, rbVisW + 2.0f * kNineSliceBleed, 42.0f);
                SetSlotRect(g_layout.headerRbText, rbX + 2.0f,                 118.0f, rbVisW - 4.0f,                   32.0f);
                SetSlotText(g_layout.headerLbText, vm.usingController ? "LB" : "Page Up");
                SetSlotText(g_layout.headerRbText, vm.usingController ? "RB" : "Page Down");
            }
        }

        // Combined Visual Optical Compass: Housing, Spine, Dual Needles, Iris Bar & Active Track Flashes
        const float focalBoost = g_anim.compassFocalFlashAlpha;
        const float apBoost    = g_anim.compassApertureFlashAlpha;
        const float spineBoost = std::max(focalBoost, apBoost);

        if (useMenuTex) {
            SetSlotPositionOffset(g_layout.compassBackdrop, 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassBackdrop, kColorBlack, 0.44f * hudEase);
            SetSlotPositionOffset(g_layout.compassTopRule, 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassTopRule, kColorWhite, (0.22f + focalBoost * 0.30f) * hudEase);
            SetSlotPositionOffset(g_layout.compassBotRule, 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassBotRule, kColorWhite, (0.22f + apBoost * 0.30f) * hudEase);
            SetSlotPositionOffset(g_layout.compassSpine, 0.0f, headerSlideY);
            SetSlotColor(g_layout.compassSpine, kColorWhite, std::min(1.0f, 0.55f + spineBoost * 0.45f) * hudEase);

            if (focalBoost > 0.005f) {
                SetSlotPositionOffset(g_layout.compassFocalFlash, 0.0f, headerSlideY);
                SetSlotColor(g_layout.compassFocalFlash, kColorIceFrost, focalBoost * 0.36f * hudEase);
            }
            if (apBoost > 0.005f) {
                SetSlotPositionOffset(g_layout.compassApertureFlash, 0.0f, headerSlideY);
                SetSlotColor(g_layout.compassApertureFlash, kColorIceFrost, apBoost * 0.36f * hudEase);
            }
        }

        // Symmetric DoF-Aperture Iris Bar along central horizon spine (widens at f/1.4, stops down at f/22)
        const float irisW     = g_anim.compassApertureIrisSmoothW;
        const float irisHalfW = irisW * 0.5f;
        SetSlotRect(g_layout.compassIrisBar, 0.0f, kCompassSpineY, irisW, 3.0f);
        SetSlotPositionOffset(g_layout.compassIrisBar, 0.0f, headerSlideY);
        SetSlotColor(g_layout.compassIrisBar, (apBoost > 0.12f) ? kColorWhite : kColorIceFrost, std::min(1.0f, 0.84f + apBoost * 0.16f) * hudEase);
        SetSlotPositionOffset(g_layout.compassIrisLeftCap,  -irisHalfW, headerSlideY);
        SetSlotPositionOffset(g_layout.compassIrisRightCap,  irisHalfW, headerSlideY);
        SetSlotColor(g_layout.compassIrisLeftCap,  kColorWhite, std::min(1.0f, 0.88f + apBoost * 0.12f) * hudEase);
        SetSlotColor(g_layout.compassIrisRightCap, kColorWhite, std::min(1.0f, 0.88f + apBoost * 0.12f) * hudEase);

        // Scale unit caps ("mm" upper-left, "f/" lower-left)
        SetSlotPositionOffset(g_layout.compassFocalUnit, 0.0f, headerSlideY);
        SetSlotColor(g_layout.compassFocalUnit, (focalBoost > 0.12f) ? kColorWhite : kColorSoftWhite, std::min(1.0f, 0.48f + focalBoost * 0.45f) * hudEase);
        SetSlotPositionOffset(g_layout.compassApertureUnit, 0.0f, headerSlideY);
        SetSlotColor(g_layout.compassApertureUnit, (apBoost > 0.12f) ? kColorWhite : kColorSoftWhite, std::min(1.0f, 0.48f + apBoost * 0.45f) * hudEase);

        // Gliding frosted numeral highlights & dual opposing pointer needles
        SetSlotPositionOffset(g_layout.compassFocalGlow, g_anim.compassFocalSmoothX, headerSlideY);
        SetSlotColor(g_layout.compassFocalGlow, kColorIceFrost, (0.24f + focalBoost * 0.28f) * hudEase);
        if (useMenuTex) {
            SetSlotPositionOffset(g_layout.compassFocalNeedle, g_anim.compassFocalSmoothX, headerSlideY);
            SetSlotColor(g_layout.compassFocalNeedle, kColorWhite, 1.00f * hudEase);
        }

        SetSlotPositionOffset(g_layout.compassApertureGlow, g_anim.compassApertureSmoothX, headerSlideY);
        SetSlotColor(g_layout.compassApertureGlow, kColorIceFrost, (0.24f + apBoost * 0.28f) * hudEase);
        if (useMenuTex) {
            SetSlotPositionOffset(g_layout.compassApertureNeedle, g_anim.compassApertureSmoothX, headerSlideY);
            SetSlotColor(g_layout.compassApertureNeedle, kColorWhite, 1.00f * hudEase);
        }

        // Symmetrical Compass Flanks: Left = Focus ("AF 3.4m" / "AFL 3.4m" / "CAR 4.5m" / "MF 6.0m" / "AFL INF"), Right = Exposure ("0.0 EV" / "+0.3 EV")
        const bool isAfLocked    = (vm.focusMode == PhotoModeFocusMode::Auto) && vm.afLocked;
        const char* focusModeTag = isAfLocked ? "AFL" : "AF";
        if (vm.focusMode == PhotoModeFocusMode::Car) {
            focusModeTag = "CAR";
        } else if (vm.focusMode == PhotoModeFocusMode::Manual) {
            focusModeTag = "MF";
        }
        const float focusDistClamped = std::max(0.1f, vm.focusDistanceMeters);
        char focusBuf[32]{};
        if (!vm.dofEnabled) {
            std::snprintf(focusBuf, sizeof(focusBuf), "DOF OFF");
        } else if (focusDistClamped >= 99.5f) {
            std::snprintf(focusBuf, sizeof(focusBuf), "%s INF", focusModeTag);
        } else {
            std::snprintf(focusBuf, sizeof(focusBuf), "%s %.1fm", focusModeTag, focusDistClamped);
        }
        const float focusAct    = g_anim.focusTagActivity;
        const RgbColor focusCol = isAfLocked
                                      ? LerpColor(kColorIceFrost, kColorWhite, focusAct * 0.5f)
                                      : LerpColor(kColorSoftWhite, kColorWhite, focusAct);
        const float focusBaseA  = isAfLocked ? (0.90f + focusAct * 0.10f) : (0.62f + focusAct * 0.36f);
        const float focusA      = std::min(1.0f, focusBaseA) * hudEase;
        SetSlotPositionOffset(g_layout.compassFocusText, 0.0f, headerSlideY);
        SetSlotColor(g_layout.compassFocusText, focusCol, focusA);
        SetSlotText(g_layout.compassFocusText, focusBuf);

        const bool evNonZero = (std::fabs(vm.exposureEv) >= 0.05f);
        char evBuf[32]{};
        if (evNonZero) {
            std::snprintf(evBuf, sizeof(evBuf), "%+.1f EV", vm.exposureEv);
        } else {
            std::snprintf(evBuf, sizeof(evBuf), "0.0 EV");
        }
        const float evAct    = g_anim.evActivity;
        const float evBaseA  = evNonZero ? 0.95f : (0.52f + evAct * 0.43f);
        const RgbColor evCol = evNonZero ? LerpColor(kColorWhite, kColorIceFrost, evAct * 0.5f)
                                         : LerpColor(kColorSoftWhite, kColorWhite, evAct);
        SetSlotPositionOffset(g_layout.compassEvText, 0.0f, headerSlideY);
        SetSlotColor(g_layout.compassEvText, evCol, std::min(1.0f, evBaseA) * hudEase);
        SetSlotText(g_layout.compassEvText, evBuf);

        // Top-Right Borderless PersistentProfileInfoWidget-style Status (pure ORBIT/FREE-FLY + SP-gold PAUSED/LIVE/MULTIPLAYER)
        const bool isOnline     = vm.isLiveOnlineSession;
        const bool pausedVisual = vm.isWorldPaused && !isOnline;
        const char* baseState   = isOnline ? "MULTIPLAYER" : (pausedVisual ? "PAUSED" : "LIVE");
        const RgbColor stateCol = (isOnline || pausedVisual) ? kColorGoldSp : kColorSoftWhite;

        SetSlotPositionOffset(g_layout.statusModeText,  0.0f, headerSlideY);
        SetSlotPositionOffset(g_layout.statusStateText, 0.0f, headerSlideY);
        SetSlotColor(g_layout.statusModeText,  kColorWhite, 1.00f * hudEase);
        SetSlotColor(g_layout.statusStateText, stateCol,    1.00f * hudEase);
        SetSlotText(g_layout.statusModeText,   vm.isFreeFlyMode ? "FREE-FLY CAMERA" : "ORBIT CAMERA");
        SetSlotText(g_layout.statusStateText,  baseState);

        // Ultra-Minimal Leica/Sony Center Frame + Working Split Artificial Horizon (13 slots)
        // Gently attenuates to 0.25x when Effects Drawer is open; 100% hidden when Hide UI or Capture is active.
        const float drawerAtten = 1.0f - drawerEase * 0.75f; // 1.00 closed -> 0.25 open
        const float afLock      = g_anim.focusLockPulse;
        const float afPullX     = afLock * 3.0f; // Gentle 3px inward contraction on 72x48px corner brackets
        const float afPullY     = afLock * 2.0f; // Proportional 3:2 vertical contraction

        const float retTint   = std::max(afLock, isAfLocked ? 0.45f : 0.0f);
        const RgbColor retCol = LerpColor(kColorWhite, kColorIceFrost, retTint);
        const float cornerA   = std::min(1.0f, (0.40f + afLock * 0.38f + (isAfLocked ? 0.10f : 0.0f)) * drawerAtten) * hudEase;
        const float dotA      = std::min(1.0f, (0.55f + afLock * 0.35f + (isAfLocked ? 0.12f : 0.0f)) * drawerAtten) * hudEase;

        constexpr float kSignX[8] = { 1.0f,  1.0f, -1.0f, -1.0f,  1.0f,  1.0f, -1.0f, -1.0f};
        constexpr float kSignY[8] = { 1.0f,  1.0f,  1.0f,  1.0f, -1.0f, -1.0f, -1.0f, -1.0f};
        for (int i = 0; i < 8; ++i) {
            SetSlotPositionOffset(g_layout.reticleCorners[i], kSignX[i] * afPullX, kSignY[i] * afPullY);
            SetSlotColor(g_layout.reticleCorners[i], retCol, cornerA);
        }
        SetSlotPositionOffset(g_layout.reticleCenterDot, 0.0f, 0.0f);
        SetSlotColor(g_layout.reticleCenterDot, retCol, dotA);

        // Working Split Artificial Horizon (verified against NFS14.exe 0x1403713D0 & BuildFrostbiteCameraTransform):
        //   - Positive vm.rollDegrees (RB pressed) rolls camera CLOCKWISE -> world horizon tilts COUNTER-CLOCKWISE (left down, right up).
        //   - Positive Frostbite RotationOffset.z (DEGREES) rotates CLOCKWISE in screen space (+X right, +Y down).
        //   - Therefore horizonRotDeg = -vm.rollDegrees keeps both wings 100% parallel & collinear with the real world horizon.
        const bool isLevel          = (std::fabs(vm.rollDegrees) <= 0.5f);
        const float horizonRotDeg   = -vm.rollDegrees;
        constexpr float kDegToRad   = 3.14159265358979323846f / 180.0f;
        const float horizonRad      = horizonRotDeg * kDegToRad;
        constexpr float kWingRadius = 26.0f; // 20px wings at +/-26px -> open +/-16px gap around 2x2 dot, outer tips flush at +/-36px.
        const float wingDx          = kWingRadius * std::cos(horizonRad);
        const float wingDy          = kWingRadius * std::sin(horizonRad);

        const RgbColor horCol = isLevel ? kColorLevelLock : kColorWhite;
        const float horRefA   = (isLevel ? 0.48f : 0.34f) * drawerAtten * hudEase;
        const float horBarA   = (isLevel ? 0.78f : 0.56f) * drawerAtten * hudEase;

        SetSlotPositionOffset(g_layout.horizonRef[0], 0.0f, 0.0f);
        SetSlotPositionOffset(g_layout.horizonRef[1], 0.0f, 0.0f);
        SetSlotColor(g_layout.horizonRef[0], horCol, horRefA);
        SetSlotColor(g_layout.horizonRef[1], horCol, horRefA);

        SetSlotPositionOffset(g_layout.horizonBars[0], -wingDx, -wingDy);
        SetSlotRotationZ(g_layout.horizonBars[0], horizonRotDeg);
        SetSlotColor(g_layout.horizonBars[0], horCol, horBarA);

        SetSlotPositionOffset(g_layout.horizonBars[1],  wingDx,  wingDy);
        SetSlotRotationZ(g_layout.horizonBars[1], horizonRotDeg);
        SetSlotColor(g_layout.horizonBars[1], horCol, horBarA);
    }

    // ------------------------------------------------------------------------
    // Layer 3: Borderless Left Settings List (1:1 Shipped Vanilla Selection Unfold/Recoil)
    // ------------------------------------------------------------------------
    if (showDrawer) {
        const int totalRows     = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
        const int selIdx        = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : 0;
        const float drawerAlpha = hudEase * drawerEase;

        // Viewport scroll window across kMaxVisibleRows (9)
        int scrollTop = 0;
        if (totalRows > PhotoModeUiViewModel::kMaxVisibleRows) {
            const int maxTop = totalRows - PhotoModeUiViewModel::kMaxVisibleRows;
            scrollTop = std::clamp(selIdx - 4, 0, maxTop);
        }

        // Exact SubMenuSettingsDisplayWidget WhiteArrow (32x32 @ 1.00) / NavArrow fallback scroll arrows
        const bool hasScrollTex  = g_layout.hasEasyDriveTextures || useMenuTex;
        const bool canScrollUp   = (scrollTop > 0) && hasScrollTex;
        const bool canScrollDown = (scrollTop + PhotoModeUiViewModel::kMaxVisibleRows < totalRows) && hasScrollTex;
        SetSlotVisible(g_layout.drawerScrollUp, canScrollUp);
        SetSlotVisible(g_layout.drawerScrollDown, canScrollDown);
        if (canScrollUp) {
            SetSlotPositionOffset(g_layout.drawerScrollUp, drawerSlideX, 0.0f);
            SetSlotColor(g_layout.drawerScrollUp, kColorWhite, 1.00f * drawerAlpha);
        }
        if (canScrollDown) {
            SetSlotPositionOffset(g_layout.drawerScrollDown, drawerSlideX, 0.0f);
            SetSlotColor(g_layout.drawerScrollDown, kColorWhite, 1.00f * drawerAlpha);
        }

        // Exact shipped UIMenuButtonBackground (6 layers) + UIMenuSelectorButton/SliderButton Selected layer:
        //   - INSTANT 0ms snap to targetSelDy (ZERO vertical highlight sliding)
        //   - Exact 500ms Catmull-Rom WidgetAlpha (0..200ms -> 0..1) + WidgetScale.y (0->1.0->0.95->1.0) via SetSlotScale.
        //   - Exact 3000ms AlphaBlend Flash + 1s R/B diagonal + 8s G vertical glitch restarted at t = 0.
        const int selVis         = selIdx - scrollTop;
        const bool hasSelVis     = (totalRows > 0 && selVis >= 0 && selVis < PhotoModeUiViewModel::kMaxVisibleRows);
        const float targetSelDy  = static_cast<float>(std::clamp(selVis, 0, PhotoModeUiViewModel::kMaxVisibleRows - 1)) * kListRowPitch;
        const float selAlphaMult = hasSelVis ? EvalVanillaSelectionAlpha(g_anim.selAnimTimer) : 0.0f;
        const float selScaleY    = hasSelVis ? EvalVanillaSelectionScaleY(g_anim.selAnimTimer) : 1.0f;
        const float bgAlpha      = drawerAlpha * selAlphaMult;
        const float flashAlpha   = hasSelVis ? EvalVanillaButtonFlashAlpha(g_anim.bgAnimClock) : 0.0f;

        SetChromaticPanelVisible(g_layout.drawerSel, hasSelVis);
        SetSlotVisible(g_layout.drawerSelFlash, hasSelVis && flashAlpha > 0.005f && bgAlpha > 0.005f);
        SetSlotVisible(g_layout.drawerSelLabel, hasSelVis);

        bool showArrows       = false;
        float leftArrowAlpha  = 1.0f;
        float rightArrowAlpha = 1.0f;
        bool showSelSlider    = false;
        bool showSelBipolar   = false;

        if (hasSelVis) {
            const PhotoModeUiRow& selRow = vm.rows[selIdx];
            const bool selDisabled       = selRow.disabled || !selRow.enabled;

            float rX = 0.0f, rY = 0.0f, gX = 0.0f, gY = 0.0f, bX = 0.0f, bY = 0.0f;
            if (!selDisabled) {
                EvalVanillaButtonChromaticOffsets(g_anim.bgAnimClock, rX, rY, gX, gY, bX, bY);
            }

            SetChromaticPanelScale(g_layout.drawerSel, 1.0f, selScaleY);
            SetChromaticPanelPositionOffsetRGB(g_layout.drawerSel, drawerSlideX, targetSelDy, rX, rY, gX, gY, bX, bY);
            SetChromaticPanelColor(
                g_layout.drawerSel,
                kColorIceFrost, (selDisabled ? 0.16f : 0.50f) * bgAlpha,
                (selDisabled ? 0.30f : 1.00f) * bgAlpha,
                0.75f * bgAlpha);

            if (flashAlpha > 0.005f && bgAlpha > 0.005f) {
                SetSlotScale(g_layout.drawerSelFlash, 1.0f, selScaleY);
                SetSlotPositionOffset(g_layout.drawerSelFlash, drawerSlideX, targetSelDy);
                SetSlotColor(g_layout.drawerSelFlash, kColorWhite, flashAlpha * (selDisabled ? 0.30f : 1.0f) * bgAlpha);
            }

            // Selected Row Label: INSTANT 0ms snap at exact targetSelDy, Offset=(24, -2), pure white @ 1.00 (0.30 disabled).
            SetSlotPositionOffset(g_layout.drawerSelLabel, drawerSlideX, targetSelDy);
            SetSlotColor(g_layout.drawerSelLabel, kColorWhite, (selDisabled ? 0.30f : 1.00f) * drawerAlpha);
            SetSlotText(g_layout.drawerSelLabel, selRow.label);

            const bool selIsSlider  = (selRow.kind == UiRowKind::Slider || selRow.kind == UiRowKind::BipolarSlider);
            const bool selIsBipolar = (selRow.kind == UiRowKind::BipolarSlider);

            // Exact vanilla UIMenuSelectorButton & UIMenuSliderButton flanking 24x24 arrows (ry+20, exact 0.50 endpoint dim, ZERO kick)
            if (!selDisabled && useMenuTex) {
                if (selRow.kind == UiRowKind::Selector) {
                    showArrows      = true;
                    leftArrowAlpha  = selRow.canPrev ? 1.00f : 0.50f;
                    rightArrowAlpha = selRow.canNext ? 1.00f : 0.50f;
                } else if (selIsSlider) {
                    const float minV = selIsBipolar ? -0.999f : 0.001f;
                    showArrows       = true;
                    leftArrowAlpha   = (selRow.normalizedValue > minV) ? 1.00f : 0.50f;
                    rightArrowAlpha  = (selRow.normalizedValue < 0.999f) ? 1.00f : 0.50f;
                }
            }

            // Selected-row-only exact vanilla 224x8 slider bar (ry+28, Alpha 0.25 track / 1.00 fill, NO thumb notch)
            // + crisp value readout cleanly outside right arrow (X=936, zero overlap)
            if (selIsSlider) {
                showSelSlider  = true;
                showSelBipolar = selIsBipolar;
                const float normVal = selIsBipolar
                                          ? std::clamp(selRow.normalizedValue, -1.0f, 1.0f)
                                          : std::clamp(selRow.normalizedValue, 0.0f, 1.0f);
                const float barY    = kListFirstRowY + 28.0f;

                if (selIsBipolar) {
                    const float halfW   = kListValueW * 0.5f;
                    const float centerX = kListValueX + halfW;
                    const float fillW   = std::max(2.0f, std::fabs(normVal) * halfW);
                    const float fillX   = (normVal >= 0.0f) ? centerX : (centerX - fillW);
                    SetSlotRect(g_layout.drawerSelSliderFill, fillX, barY, fillW, 8.0f);
                } else {
                    const float fillW = std::max(2.0f, normVal * kListValueW);
                    SetSlotRect(g_layout.drawerSelSliderFill, kListValueX, barY, fillW, 8.0f);
                }

                SetSlotPositionOffset(g_layout.drawerSelSliderTrack,    drawerSlideX, targetSelDy);
                SetSlotPositionOffset(g_layout.drawerSelSliderFill,     drawerSlideX, targetSelDy);
                SetSlotPositionOffset(g_layout.drawerSelSliderZeroTick, drawerSlideX, targetSelDy);
                SetSlotPositionOffset(g_layout.drawerSelSliderVal,      drawerSlideX, targetSelDy);

                SetSlotColor(g_layout.drawerSelSliderTrack,    kColorWhite, (selDisabled ? 0.12f : 0.25f) * drawerAlpha);
                SetSlotColor(g_layout.drawerSelSliderFill,     kColorWhite, (selDisabled ? 0.30f : 1.00f) * drawerAlpha);
                SetSlotColor(g_layout.drawerSelSliderZeroTick, kColorWhite, (selDisabled ? 0.20f : 0.72f) * drawerAlpha);
                SetSlotColor(g_layout.drawerSelSliderVal,      kColorWhite, (selDisabled ? 0.30f : 0.96f) * drawerAlpha);
                SetSlotText(g_layout.drawerSelSliderVal,       selRow.valueText);
            }
        }

        SetSlotVisible(g_layout.drawerSelLeftArrow,      showArrows);
        SetSlotVisible(g_layout.drawerSelRightArrow,     showArrows);
        SetSlotVisible(g_layout.drawerSelSliderTrack,    showSelSlider);
        SetSlotVisible(g_layout.drawerSelSliderFill,     showSelSlider);
        SetSlotVisible(g_layout.drawerSelSliderZeroTick, showSelSlider && showSelBipolar);
        SetSlotVisible(g_layout.drawerSelSliderVal,      showSelSlider);

        if (showArrows) {
            SetSlotPositionOffset(g_layout.drawerSelLeftArrow,  drawerSlideX, targetSelDy);
            SetSlotPositionOffset(g_layout.drawerSelRightArrow, drawerSlideX, targetSelDy);
            SetSlotColor(g_layout.drawerSelLeftArrow,  kColorWhite, leftArrowAlpha * drawerAlpha);
            SetSlotColor(g_layout.drawerSelRightArrow, kColorWhite, rightArrowAlpha * drawerAlpha);
        }

        // Bind all 9 visible borderless rows crisply in-place (ZERO horizontal tab slide, ZERO cascade)
        for (int vis = 0; vis < PhotoModeUiViewModel::kMaxVisibleRows; ++vis) {
            const auto& slot = g_layout.drawerRows[vis];
            const int rowIdx = scrollTop + vis;
            if (rowIdx >= totalRows) {
                SetSlotVisible(slot.label, false);
                SetSlotVisible(slot.value, false);
                SetSlotVisible(slot.lockIcon, false);
                continue;
            }

            const PhotoModeUiRow& row = vm.rows[rowIdx];
            const bool isSel      = (rowIdx == selIdx);
            const bool isDisabled = row.disabled || !row.enabled;
            const bool isSlider   = (row.kind == UiRowKind::Slider || row.kind == UiRowKind::BipolarSlider);

            // Idle 32pt label (hidden on selected row -> drawerSelLabel snaps in at 0ms)
            SetSlotVisible(slot.label, !isSel);
            if (!isSel) {
                const float idleAlpha = (isDisabled ? 0.30f : 0.50f) * drawerAlpha;
                SetSlotPositionOffset(slot.label, drawerSlideX, 0.0f);
                SetSlotColor(slot.label, kColorWhite, idleAlpha);
                SetSlotText(slot.label, row.label);
            } else {
                SetSlotColor(slot.label, kColorWhite, 0.0f);
            }

            // Native lock icon on disabled / MP-locked rows
            const bool showLock = isDisabled && useMenuTex;
            SetSlotVisible(slot.lockIcon, showLock);
            if (showLock) {
                SetSlotPositionOffset(slot.lockIcon, drawerSlideX, 0.0f);
                SetSlotColor(slot.lockIcon, kColorWhite, 0.30f * drawerAlpha);
            }

            // Exact vanilla UIMenuSliderButton & UIMenuSelectorButton value text:
            //   - Unselected Slider rows show crisp centered 32pt @ 0.50 value text ONLY (NO bar)
            //   - Selected Slider rows hide slot.value (224x8 bar + arrows + right-side readout active)
            //   - Selector & Action rows show 32pt squashable centered value (0.50 idle / 1.00 selected / 0.30 disabled)
            const bool showRowValue = !(isSel && isSlider);
            SetSlotVisible(slot.value, showRowValue);
            if (showRowValue) {
                char valBuf[80]{};
                if (row.kind == UiRowKind::Selector && !useMenuTex && !isDisabled && isSel) {
                    const char* la = row.canPrev ? "< " : "  ";
                    const char* ra = row.canNext ? " >" : "  ";
                    std::snprintf(valBuf, sizeof(valBuf), "%s%s%s", la, row.valueText, ra);
                } else if (row.kind == UiRowKind::Action && row.valueText[0] == '\0') {
                    std::snprintf(valBuf, sizeof(valBuf), "%s", vm.usingController ? "Press A" : "Press Enter");
                } else {
                    std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText);
                }
                const float valAlpha = (isDisabled ? 0.30f : (isSel ? 1.00f : 0.50f)) * drawerAlpha;
                SetSlotPositionOffset(slot.value, drawerSlideX, 0.0f);
                SetSlotColor(slot.value, kColorWhite, valAlpha);
                SetSlotText(slot.value, valBuf);
            }
        }
    } else {
        SetChromaticPanelVisible(g_layout.drawerSel, false);
        SetSlotVisible(g_layout.drawerSelFlash, false);
        SetSlotVisible(g_layout.drawerSelLabel, false);
        SetSlotVisible(g_layout.drawerSelLeftArrow, false);
        SetSlotVisible(g_layout.drawerSelRightArrow, false);
        SetSlotVisible(g_layout.drawerSelSliderTrack, false);
        SetSlotVisible(g_layout.drawerSelSliderFill, false);
        SetSlotVisible(g_layout.drawerSelSliderZeroTick, false);
        SetSlotVisible(g_layout.drawerSelSliderVal, false);
        SetSlotVisible(g_layout.drawerScrollUp, false);
        SetSlotVisible(g_layout.drawerScrollDown, false);
        for (const auto& slot : g_layout.drawerRows) {
            SetSlotVisible(slot.label, false);
            SetSlotVisible(slot.value, false);
            SetSlotVisible(slot.lockIcon, false);
        }
    }

    // ------------------------------------------------------------------------
    // Layer 4: Exact MenuOverlayBaseWidget Footer (Alpha=0.50) + 7 Vanilla Prompts (Y=958, Alpha=0.75)
    // ------------------------------------------------------------------------
    SetSlotVisible(g_layout.footerRule, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.footerRuleFall, showHudChrome && !useMenuTex);

    if (showHudChrome) {
        SetSlotPositionOffset(g_layout.footerRule, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerRule, kColorWhite, 0.50f * hudEase);
        SetSlotPositionOffset(g_layout.footerRuleFall, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerRuleFall, kColorWhite, 0.50f * hudEase);
    }

    struct PromptSpec {
        const char* icon360;
        float       w360;
        float       h360;
        const char* iconPc;
        float       wPc;
        float       hPc;
        const char* keyLabelPad;
        const char* keyLabelKb;
        float       pillVisW; // Visible white pill width (ButtonText NineSlice adds 2 * kNineSliceBleed = 14px)
        const char* caption;
        float       captionW;
        bool        visible;
    };

    const bool drawerOpen      = vm.showEffectsDrawer;
    const bool showPause       = !vm.isLiveOnlineSession;
    const bool isAutoMode      = (vm.focusMode == PhotoModeFocusMode::Auto);
    const bool isManualMode    = (vm.focusMode == PhotoModeFocusMode::Manual);
    const bool showFocusPrompt = isAutoMode || isManualMode;
    const char* focusCaption   = isManualMode ? "Focus" : (vm.afLocked ? "Unlock AF" : "AF Lock");
    const float focusCaptionW  = isManualMode ? 50.0f : (vm.afLocked ? 80.0f : 64.0f);

    // Slot 0 = Left-aligned Exit (exact MenuOverlayWidget bottom-left anchor at X=192, Y=958, Color.Alpha=0.75)
    // Slots 1..7 = Right-aligned context-aware prompts (LS / MMB shows AF Lock / Unlock AF in Auto and Focus in Manual)
    // Native shipped icons:
    //   - PCButtonIconTextureMappingAsset (512x128 BC3, 80x48 cells): btn_PC_Backspace, btn_PC_Tab, btn_PC_Space
    //     scaled to 60x36 (0.75x) with kPcIconInsetX = 4.5px -> 51x28px visible keycap matching ButtonText 28px pill height.
    //   - 360ButtonIconTextureMappingAsset (512x512 BC3): A/B/X/Y (48x48), LS/RS (66x66), D_ALL (88x88) -> 40x40; START (54x40) -> 40x29.6.
    //   - Unmapped PC keys (Wheel, MMB, C, P, V) use exact vanilla UI/Core/Input/ButtonText (24pt FrontEndButtons, 16px NineSlice H=42).
    const PromptSpec prompts[PhotoModeUiLayout::kPromptCount] = {
        // 0: Left-aligned Exit (PhotoMode.cpp binds both Backspace & Esc; vanilla menus use btn_PC_Backspace)
        {"ID_CONTROL_ID_BUTTON_SECONDARY",   40.0f, 40.0f, "btn_PC_Backspace", 60.0f, 36.0f, "B",     "Esc",   vm.usingController ? 28.0f : 46.0f, "Exit",           30.0f, true},
        // 1..7: Right-aligned group ending cleanly at X=1728 (8px icon gap, 24px inter-prompt gap)
        // Verified directly from BC3/DXT5 360ButtonIconTextureMappingAsset: MODIFIER = X (Effects), TERTIARY = Y (Hide UI).
        {"ID_CONTROL_ID_BUTTON_D_ALL",       40.0f, 40.0f, nullptr,             0.0f,  0.0f, "D-PAD", "Wheel", vm.usingController ? 68.0f : 64.0f, vm.usingController ? "Zoom / f-Stop" : "Prime Lens", vm.usingController ? 116.0f : 90.0f, !drawerOpen},
        {"ID_CONTROL_ID_BUTTON_MODIFIER",    40.0f, 40.0f, "btn_PC_Tab",       60.0f, 36.0f, "X",     "Tab",   vm.usingController ? 28.0f : 48.0f, drawerOpen ? "Close Effects" : "Effects", drawerOpen ? 105.0f : 56.0f, true},
        {"ID_CONTROL_ID_BUTTON_LEFT_CLICK",  40.0f, 40.0f, nullptr,             0.0f,  0.0f, "LS",    "MMB",   vm.usingController ? 34.0f : 46.0f, focusCaption,     focusCaptionW, showFocusPrompt},
        {"ID_CONTROL_ID_BUTTON_RIGHT_CLICK", 40.0f, 40.0f, nullptr,             0.0f,  0.0f, "RS",    "C",     vm.usingController ? 34.0f : 28.0f, "Orbit / Free",   88.0f, true},
        {"ID_CONTROL_ID_BUTTON_START",       40.0f, 29.6f, nullptr,             0.0f,  0.0f, "START", "P",     vm.usingController ? 68.0f : 28.0f, "Pause",          48.0f, showPause},
        {"ID_CONTROL_ID_BUTTON_TERTIARY",    40.0f, 40.0f, nullptr,             0.0f,  0.0f, "Y",     "V",     28.0f, "Hide UI",        56.0f, true},
        {"ID_CONTROL_ID_BUTTON_PRIMARY",     40.0f, 40.0f, "btn_PC_Space",     60.0f, 36.0f, "A",     "Space", vm.usingController ? 28.0f : 68.0f, "Snapshot",       75.0f, true},
    };

    constexpr float kFooterCenterFromBottom = -122.0f; // Exact vanilla MenuOverlayWidget Y=958 centerline.
    constexpr float kFooterPromptAlpha      = 0.75f;   // Exact MenuOverlayWidget exit/prompt1..5 Color.Alpha (0x140999150).
    constexpr float kPromptIconGap          = 8.0f;    // Exact RightAlignMenuButtonPrompt OBJ[6] 8.0px gap.
    constexpr float kPromptInterGap         = 24.0f;   // Exact MenuOverlayWidget OBJ[22] 24.0px inter-prompt spacing.
    constexpr float kPcIconInsetX           = 4.5f;    // Transparent horizontal padding per side on 60x36 (80x48) PC keycaps -> 51px visible
    constexpr float kPcIconYBias            = 1.0f;    // Drop-shadow vertical balance so PC keycap body aligns Y=945..973 with ButtonText

    auto resolvePromptIcon = [&](const PromptSpec& pr, const char*& outTex, float& outTexW, float& outTexH, float& outVisW, float& outInsetX, float& outYBias) noexcept -> bool {
        if (use360Icons && pr.icon360 != nullptr) {
            outTex    = pr.icon360;
            outTexW   = pr.w360;
            outTexH   = pr.h360;
            outVisW   = pr.w360;
            outInsetX = 0.0f;
            outYBias  = 0.0f;
            return true;
        }
        if (usePcIcons && pr.iconPc != nullptr) {
            outTex    = pr.iconPc;
            outTexW   = pr.wPc;
            outTexH   = pr.hPc;
            outInsetX = kPcIconInsetX;
            outVisW   = pr.wPc - 2.0f * kPcIconInsetX;
            outYBias  = kPcIconYBias;
            return true;
        }
        outTex    = nullptr;
        outTexW   = pr.pillVisW;
        outTexH   = 28.0f;
        outVisW   = pr.pillVisW;
        outInsetX = 0.0f;
        outYBias  = 0.0f;
        return false;
    };

    auto applyPromptAt = [&](int idx, float startX) noexcept {
        const PromptSpec& pr = prompts[idx];
        const bool vis = showHudChrome && pr.visible;
        const char* nativeTex = nullptr;
        float texW = 0.0f;
        float texH = 0.0f;
        float visW = 0.0f;
        float insetX = 0.0f;
        float yBias  = 0.0f;
        const bool useNative = vis && resolvePromptIcon(pr, nativeTex, texW, texH, visW, insetX, yBias);
        const bool usePill = vis && !useNative;

        SetSlotVisible(g_layout.promptKeyIcon[idx], useNative);
        SetSlotVisible(g_layout.promptKeyBg[idx],   usePill);
        SetSlotVisible(g_layout.promptKeyText[idx], usePill);
        SetSlotVisible(g_layout.promptLabelText[idx], vis);
        if (!vis) {
            return;
        }

        const float promptAlpha = kFooterPromptAlpha * hudEase;
        float glyphW = visW;
        if (useNative) {
            glyphW = visW;
            SetSlotTextureId(g_layout.promptKeyIcon[idx], nativeTex);
            SetSlotRect(g_layout.promptKeyIcon[idx], startX - insetX, kFooterCenterFromBottom + texH * 0.5f + yBias, texW, texH);
            SetSlotPositionOffset(g_layout.promptKeyIcon[idx], 0.0f, footerSlideY);
            SetSlotColor(g_layout.promptKeyIcon[idx], kColorWhite, promptAlpha);
        } else {
            glyphW = visW;
            // Exact UI/Core/Input/ButtonText geometry: 42px NineSlice (Y=938..980 -> offset -100) + 32px 24pt text (Y=942..974 -> offset -106)
            SetSlotRect(g_layout.promptKeyBg[idx],   startX - kNineSliceBleed, kFooterCenterFromBottom + 22.0f, visW + 2.0f * kNineSliceBleed, 42.0f);
            SetSlotRect(g_layout.promptKeyText[idx], startX + 2.0f,            kFooterCenterFromBottom + 16.0f, visW - 4.0f,                     32.0f);
            SetSlotPositionOffset(g_layout.promptKeyBg[idx],   0.0f, footerSlideY);
            SetSlotPositionOffset(g_layout.promptKeyText[idx], 0.0f, footerSlideY);
            SetSlotColor(g_layout.promptKeyBg[idx],   kColorWhite, promptAlpha);
            SetSlotColor(g_layout.promptKeyText[idx], kColorBlack, promptAlpha);
            SetSlotText(g_layout.promptKeyText[idx], vm.usingController ? pr.keyLabelPad : pr.keyLabelKb);
        }

        const float lblX = startX + glyphW + kPromptIconGap;
        SetSlotRect(g_layout.promptLabelText[idx], lblX, kFooterCenterFromBottom + 16.0f, pr.captionW + 16.0f, 32.0f);
        SetSlotPositionOffset(g_layout.promptLabelText[idx], 0.0f, footerSlideY);
        SetSlotColor(g_layout.promptLabelText[idx], kColorWhite, promptAlpha);
        SetSlotText(g_layout.promptLabelText[idx], pr.caption);
    };

    // Prompt 0: Bottom-Left Exit at exact X = 192
    applyPromptAt(0, kMarginX);

    // Prompts 1..7: Computed right-to-left from exact right margin X = 1728 with exact vanilla 24px spacing.
    float cursorRight = 1920.0f - kMarginX;
    for (int i = PhotoModeUiLayout::kPromptCount - 1; i >= 1; --i) {
        const PromptSpec& pr = prompts[i];
        if (!pr.visible) {
            applyPromptAt(i, 0.0f);
            continue;
        }
        const char* unusedTex = nullptr;
        float unusedTexW = 0.0f;
        float unusedTexH = 0.0f;
        float visW       = 0.0f;
        float unusedInX  = 0.0f;
        float unusedYB   = 0.0f;
        (void)resolvePromptIcon(pr, unusedTex, unusedTexW, unusedTexH, visW, unusedInX, unusedYB);
        const float itemW = visW + kPromptIconGap + pr.captionW;
        cursorRight -= itemW;
        applyPromptAt(i, cursorRight);
        cursorRight -= kPromptInterGap;
    }

    ApplyToastAndShutterFlash(
        hasToast ? toastMsg : "",
        toastFadeAlpha,
        toastFlashAlpha,
        toastSlideProgress,
        g_anim.shutterFlashAlpha);
}


// ============================================================================
// Selective HUD & 3D AR Suppression + Live Entity Tracking Hooks
// ============================================================================

bool IsPhotoModeScreenEntitySeh(const void* screenRenderEnt) noexcept {
    if (!screenRenderEnt) {
        return false;
    }
    if (screenRenderEnt == g_photoModeScreenEntity.load(std::memory_order_acquire) ||
        screenRenderEnt == g_persistentPhotoEntity.load(std::memory_order_acquire)) {
        return true;
    }
    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(screenRenderEnt) + 0x28, dataPtr) || !IsPlausibleUserPtr(dataPtr)) {
        return false;
    }
    const void* rawData = reinterpret_cast<const void*>(dataPtr);
    if (rawData == g_photoModeScreenDataPersistent.load(std::memory_order_acquire)) {
        return true;
    }
    uintptr_t bpPtr    = 0;
    const char* bpName = nullptr;
    if (SafeReadPtr(dataPtr + 0x18, bpPtr) && IsPlausibleUserPtr(bpPtr) &&
        SafeReadCStr(bpPtr + 0x10, bpName) && bpName) {
        return std::strcmp(bpName, kPhotoModeBlueprintName) == 0;
    }
    return false;
}

bool SafeReadU16(uintptr_t addr, uint16_t& out) noexcept {
    out = 0;
    if (!IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint16_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ClearStalePersistentPhotoEntity(void* staleEnt) noexcept {
    LockScreenState();
    void* expectedPers = staleEnt;
    const bool clearedPers =
        g_persistentPhotoEntity.compare_exchange_strong(expectedPers, nullptr, std::memory_order_acq_rel);
    void* expectedActive = staleEnt;
    const bool clearedActive =
        g_photoModeScreenEntity.compare_exchange_strong(expectedActive, nullptr, std::memory_order_acq_rel);
    if (clearedPers || clearedActive) {
        g_persistentScreenReady.store(false, std::memory_order_release);
        g_hasFullHarvestedResources.store(false, std::memory_order_release);
        ClearAllLiveEntities();
    }
    UnlockScreenState();
}

void LogSkippedScreenEnable(const char* scope, const void* ent, const char* reason) noexcept {
    if (g_skippedScreenEnableLogs.fetch_add(1, std::memory_order_relaxed) < 16U) {
        log::Warn(
            "PhotoModeUi: skipped %s Enable on ClientUIScreenRenderEntity 0x%p (%s).",
            scope,
            ent,
            reason ? reason : "unknown");
    }
}

bool CanCreateUiScreenOnEnableSeh(
    const void* screenRenderEnt,
    const void* expectedData,
    const void* blueprintOverride,
    bool requireInitialized,
    const char*& outReason,
    bool& outTerminalEntity) noexcept {
    outReason = nullptr;
    outTerminalEntity = false;

    const auto entAddr = reinterpret_cast<uintptr_t>(screenRenderEnt);
    if (!IsPlausibleUserPtr(entAddr)) {
        outReason = "invalidEntityPtr";
        outTerminalEntity = true;
        return false;
    }

    if (g_entityFactoryFlagVerified.load(std::memory_order_acquire)) {
        uint8_t factoryActive = 0;
        if (!SafeReadU8(kGlobalEntityFactoryActive, factoryActive) || factoryActive == 0) {
            outReason = "entityFactoryInactive";
            return false;
        }
    }

    uintptr_t vft = 0;
    if (!SafeReadPtr(entAddr, vft) || vft != kVtableClientUIScreenRenderEntity) {
        outReason = "badVtable";
        outTerminalEntity = true;
        return false;
    }

    uint32_t flags = 0;
    if (!SafeReadU32(entAddr + 0x18, flags)) {
        outReason = "unreadableFlags";
        outTerminalEntity = true;
        return false;
    }
    if ((flags & kEntityFlagPendingDestroy) != 0) {
        outReason = "entityPendingDestroy";
        outTerminalEntity = true;
        return false;
    }

    // Check owner and sublevel teardown bits before requireInitialized so teardown
    // of a deinited entity is always classified as terminal.
    uintptr_t entityBus = 0;
    if (!SafeReadPtr(entAddr + 0x20, entityBus) || !IsPlausibleUserPtr(entityBus)) {
        outReason = "nullEntityBus";
        outTerminalEntity = true;
        return false;
    }
    uintptr_t owner = 0;
    if (!SafeReadPtr(entityBus + 0x00, owner) || !IsPlausibleUserPtr(owner)) {
        outReason = "nullOwner";
        outTerminalEntity = true;
        return false;
    }
    uint8_t ownerSiblingLo = 0;
    if (!SafeReadU8(owner + 0x30, ownerSiblingLo) || (ownerSiblingLo & 1U) != 0) {
        outReason = "ownerDestroying";
        outTerminalEntity = true;
        return false;
    }
    uintptr_t subLevel = 0;
    if (!SafeReadPtr(owner + 0x38, subLevel) || !IsPlausibleUserPtr(subLevel)) {
        outReason = "nullSubLevel";
        outTerminalEntity = true;
        return false;
    }
    uint8_t subLevelSiblingLo = 0;
    if (!SafeReadU8(subLevel + 0x30, subLevelSiblingLo) || (subLevelSiblingLo & 1U) != 0) {
        outReason = "subLevelDestroying";
        outTerminalEntity = true;
        return false;
    }

    if (requireInitialized && (flags & kEntityFlagInitialized) == 0) {
        outReason = "entityNotInitialized";
        return false;
    }

    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(entAddr + 0x28, dataPtr) || !IsPlausibleUserPtr(dataPtr)) {
        outReason = "nullData";
        outTerminalEntity = true;
        return false;
    }
    if (expectedData != nullptr && reinterpret_cast<const void*>(dataPtr) != expectedData) {
        outReason = "dataMismatch";
        outTerminalEntity = true;
        return false;
    }
    uintptr_t screenDataPtr = 0;
    if (!SafeReadPtr(dataPtr + 0x90, screenDataPtr) || !IsPlausibleUserPtr(screenDataPtr)) {
        outReason = "nullScreenData";
        outTerminalEntity = true;
        return false;
    }

    uintptr_t bpPtr = reinterpret_cast<uintptr_t>(blueprintOverride);
    if (blueprintOverride == nullptr) {
        if (!SafeReadPtr(dataPtr + 0x18, bpPtr) || !IsPlausibleUserPtr(bpPtr)) {
            outReason = "nullBlueprint";
            return false;
        }
    } else if (!IsPlausibleUserPtr(bpPtr)) {
        outReason = "nullBlueprint";
        return false;
    }

    uintptr_t rootObjPtr = 0;
    if (!SafeReadPtr(bpPtr + 0x40, rootObjPtr) || !IsPlausibleUserPtr(rootObjPtr)) {
        outReason = "nullRootWidgetObject";
        return false;
    }

    return true;
}

void __fastcall Hooked_ScreenRenderInitMembers(void* self) {
    ScopedHookCall activeCall(g_activeHookCalls);
    g_screenInitMembersHook->call<void>(self);

    if (g_shuttingDown.load(std::memory_order_acquire) || !self) {
        return;
    }
    const void* persistentData = g_photoModeScreenDataPersistent.load(std::memory_order_acquire);
    if (!persistentData) {
        return;
    }
    uintptr_t dataPtr = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, dataPtr) &&
        reinterpret_cast<const void*>(dataPtr) == persistentData) {
        LockScreenState();
        g_persistentPhotoEntity.store(self, std::memory_order_release);
        g_photoModeScreenEntity.store(nullptr, std::memory_order_release);
        g_persistentScreenReady.store(false, std::memory_order_release);
        ClearAllLiveEntities();
        UnlockScreenState();
    }
}

void* __fastcall Hooked_ScreenRenderDtor(void* self, uint32_t flags) {
    ScopedHookCall activeCall(g_activeHookCalls);
    if (!g_shuttingDown.load(std::memory_order_acquire) && self) {
        const bool isPersistent = (self == g_persistentPhotoEntity.load(std::memory_order_acquire));
        if (isPersistent || IsPhotoModeScreenEntitySeh(self)) {
            LockScreenState();
            void* expectedPers = self;
            (void)g_persistentPhotoEntity.compare_exchange_strong(expectedPers, nullptr, std::memory_order_acq_rel);
            void* expectedActive = self;
            if (g_photoModeScreenEntity.compare_exchange_strong(expectedActive, nullptr, std::memory_order_acq_rel) ||
                isPersistent) {
                g_persistentScreenReady.store(false, std::memory_order_release);
                g_hasFullHarvestedResources.store(false, std::memory_order_release);
                ClearAllLiveEntities();
            }
            UnlockScreenState();
        }
    }
    return g_screenDtorHook->call<void*>(self, flags);
}

void __fastcall Hooked_UICppScreenRegisterMappings(void* self, uint16_t compartmentId) {
    ScopedHookCall activeCall(g_activeHookCalls);
    uint16_t effectiveComp = compartmentId;
    if (!g_shuttingDown.load(std::memory_order_acquire) &&
        g_enablingPhotoScreen.load(std::memory_order_acquire) &&
        GetCurrentThreadId() == g_enablingPhotoScreenTid.load(std::memory_order_relaxed)) {
        // PhotoModeRootWidget lives in Freedrive's FadePrefab, so onEvent(Enable) passes Freedrive's
        // compartmentId. Substitute UIDrivingAsRacer/Cop's compartmentId once during finalizeInit so
        // UICppScreen resolves all 38 non-streaming texture mappings and takes DxTexture::addRef().
        effectiveComp = g_drivingCompartmentId.load(std::memory_order_acquire);
    }
    g_uiCppScreenRegMappingsHook->call<void>(self, effectiveComp);
}

struct ScopedEnablingPhotoScreen {
    ScopedEnablingPhotoScreen() noexcept {
        g_enablingPhotoScreenTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_enablingPhotoScreen.store(true, std::memory_order_release);
    }
    ~ScopedEnablingPhotoScreen() noexcept {
        g_enablingPhotoScreen.store(false, std::memory_order_release);
        g_enablingPhotoScreenTid.store(0U, std::memory_order_release);
    }
    ScopedEnablingPhotoScreen(const ScopedEnablingPhotoScreen&) = delete;
    ScopedEnablingPhotoScreen& operator=(const ScopedEnablingPhotoScreen&) = delete;
};

void __fastcall Hooked_ScreenRenderOnEvent(void* self, const void* evt) {
    ScopedHookCall activeCall(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire) && self && evt) {
        int32_t preEventId = 0;
        if (SafeReadI32(reinterpret_cast<uintptr_t>(evt) + 0x08, preEventId) &&
            preEventId == kUiEventEnable &&
            (self == g_persistentPhotoEntity.load(std::memory_order_acquire) ||
             IsPhotoModeScreenEntitySeh(self))) {
            uintptr_t selfScreen = 0;
            uint8_t selfEnabled = 0;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x40, selfScreen) &&
                SafeReadU8(reinterpret_cast<uintptr_t>(self) + 0x48, selfEnabled) &&
                selfScreen == 0 && selfEnabled == 0) {
                const char* skipReason = nullptr;
                bool terminalEntity = false;
                if (!CanCreateUiScreenOnEnableSeh(
                        self, nullptr, nullptr, /*requireInitialized=*/false, skipReason, terminalEntity)) {
                    if (terminalEntity && self == g_persistentPhotoEntity.load(std::memory_order_acquire)) {
                        ClearStalePersistentPhotoEntity(self);
                    }
                    LogSkippedScreenEnable("direct", self, skipReason);
                    return;
                }
            }
        }
    }

    g_screenOnEventHook->call<void>(self, evt);

    if (g_shuttingDown.load(std::memory_order_acquire) || !self || !evt) {
        return;
    }

    int32_t eventId = 0;
    if (!SafeReadI32(reinterpret_cast<uintptr_t>(evt) + 0x08, eventId) || eventId != kUiEventEnable) {
        return;
    }

    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, dataPtr) || !IsPlausibleUserPtr(dataPtr)) {
        return;
    }
    const void* rawData = reinterpret_cast<const void*>(dataPtr);
    const bool isRacerHud = (rawData == g_racerHudScreenData.load(std::memory_order_acquire));
    const bool isCopHud   = !isRacerHud && (rawData == g_copHudScreenData.load(std::memory_order_acquire));
    if (!isRacerHud && !isCopHud) {
        return;
    }

    g_currentHudIsCop.store(isCopHud, std::memory_order_release);

    uintptr_t hudScreen = 0;
    uint16_t compId = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x40, hudScreen) || !IsPlausibleUserPtr(hudScreen) ||
        !SafeReadU16(hudScreen + 0xB660, compId)) {
        return;
    }
    g_drivingCompartmentId.store(compId, std::memory_order_release);

    if (g_persistentScreenReady.load(std::memory_order_acquire) ||
        !g_hasFullHarvestedResources.load(std::memory_order_acquire)) {
        return;
    }

    void* rootBp = nullptr;
    LockScreenState();
    if (g_layout.built) {
        rootBp = g_layout.rootBlueprint;
    }
    UnlockScreenState();
    if (!rootBp) {
        return;
    }

    void* persistentEnt = g_persistentPhotoEntity.load(std::memory_order_acquire);
    const void* persistentData = g_photoModeScreenDataPersistent.load(std::memory_order_acquire);
    if (!persistentEnt || !persistentData) {
        return;
    }

    const char* skipReason = nullptr;
    bool terminalEntity = false;
    if (!CanCreateUiScreenOnEnableSeh(
            persistentEnt, persistentData, rootBp, /*requireInitialized=*/true, skipReason, terminalEntity)) {
        if (terminalEntity) {
            ClearStalePersistentPhotoEntity(persistentEnt);
        }
        LogSkippedScreenEnable("persistent", persistentEnt, skipReason);
        return;
    }

    uintptr_t curScreen = 0;
    uint8_t curEnabled  = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(persistentEnt) + 0x40, curScreen) ||
        !SafeReadU8(reinterpret_cast<uintptr_t>(persistentEnt) + 0x48, curEnabled) ||
        curScreen != 0 || curEnabled != 0) {
        if (curScreen != 0) {
            LockScreenState();
            g_photoModeScreenEntity.store(persistentEnt, std::memory_order_release);
            g_persistentScreenReady.store(true, std::memory_order_release);
            UnlockScreenState();
        }
        return;
    }

    // Ensure photoScreenDataPersistent->Blueprint (+0x18) points to our freshly built PhotoModeRootWidget.
    WriteFieldSafe<void*>(reinterpret_cast<uintptr_t>(persistentData) + 0x18, rootBp);

    struct FbEntityEvent {
        void*   vtable;
        int32_t eventId;
        void*   sender;
    };
    FbEntityEvent enableEvt{nullptr, kUiEventEnable, nullptr};

    {
        ScopedEnablingPhotoScreen enableGuard;
        g_screenOnEventHook->call<void>(persistentEnt, &enableEvt);
    }

    uintptr_t createdScreen = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(persistentEnt) + 0x40, createdScreen) &&
        IsPlausibleUserPtr(createdScreen)) {
        LockScreenState();
        g_photoModeScreenEntity.store(persistentEnt, std::memory_order_release);
        g_persistentScreenReady.store(true, std::memory_order_release);
        UnlockScreenState();
        log::Info(
            "PhotoModeUi: enabled persistent Freedrive PhotoModeRootWidget screen (compartment=0x%04X, entity=0x%p).",
            static_cast<unsigned int>(compId),
            persistentEnt);
    } else {
        log::Warn("PhotoModeUi: Enable event on persistent FadePrefab entity 0x%p did not create mScreen.", persistentEnt);
    }
}

void __fastcall Hooked_ScreenRenderEntityRender(void* self) {
    ScopedHookCall activeCall(g_activeHookCalls);

    if (g_shuttingDown.load(std::memory_order_acquire) || !self) {
        g_screenRenderHook->call<void>(self);
        return;
    }

    // ALWAYS allow deferred teardowns ([self + 0x4A] != 0) to run cleanly.
    uint8_t pendingDestroy = 0;
    (void)SafeReadU8(reinterpret_cast<uintptr_t>(self) + 0x4A, pendingDestroy);

    const bool isPhotoScreen = IsPhotoModeScreenEntitySeh(self);
    if (pendingDestroy != 0) {
        if (isPhotoScreen) {
            const bool isPersistent = (self == g_persistentPhotoEntity.load(std::memory_order_acquire));
            LockScreenState();
            void* expected = self;
            if (g_photoModeScreenEntity.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel) ||
                isPersistent) {
                g_persistentScreenReady.store(false, std::memory_order_release);
                g_hasFullHarvestedResources.store(false, std::memory_order_release);
                ClearAllLiveEntities();
            }
            UnlockScreenState();
        }
        g_screenRenderHook->call<void>(self);
        return;
    }

    if (isPhotoScreen) {
        uintptr_t mScreen = 0;
        if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x40, mScreen) || !IsPlausibleUserPtr(mScreen)) {
            g_screenRenderHook->call<void>(self);
            return;
        }

        PhotoModeUiViewModel snap{};
        char toastBuf[128]{};
        float toastAlpha         = 0.0f;
        float toastFlashAlpha    = 0.0f;
        float toastSlideProgress = 0.0f;
        const int64_t nowQpc     = QueryNowQpc();
        bool hasToast            = false;

        AcquireSRWLockShared(&g_stateLock);
        snap     = g_viewModel;
        hasToast = HasActiveToastLocked(nowQpc, toastBuf, toastAlpha, toastFlashAlpha, toastSlideProgress);
        ReleaseSRWLockShared(&g_stateLock);

        bool shouldRenderPhotoScreen = true;
        LockScreenState();
        g_photoModeScreenEntity.store(self, std::memory_order_release);

        const float dt = ComputeFrameDeltaSeconds(nowQpc);

        if (snap.hideAllForCapture) {
            g_anim.wasHideAllForCapture = true;
            shouldRenderPhotoScreen = false;
        } else {
            const bool hasFlash =
                g_anim.shutterFlashAlpha > 0.005f || g_pendingShutterFlash.load(std::memory_order_acquire);
            if (!snap.active && !hasToast && !hasFlash) {
                g_anim.wasActive = false;
                shouldRenderPhotoScreen = false;
            } else {
                // Allow smooth Hide-UI fade-out to complete before skipping screen draw
                const bool hudFullyFadedOut = snap.hideUi && g_anim.hudProgress <= 0.001f;
                if (snap.active && hudFullyFadedOut && snap.guide == CompositionGuide::Off && !hasToast && !hasFlash) {
                    AdvanceUiAnimations(snap, dt);
                    shouldRenderPhotoScreen = false;
                } else {
                    float virtW = 1920.0f;
                    float virtH = 1080.0f;
                    QueryVirtualScreenCanvasSeh(mScreen, virtW, virtH);
                    ApplyLiveVisualsToEntities(snap, dt, virtW, virtH, hasToast, toastBuf, toastAlpha, toastFlashAlpha, toastSlideProgress);
                }
            }
        }
        UnlockScreenState();

        if (shouldRenderPhotoScreen) {
            g_screenRenderHook->call<void>(self);
        }
        return;
    }

    // Non-PhotoMode screen (RacerHud, CopHud, EasyDrive, Driving Pause Menu, UI/AugmentedReality/*):
    if (g_uiActive.load(std::memory_order_acquire)) {
        return; // Clean selective suppression without mutating gameplay HUD state.
    }

    g_screenRenderHook->call<void>(self);
}

void __fastcall Hooked_ScreenRenderDestroyScreen(void* self) {
    ScopedHookCall activeCall(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire) && self && IsPhotoModeScreenEntitySeh(self)) {
        uint8_t inRender = 0;
        (void)SafeReadU8(reinterpret_cast<uintptr_t>(self) + 0x49, inRender);
        if (inRender == 0) {
            const bool isPersistent = (self == g_persistentPhotoEntity.load(std::memory_order_acquire));
            LockScreenState();
            void* expected = self;
            if (g_photoModeScreenEntity.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel) ||
                isPersistent) {
                g_persistentScreenReady.store(false, std::memory_order_release);
                g_hasFullHarvestedResources.store(false, std::memory_order_release);
                ClearAllLiveEntities();
            }
            UnlockScreenState();
        }
    }

    g_screenDestroyHook->call<void>(self);
}

void __fastcall Hooked_WaypointRenderEntityRender(void* self) {
    ScopedHookCall activeCall(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire) &&
        g_uiActive.load(std::memory_order_acquire)) {
        return; // Suppress all 3D AR race checkpoints / waypoints / route arrows during Photo Mode
    }
    g_waypointRenderHook->call<void>(self);
}

void __fastcall Hooked_UIElementEntityInit(void* self) {
    ScopedHookCall activeCall(g_activeHookCalls);

    g_uiElementInitHook->call<void>(self);

    if (g_shuttingDown.load(std::memory_order_acquire) || !self || g_arenaBegin == 0) {
        return;
    }

    // Ultra-fast O(1) range check: 99.99% of vanilla UI elements exit in 2 instructions with zero locks.
    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, dataPtr)) {
        return;
    }
    if (dataPtr < g_arenaBegin || dataPtr >= g_arenaEnd) {
        return;
    }
    const size_t offset = static_cast<size_t>(dataPtr - g_arenaBegin);
    if ((offset % kArenaStride) != 0) {
        return;
    }
    const size_t slotIdx = offset / kArenaStride;
    if (slotIdx < g_slotCount.load(std::memory_order_acquire) && g_slots[slotIdx].dataPtr == reinterpret_cast<void*>(dataPtr)) {
        g_slots[slotIdx].liveEntity.store(self, std::memory_order_release);
    }
}

// ============================================================================
// Verified Inline Hook Installer (.pdata Exact BeginAddress + 16B Prologue)
// ============================================================================

template <typename FnPtr>
bool TryInstallInlineHook(
    uintptr_t targetAddr,
    FnPtr detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    const uint8_t (&expectedProlog)[16]) {
    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            targetAddr, targetAddr, expectedProlog, sizeof(expectedProlog), label, false)) {
        return false;
    }

    return ru::hooks::InstallInlineHook(outHook, targetAddr, reinterpret_cast<void*>(detour), label);
}

} // namespace

} // namespace ru::photomode::detail

namespace ru::photomode {
using namespace detail;

// ============================================================================
// Public API
// ============================================================================

void InstallPhotoModeUi() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;

    (void)EnsureElementArenaAllocated();

    size_t hooked = 0;
    hooked += TryInstallInlineHook(
        kAddrScreenRenderEntityRender,
        &Hooked_ScreenRenderEntityRender,
        g_screenRenderHook,
        "ClientUIScreenRenderEntity::render",
        kPrologScreenRenderEntityRender) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrScreenRenderDestroyScreen,
        &Hooked_ScreenRenderDestroyScreen,
        g_screenDestroyHook,
        "ClientUIScreenRenderEntity::destroyScreen",
        kPrologScreenRenderDestroyScreen) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrScreenRenderInitMembers,
        &Hooked_ScreenRenderInitMembers,
        g_screenInitMembersHook,
        "ClientUIScreenRenderEntity::initMembers",
        kPrologScreenRenderInitMembers) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrScreenRenderDtor,
        &Hooked_ScreenRenderDtor,
        g_screenDtorHook,
        "ClientUIScreenRenderEntity::~dtor",
        kPrologScreenRenderDtor) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrScreenRenderOnEvent,
        &Hooked_ScreenRenderOnEvent,
        g_screenOnEventHook,
        "ClientUIScreenRenderEntity::onEvent",
        kPrologScreenRenderOnEvent) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrUICppScreenRegMappings,
        &Hooked_UICppScreenRegisterMappings,
        g_uiCppScreenRegMappingsHook,
        "UICppScreen::registerMappings",
        kPrologUICppScreenRegMappings) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrWaypointRenderEntityRender,
        &Hooked_WaypointRenderEntityRender,
        g_waypointRenderHook,
        "ClientUIWaypointRenderEntity::render",
        kPrologWaypointRenderEntityRender) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrUIElementEntityInit,
        &Hooked_UIElementEntityInit,
        g_uiElementInitHook,
        "UIElementEntity::init",
        kPrologUIElementEntityInit) ? 1 : 0;

    frostbite::RegisterPreInstantiateCallback(&OnPreInstantiateBlueprint);
    frostbite::InstallBlueprintPatcher();

    // Verify native Frostbite EventBroadcasterManager::broadcast (0x140897FE0) once for resident UI menu audio
    const bool audioVerified = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrEventBroadcasterBroadcast,
        kAddrEventBroadcasterBroadcast,
        kPrologEventBroadcasterBroadcast,
        sizeof(kPrologEventBroadcasterBroadcast),
        "EventBroadcasterManager::broadcast",
        false);
    g_uiAudioReady.store(audioVerified, std::memory_order_release);

    const bool factoryFlagVerified =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrEntityFactoryActiveCheck,
            kAddrEntityFactoryBegin,
            kAddrEntityFactoryEnd,
            "EntityFactory::activeFlag",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEntityFactoryActiveCheck,
            kBytesEntityFactoryActiveCheck,
            sizeof(kBytesEntityFactoryActiveCheck),
            "EntityFactory::activeFlag");
    g_entityFactoryFlagVerified.store(factoryFlagVerified, std::memory_order_release);

    log::Info(
        "PhotoModeUi: active (%zu/8 inline Frostbite UI hooks + persistent FadePrefab screen injector, nativeUiAudio=%s, factoryGuard=%s).",
        hooked,
        audioVerified ? "verified" : "unavailable",
        factoryFlagVerified ? "verified" : "unavailable");
}

void SyncPhotoModeUI(const PhotoModeUiViewModel& vm, bool allowAudio) noexcept {
    uint32_t sfxToPlay = 0U;
    const int64_t nowQpc = QueryNowQpc();
    const DWORD curTid   = GetCurrentThreadId();
    if (vm.active && allowAudio) {
        // Record the Client::update / CinebotCamera::postFrameUpdate main thread once active
        g_mainAudioThreadId.store(curTid, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&g_stateLock);
    g_viewModel = vm;

    // Detect discrete UI navigation / adjustment transitions on the main thread for authentic vanilla menu SFX
    const int totalRows = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
    const int selIdx    = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : -1;
    const int tabIdx    = static_cast<int>(vm.activeTab);

    if (!g_audioPrev.initialized) {
        g_audioPrev.initialized       = true;
        g_audioPrev.active            = vm.active;
        g_audioPrev.hideAllForCapture = vm.hideAllForCapture;
        g_audioPrev.showEffectsDrawer = vm.showEffectsDrawer;
        g_audioPrev.activeTab         = tabIdx;
        g_audioPrev.selectedRow       = selIdx;
        g_audioPrev.activePrimeIndex  = vm.activePrimeIndex;
        g_audioPrev.fStop             = vm.fStop;
        if (selIdx >= 0) {
            std::snprintf(g_audioPrev.selectedVal, sizeof(g_audioPrev.selectedVal), "%s", vm.rows[selIdx].valueText);
        }
    } else {
        if (vm.active && !g_audioPrev.active) {
            sfxToPlay = kUiSfxMenuOpen;
        } else if (!vm.active && g_audioPrev.active) {
            sfxToPlay = kUiSfxMenuBack;
        } else if (vm.active) {
            if (g_audioPrev.hideAllForCapture && !vm.hideAllForCapture) {
                sfxToPlay = kUiSfxShutter;
            } else if (!vm.hideAllForCapture) {
                if (vm.showEffectsDrawer != g_audioPrev.showEffectsDrawer) {
                    sfxToPlay = kUiSfxToggle;
                } else if (vm.showEffectsDrawer && !vm.hideUi) {
                    if (tabIdx != g_audioPrev.activeTab) {
                        sfxToPlay = kUiSfxTabSwitch;
                    } else if (selIdx >= 0 && selIdx != g_audioPrev.selectedRow) {
                        sfxToPlay = kUiSfxNavUpDown;
                    } else if (selIdx >= 0 &&
                               !vm.rows[selIdx].disabled &&
                               vm.rows[selIdx].enabled &&
                               std::strcmp(g_audioPrev.selectedVal, vm.rows[selIdx].valueText) != 0) {
                        const UiRowKind rk = vm.rows[selIdx].kind;
                        if (rk == UiRowKind::Slider || rk == UiRowKind::BipolarSlider) {
                            const int64_t minGap = (g_qpcFreq > 0) ? (g_qpcFreq / 18) : 550000LL; // ~55ms smooth slider tick throttle
                            if (nowQpc - g_audioPrev.lastSliderSfxQpc >= minGap) {
                                sfxToPlay                    = kUiSfxSliderAdjust;
                                g_audioPrev.lastSliderSfxQpc = nowQpc;
                            }
                        } else {
                            sfxToPlay = kUiSfxSelectorAdjust;
                        }
                    }
                } else if (!vm.hideUi) {
                    // Menu-off D-Pad Up/Down (Focal Length) or Left/Right (Aperture) optical click.
                    if (vm.activePrimeIndex != g_audioPrev.activePrimeIndex ||
                        (g_audioPrev.fStop > 0.0f && std::fabs(vm.fStop - g_audioPrev.fStop) > 0.02f)) {
                        sfxToPlay = kUiSfxSelectorAdjust;
                    }
                }
            }
        }

        g_audioPrev.active            = vm.active;
        g_audioPrev.hideAllForCapture = vm.hideAllForCapture;
        g_audioPrev.showEffectsDrawer = vm.showEffectsDrawer;
        g_audioPrev.activeTab         = tabIdx;
        g_audioPrev.selectedRow       = selIdx;
        g_audioPrev.activePrimeIndex  = vm.activePrimeIndex;
        g_audioPrev.fStop             = vm.fStop;
        if (selIdx >= 0) {
            std::snprintf(g_audioPrev.selectedVal, sizeof(g_audioPrev.selectedVal), "%s", vm.rows[selIdx].valueText);
        } else {
            g_audioPrev.selectedVal[0] = '\0';
        }
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (g_pendingFocusLockAudio.exchange(false, std::memory_order_acq_rel) &&
        vm.active && !vm.hideAllForCapture &&
        (vm.focusMode == PhotoModeFocusMode::Auto || vm.focusMode == PhotoModeFocusMode::Manual) &&
        sfxToPlay == 0U) {
        sfxToPlay = kUiSfxToggle;
    }

    g_uiActive.store(vm.active, std::memory_order_release);

    // EventBroadcasterManager::unregister (0x140898D30) is lock-free and frees mgr when the last receiver
    // unregisters on level unload / shutdown. Only broadcast on the verified main client thread while our
    // Photo Mode screen is live and allowAudio == true (never under Loader Lock or level/session teardown).
    if (allowAudio && sfxToPlay != 0U) {
        const DWORD mainTid = g_mainAudioThreadId.load(std::memory_order_acquire);
        if (mainTid != 0U && curTid == mainTid &&
            g_photoModeScreenEntity.load(std::memory_order_acquire) != nullptr) {
            TryBroadcastUiSoundMainThread(sfxToPlay);
        }
    }
}

void ShowPhotoModeToast(const char* text, float seconds) noexcept {
    if (!text || text[0] == '\0') {
        return;
    }
    if (g_qpcFreq <= 0) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;
    }
    const float clampedSec = std::clamp(seconds, 0.25f, 15.0f);
    const int64_t nowQpc   = QueryNowQpc();
    const int64_t expire   = nowQpc + static_cast<int64_t>(static_cast<double>(clampedSec) * static_cast<double>(g_qpcFreq));

    if (!g_uiActive.load(std::memory_order_acquire) && ContainsIgnoreCase(text, "SNAPSHOT SAVED")) {
        g_pendingShutterFlash.store(true, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&g_stateLock);
    std::snprintf(g_toastText, sizeof(g_toastText), "%s", text);
    g_toastStartQpc  = nowQpc;
    g_toastExpireQpc = expire;
    ReleaseSRWLockExclusive(&g_stateLock);
}

void TriggerPhotoModeFocusLockFeedback() noexcept {
    g_pendingFocusLockPulse.store(true, std::memory_order_release);
    g_pendingFocusLockAudio.store(true, std::memory_order_release);
}

bool IsCurrentHudCopFaction() noexcept {
    return g_currentHudIsCop.load(std::memory_order_acquire);
}

bool IsPhotoModeUiReady() noexcept {
    return g_persistentScreenReady.load(std::memory_order_acquire) &&
           g_photoModeScreenEntity.load(std::memory_order_acquire) != nullptr;
}

} // namespace ru::photomode
