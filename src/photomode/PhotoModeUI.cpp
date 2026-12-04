// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeUI.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"
#include "ui/SettingsMenuMod.h"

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
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ru::photomode {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Virtual Addresses, Vtables & Prologues
// ============================================================================

// Hooked Native Frostbite 3 UI Methods (.pdata exact BeginAddress + 16B prologue verified)
constexpr uintptr_t kAddrScreenRenderEntityRender   = 0x14039AAA0ULL; // .pdata chunk 1 ..0x14039AAC4 (end ..0x14039AB1E)
constexpr uintptr_t kAddrScreenRenderDestroyScreen  = 0x14038B8F0ULL; // .pdata 0x14038B8F0..0x14038B924 (Release & dtor)
constexpr uintptr_t kAddrWaypointRenderEntityRender = 0x1407B1880ULL; // .pdata 0x1407B1880..0x1407B1906
constexpr uintptr_t kAddrUIElementEntityInit        = 0x1403790C0ULL; // .pdata chunk 1 ..0x1403790DB

// Native Frostbite 3 UI Audio Broadcast (permanently resident in HP2/HP2 levels/hp2/hp2/layer5_audio_schematic -> audio/ui/ui_playback)
// Verified via ClientEventBroadcasterEntity::onEvent (0x140898DB0) -> getInstance (0x14089A030) -> broadcast (0x140897FE0)
constexpr uintptr_t kGlobalEventBroadcasterMgr      = 0x141D8F948ULL; // EventBroadcasterManager*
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
constexpr uint8_t kPrologWaypointRenderEntityRender[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kPrologUIElementEntityInit[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x8B,
    0xE9, 0xE8, 0x22, 0x96, 0xEA, 0xFF, 0x48, 0x8B,
};

// Verified Frostbite DataContainer Vtable Fallbacks (also resolved dynamically via BlueprintPatcher)
constexpr uintptr_t kVtableUIWidgetBlueprint        = 0x1414AB278ULL;
constexpr uintptr_t kVtableUIScreenRenderEntityData = 0x1414AB838ULL;
constexpr uintptr_t kVtableUIElementLayerEntityData = 0x1414AB528ULL;
constexpr uintptr_t kVtableWidgetRefEntityData      = 0x1414AB7D8ULL;
constexpr uintptr_t kVtableRaceUIWidgetEntityData   = 0x1415C4820ULL;
constexpr uintptr_t kVtableRaceUIFillEntityData     = 0x1415C4A18ULL;
constexpr uintptr_t kVtableRaceUILetterBoxData      = 0x1415C4A88ULL;
constexpr uintptr_t kVtableRaceUIBitmapEntityData   = 0x1415C4B78ULL;
constexpr uintptr_t kVtableRaceUIHThreeSliceData    = 0x1415C4D88ULL; // sizeof == 0x130 (MenuOverlayBaseWidget Header/Footer)
constexpr uintptr_t kVtableRaceUINineSliceData      = 0x1415C4DF8ULL; // sizeof == 0x190 (UIMenuButtonBackground / Popup / Dock)
constexpr uintptr_t kVtableRaceUITextFieldData      = 0x1415C4FF8ULL;
constexpr uintptr_t kVtableRaceUISquashTextData     = 0x1415C5030ULL;
constexpr uintptr_t kVtableRaceUIScrollTextData     = 0x1415C5068ULL;
constexpr uintptr_t kVtableRaceUIDynTextData        = 0x1415C50A0ULL;
constexpr uintptr_t kVtableRaceUITruncTextData      = 0x1415C5110ULL;

constexpr const char* kPhotoModeBlueprintName = "UI/PhotoMode/PhotoModeRootWidget";

// Frostbite UIElementAlignment
constexpr int32_t kAlignLeft   = 0;
constexpr int32_t kAlignRight  = 1;
constexpr int32_t kAlignCenter = 2;

// Frostbite UIElementBlendType (verified at 0x14145D9F0)
constexpr int32_t kBlendAlpha    = 1; // SRC_ALPHA / INV_SRC_ALPHA
constexpr int32_t kBlendAdditive = 2; // SRC_ALPHA / ONE (RGB chromatic outlines & Flash sweeps)

// Frostbite UITextureOrientation (verified from shipped EBX)
constexpr int32_t kTexOrientNormal         = 0;
constexpr int32_t kTexOrientFlipHorizontal = 1;
constexpr int32_t kTexOrientFlipVertical   = 2;
constexpr int32_t kTexOrientFlipBoth       = 3;

// Frostbite UIScreenProjectionMode & UIScreenRenderingPass
constexpr int32_t kProjDefault    = 0;
constexpr int32_t kPassAboveFlash = 1;

// Frostbite EventConnection (sizeof == 0x20, matches SettingsMenuMod)
struct EventSpec {
    fb::s32 id;
};
struct EventConnection {
    fb::DataContainer* source;
    fb::DataContainer* target;
    EventSpec sourceEvent;
    EventSpec targetEvent;
    uint32_t targetType;
};
static_assert(sizeof(EventConnection) == 0x20);

struct RgbColor {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
};

// Exact Shipped Vanilla NFS Rivals Color Palette (extracted directly from EBX blueprints)
constexpr RgbColor kColorWhite      = {1.00f, 1.00f, 1.00f}; // Pure luminous white (titles, active text, outlines, arrows, sliders)
constexpr RgbColor kColorIceFrost   = {0.80f, 0.90f, 1.00f}; // Exact UIMenuButtonBackground fill_bg icy frosted white-blue!
constexpr RgbColor kColorRedChan    = {1.00f, 0.00f, 0.00f}; // Exact Additive red_outline_bg channel
constexpr RgbColor kColorGreenChan  = {0.00f, 1.00f, 0.00f}; // Exact Additive green_outline_bg channel
constexpr RgbColor kColorBlueChan   = {0.00f, 0.00f, 1.00f}; // Exact Additive blue_outline_bg channel
constexpr RgbColor kColorGoldSp     = {1.00f, 0.863f, 0.251f}; // Exact PersistentProfileInfoWidget SP gold (PAUSED / MULTIPLAYER status)
constexpr RgbColor kColorSoftWhite  = {0.94f, 0.96f, 0.98f}; // Soft off-white for compass secondary labels
constexpr RgbColor kColorLevelLock  = {0.72f, 0.96f, 0.84f}; // Subtle Leica/Sony electronic-level lock tint (|roll| <= 0.5 deg)
constexpr RgbColor kColorBlack      = {0.00f, 0.00f, 0.00f}; // Exact vanilla shadow_bg / scrim / ButtonText keycap text

constexpr const char* kPrimeLabels[PhotoModeUiViewModel::kPrimeCount] = {
    "14", "18", "24", "28", "35", "50", "55", "85", "105", "135", "200",
};
constexpr bool kPrimeIsMajor[PhotoModeUiViewModel::kPrimeCount] = {
    true, false, true, false, true, true, false, true, false, true, true,
};

constexpr int kApertureCount = 9;
constexpr float kApertureValues[kApertureCount] = {
    1.4f, 2.0f, 2.8f, 4.0f, 5.6f, 8.0f, 11.0f, 16.0f, 22.0f,
};
constexpr const char* kApertureLabels[kApertureCount] = {
    "1.4", "2.0", "2.8", "4.0", "5.6", "8", "11", "16", "22",
};
constexpr bool kApertureIsMajor[kApertureCount] = {
    true, false, true, false, true, false, true, false, true,
};

constexpr const char* kTabBreadcrumbTitles[static_cast<size_t>(PhotoModeTab::Count)] = {
    "PHOTO MODE / CAMERA",
    "PHOTO MODE / COLOR",
    "PHOTO MODE / WORLD & CAR",
};

// Exact Shipped 1920x1080 Full-Viewport Coordinates (LayoutWithSafeZone = false)
// Verified from MenuOverlayBaseWidget, MenuOverlayWidget, SubMenuSettingsContainerWidget,
// SubMenuSettingsDisplayWidget, UIMenuButtonBackground, UIMenuSelectorButton, UIMenuSliderButton
constexpr float kMarginX                = 192.0f; // Exact MenuOverlayBaseWidget breadcrumb / exit / right margin
constexpr float kProfileRightMarginX    = 166.0f; // Exact MenuOverlayWidget OBJ[9] PersistentProfileInfoWidget Offset.X = -166
constexpr float kCompassFocalPitch      = 46.0f;  // 11 primes * 46 = 460px span ([-230..+230] from screen center)
constexpr float kCompassAperturePitch   = 56.0f;  // 9 f-stops * 56 = 448px span ([-224..+224] from screen center)
constexpr float kCompassTopY            = 56.0f;  // Top of unified dual-axis compass housing (clears HeaderSection rule at Y=158)
constexpr float kCompassSpineY          = 100.0f; // Central optical horizon spine dividing Focal Length (above) & Aperture (below)

constexpr float kListX            = 166.0f; // Exact SubMenuSettingsContainerWidget Offset.X = 166 (label at +24 -> X=190 aligns with header!)
constexpr float kListW            = 778.0f; // Exact UIMenuSelectorButton / UIMenuSliderButton Size.X = 778
constexpr float kListRowH         = 64.0f;  // Exact UIMenuSelectorButton / UIMenuSliderButton Size.Y = 64
constexpr float kListRowPitch     = 72.0f;  // Exact SubMenuSettingsDisplayWidget row pitch = 72px (4, 76, 148, 220...)
constexpr float kListFirstRowY    = 200.0f; // Exact centered 688px container top (196 + 4 = 200; 9 rows end at Y=840)
constexpr float kListLabelX       = kListX + 24.0f;             // 190.0 (exact +24 offset)
constexpr float kListLabelW       = 430.0f;                     // Exact UIMenuSelectorButton label Size.X = 430
constexpr float kListValueW       = 224.0f;                     // Exact UIMenuSelectorButton value & slider bar Size.X = 224
constexpr float kListValueX       = kListX + kListW - 40.0f - kListValueW; // 680.0 (exact -40 from right edge)
constexpr float kListLeftArrowX   = kListX + kListW - 264.0f - 24.0f;      // 656.0 (exact -264 from right edge)
constexpr float kListRightArrowX  = kListX + kListW - 16.0f - 24.0f;       // 904.0 (exact -16 from right edge)
constexpr float kListSliderValX   = kListRightArrowX + 32.0f;              // 936.0 (8px clear outside right arrow, zero overlap!)
constexpr float kListSliderValW   = 144.0f;
constexpr float kNineSliceBleed   = 7.0f;   // Exact UIMenuButtonBackground (-7, -7, +14, +14) 9-slice outer shadow/glow bleed!

constexpr uint32_t Fnv1Hash32(const char* s) noexcept {
    uint32_t h = 5381U;
    if (!s) {
        return h;
    }
    while (*s != '\0') {
        h = ((h * 33U) ^ static_cast<unsigned char>(*s)) & 0xFFFFFFFFU;
        ++s;
    }
    return h;
}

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

// Evaluates exact shipped UI/Menu/UIMenuButtonBackground RGB outline offset tracks (restarted at t = 0 on selection!):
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
// AlphaBlend, Rgb=(1,1,1): holds 0.25 for 0..200ms, linear decay 0.25 -> 0.0 at 500ms, repeats every 3000ms!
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

// ============================================================================
// Low-Level SEH Memory Helpers (Zero-Syscall, Trivially Destructible Locals)
// ============================================================================

__forceinline bool IsPlausibleAddr(uintptr_t addr) noexcept {
    return addr >= 0x100000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

bool SafeReadPtr(uintptr_t addr, uintptr_t& out) noexcept {
    if (!IsPlausibleAddr(addr) || (addr & 0x7ULL) != 0) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadI32(uintptr_t addr, int32_t& out) noexcept {
    if (!IsPlausibleAddr(addr) || (addr & 0x3ULL) != 0) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const int32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU8(uintptr_t addr, uint8_t& out) noexcept {
    if (!IsPlausibleAddr(addr)) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint8_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadCStr(uintptr_t ptrAddr, const char*& outStr) noexcept {
    outStr = nullptr;
    uintptr_t strPtr = 0;
    if (!SafeReadPtr(ptrAddr, strPtr) || !IsPlausibleAddr(strPtr)) {
        return false;
    }
    __try {
        const char* p = reinterpret_cast<const char*>(strPtr);
        for (size_t i = 0; i < 256; ++i) {
            if (p[i] == '\0') {
                outStr = p;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
void WriteFieldSafe(uintptr_t fieldAddr, const T& value) noexcept {
    bool wroteDirect = false;
    __try {
        *reinterpret_cast<T*>(fieldAddr) = value;
        wroteDirect = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        wroteDirect = false;
    }
    if (!wroteDirect) {
        mem::PatchBytes(fieldAddr, &value, sizeof(T));
    }
}

bool SafeWriteU8(uintptr_t addr, uint8_t val) noexcept {
    if (!IsPlausibleAddr(addr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint8_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteVec3(uintptr_t addr, float x, float y, float z) noexcept {
    if (!IsPlausibleAddr(addr) || (addr & 0x3ULL) != 0) {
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

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept {
    if (!str || !suffix) {
        return false;
    }
    const size_t sLen = std::strlen(str);
    const size_t xLen = std::strlen(suffix);
    if (sLen < xLen) {
        return false;
    }
    const char* tail = str + (sLen - xLen);
    for (size_t i = 0; i < xLen; ++i) {
        unsigned char a = static_cast<unsigned char>(tail[i]);
        unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool ContainsIgnoreCase(const char* haystack, const char* needle) noexcept {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    const size_t hLen = std::strlen(haystack);
    const size_t nLen = std::strlen(needle);
    if (hLen < nLen) {
        return false;
    }
    for (size_t i = 0; i + nLen <= hLen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nLen; ++j) {
            unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

void* AllocPermanentAligned(size_t size, size_t alignment = 16) noexcept {
    const size_t safeSize = std::max<size_t>(size, 16);
    void* mem = _aligned_malloc(safeSize, alignment);
    if (mem) {
        std::memset(mem, 0, safeSize);
    }
    return mem;
}

void PinDataContainerRefCount(void* obj) noexcept {
    if (!obj) {
        return;
    }
    // Verified via fb::DataContainer::release (0x14015CD50) & DataContainer::create (0x14014BEF0):
    //   +0x08 (uint16_t): m_refCnt — decremented via `lock xadd dword ptr [rcx+8], -1` & tested via `movzx eax, ax`.
    //   +0x0A (uint16_t): m_flags  — 0x0100=has 16B GUID prefix at [this-0x10], 0x0800=destroyed, 0x2000=in-place.
    const auto base = reinterpret_cast<uintptr_t>(obj);
    *reinterpret_cast<uint16_t*>(base + 0x08) = 0x7FFFU;
    uint16_t& flags = *reinterpret_cast<uint16_t*>(base + 0x0A);
    flags = static_cast<uint16_t>((flags & ~0x0900U) | 0x2000U);
}

// Frostbite 3 fb::CString::~CString (0x14011D710) skips freeing ONLY when the pointer equals
// NFS14.exe's global empty CString sentinel at 0x141A720A0.
const char* GetEmptyFbCString() noexcept {
    constexpr uintptr_t kEngineEmptyCStringAddr = 0x141A720A0ULL;
    uint8_t firstByte = 0xFF;
    if (SafeReadU8(kEngineEmptyCStringAddr, firstByte) && firstByte == 0) {
        return reinterpret_cast<const char*>(kEngineEmptyCStringAddr);
    }
    return "";
}

void* CloneDataContainer(const void* src, size_t byteSize) noexcept {
    if (!src || byteSize < 0x10) {
        return nullptr;
    }
    void* dst = AllocPermanentAligned(byteSize, 16);
    if (!dst) {
        return nullptr;
    }
    std::memcpy(dst, src, byteSize);
    PinDataContainerRefCount(dst);
    return dst;
}

// Frostbite 3 fb::Array<T> / fb::RefArray<T> NEVER allows nullptr: every empty array MUST
// point to a 16B-aligned buffer whose preceding int32_t ([-1]) == 0 (matching 0x141CA6E18).
void* GetEmptyFbArray() noexcept {
    alignas(16) static uint8_t s_emptyArrayBuf[32]{};
    return s_emptyArrayBuf + 16;
}

template <typename T>
T* AllocFbArray(const T* items, size_t count) noexcept {
    if (count == 0 || items == nullptr) {
        return static_cast<T*>(GetEmptyFbArray());
    }
    const size_t totalBytes = 16 + count * sizeof(T);
    auto* raw = static_cast<uint8_t*>(AllocPermanentAligned(totalBytes, 16));
    if (!raw) {
        return static_cast<T*>(GetEmptyFbArray());
    }
    auto* firstElem = reinterpret_cast<T*>(raw + 16);
    reinterpret_cast<int32_t*>(firstElem)[-1] = static_cast<int32_t>(count);
    std::memcpy(firstElem, items, count * sizeof(T));
    return firstElem;
}

template <typename T>
size_t ReadFbArraySpan(uintptr_t arrayFieldAddr, const T*& outPtr) noexcept {
    outPtr = nullptr;
    uintptr_t dataAddr = 0;
    if (!SafeReadPtr(arrayFieldAddr, dataAddr) || !IsPlausibleAddr(dataAddr)) {
        return 0;
    }
    int32_t count = 0;
    if (!SafeReadI32(dataAddr - sizeof(int32_t), count) || count <= 0 || count > 8192) {
        return 0;
    }
    outPtr = reinterpret_cast<const T*>(dataAddr);
    return static_cast<size_t>(count);
}

// ============================================================================
// Persistent Arena & Element Slot Registry (O(1) Hot-Path Entity Matching)
// ============================================================================

enum class ElementKind : uint8_t {
    None            = 0,
    Fill            = 1,
    Bitmap          = 2,
    TextField       = 3,
    LetterBox       = 4,
    HorizThreeSlice = 5,
    NineSlice       = 6,
};

struct UiElementSlot {
    void*              dataPtr = nullptr;
    std::atomic<void*> liveEntity{nullptr};
    ElementKind        kind = ElementKind::None;
    uint8_t            fontTier = 0; // 0=16pt, 1=24pt(Prompts/SliderVal), 2=26pt, 3=32pt(Rows/Values/Subtitle), 4=40-45pt(Title/Selected)
    bool               lastVisible = true;
    float              lastOffsetX = 0.0f;
    float              lastOffsetY = 0.0f;
    float              lastSizeX = 0.0f;
    float              lastSizeY = 0.0f;
    float              lastAnchorX = 0.0f;
    float              lastAnchorY = 0.0f;
    float              lastPosOffX = 0.0f;
    float              lastPosOffY = 0.0f;
    float              lastRotZDeg = 0.0f;
    float              lastScaleX = 1.0f;
    float              lastScaleY = 1.0f;
    RgbColor           lastTint = kColorWhite;
    float              lastAlpha = 1.0f;
    char               nameBuf[32]{};
    char               textBuf[128]{};
};

// Exact shipped UIMenuButtonBackground 5-layer chromatic panel:
// shadow + fill + additive R/G/B outlines (sum to pure luminous white at rest, authentic 1s/8s phosphor motion!)
struct RivalsChromaticPanelSlots {
    int shadow = -1;
    int bg     = -1;
    int lineR  = -1;
    int lineG  = -1;
    int lineB  = -1;
};

constexpr size_t kMaxUiSlots     = 288;
constexpr size_t kArenaStride    = 0x1A0; // >= sizeof(RaceUIElementNineSliceEntityData) (0x190), 16B aligned
constexpr size_t kArenaTotalSize = kMaxUiSlots * kArenaStride;

uint8_t*  g_elementArena = nullptr;
uintptr_t g_arenaBegin   = 0;
uintptr_t g_arenaEnd     = 0;

std::array<UiElementSlot, kMaxUiSlots> g_slots{};
size_t g_slotCount = 0;

// Structured indices into g_slots for all 4 native Frostbite layers (Scrims strictly in Layer 1 BEHIND Header/Paginator/Drawer/Footer!)
struct PhotoModeUiLayout {
    bool  built                 = false;
    bool  hasMenuTextures       = false;
    bool  hasEasyDriveTextures  = false;
    bool  has360ButtonIcons     = false;
    bool  hasPcButtonIcons      = false;
    void* rootBlueprint         = nullptr;
    void* rootWidgetData        = nullptr;

    // Layer 1: Composition Guides + ALL Background Scrims (drawn FIRST, behind Header/Paginator/Compass/Drawer/Footer!)
    int letterBox      = -1;
    int gridLines[4]   = {-1, -1, -1, -1}; // V1, V2, H1, H2
    int headerFade     = -1; // Native "fader" vertical top-to-bottom feathered vignette
    int footerFade     = -1; // Native "fader" bottom-to-top feathered vignette (Rot=180)
    int drawerLeftFade = -1; // Native "frontend_fill_center_fade" soft left-edge scrim (strictly BEHIND headerTitle & paginator!)

    // Layer 2: Exact MenuOverlayBaseWidget/MenuOverlayWidget Header,
    //          Unified Dual-Axis Visual Focal Length + Aperture Optical Compass,
    //          Borderless PersistentProfileInfo-styled Top-Right Status & Viewfinder Reticle
    int headerRule     = -1; // RaceUIElementHorizontalThreeSliceEntityData ("HeaderSection" + "HeaderEnd", Alpha=0.50)
    int headerRuleFall = -1; // 1px hairline fallback if MenuTextureMapping absent
    int headerTitle    = -1; // Tier 4 (45pt FrontEndTitle / 40pt NotificationTitle), pure white @ 1.0, Y=72, X=192, W=420 squashable
    int headerLbBg     = -1; // Pure white PC ButtonText keycap pill
    int headerLbText   = -1; // "[" or "LB" (pure black on white)
    int headerLbIcon   = -1; // 360 LB icon ("ID_CONTROL_ID_BUTTON_LEFT_1", pure white @ 1.0)
    int headerTabPips[static_cast<size_t>(PhotoModeTab::Count)] = {-1, -1, -1}; // "TabSquare" pure white @ 0.50 (230, 260, 290; Y=122)
    int headerTabHi    = -1; // Instant-snap "TabBox" pure white @ 1.00 (MenuOverlayWidget OBJ[6])
    int headerRbBg     = -1; // Pure white PC ButtonText keycap pill
    int headerRbText   = -1; // "]" or "RB" (pure black on white)
    int headerRbIcon   = -1; // 360 RB icon ("ID_CONTROL_ID_BUTTON_RIGHT_1", pure white @ 1.0)

    // Unified Ghost Games Dual-Axis Visual Optical Compass (NO "28mm | f/5.6" text strip!)
    int compassBackdrop      = -1; // Bilateral-fading dark "reward_line" backdrop (zero heavy box!)
    int compassTopRule       = -1; // Subtle top "reward_line" housing hairline
    int compassBotRule       = -1; // Subtle bottom "reward_line" housing hairline
    int compassSpine         = -1; // Central "reward_line" optical horizon spine separating Focal Length & Aperture
    int compassFocalFlash    = -1; // Brief white/ice additive flash across upper track on Focal Length adjust
    int compassApertureFlash = -1; // Brief white/ice additive flash across lower track on Aperture adjust
    int compassIrisBar       = -1; // Symmetric DoF-aperture iris bar along horizon spine (wide at f/1.4, narrow at f/22)
    int compassIrisLeftCap   = -1; // Left vertical tick cap framing symmetric iris bar
    int compassIrisRightCap  = -1; // Right vertical tick cap framing symmetric iris bar
    int compassFocalUnit     = -1; // Subtle "mm" upper-left scale unit cap
    int compassFocalGlow     = -1; // Gliding frosted highlight behind active focal length numeral
    int compassFocalNeedle   = -1; // Downward pointer needle ("arrow", Rot=-90 deg) tracking focal length
    int compassPrimeTicks[PhotoModeUiViewModel::kPrimeCount]{};
    int compassPrimeLabels[PhotoModeUiViewModel::kPrimeCount]{};
    int compassApertureUnit   = -1; // Subtle "f/" lower-left scale unit cap
    int compassApertureGlow   = -1; // Gliding frosted highlight behind active f-stop numeral
    int compassApertureNeedle = -1; // Upward pointer needle ("arrow", Rot=+90 deg) tracking aperture
    int compassApertureTicks[kApertureCount]{};
    int compassApertureLabels[kApertureCount]{};
    int compassFocusText      = -1; // Left compass flank: "AF 14.2m" / "MF 6.0m" / "AF INF" aligned on horizon spine
    int compassEvText         = -1; // Right compass flank: "0.0 EV" / "+0.3 EV" / "-1.7 EV" aligned on horizon spine

    int statusModeText  = -1; // Tier 3 (32pt) right-aligned borderless at -166: "ORBIT CAMERA" / "FREE-FLY CAMERA"
    int statusStateText = -1; // Tier 1 (24pt) right-aligned borderless at -166: pure SP-gold "PAUSED" / "MULTIPLAYER" or "LIVE"

    // Ultra-Minimal Leica/Sony Center Frame + Working Split Artificial Horizon (13 slots, centered at 960x540)
    int reticleCorners[8] = {-1, -1, -1, -1, -1, -1, -1, -1}; // 4 delicate 1.5px corner L-brackets framing 72x48px 3:2 box
    int reticleCenterDot  = -1;                               // Pinpoint 2x2px center focus dot at (960, 540)
    int horizonRef[2]     = {-1, -1};                         // 2 static level reference ticks flanking at (-50, 0) & (+50, 0)
    int horizonBars[2]    = {-1, -1};                         // 2 live rotating collinear horizon wings (r=±26px, 20x1.5px)

    // Layer 3: Borderless Left Settings List (100% Shipped Vanilla ALL DRIVE / PC SETTINGS Parity!)
    // Exact UIMenuButtonBackground + UIMenuSelectorButton / UIMenuSliderButton (ZERO vertical sliding!)
    RivalsChromaticPanelSlots drawerSel{}; // Exact UIMenuButtonBackground 5-layer right-fading frosted bar + RGB chromatic outline
    int drawerSelFlash          = -1; // Exact UIMenuButtonBackground OBJ[2] AlphaBlend Flash sweep
    int drawerSelLabel          = -1; // Tier 4 (45pt/40pt) Selected Row Label (0ms snap, Offset=(24, -2), Alpha=1.00)
    int drawerSelLeftArrow      = -1; // Native "arrow" bitmap (24x24, Rot=0 deg, exact 0.50 endpoint dim)
    int drawerSelRightArrow     = -1; // Native "arrow" bitmap (24x24, Rot=180 deg, exact 0.50 endpoint dim)
    int drawerSelSliderTrack    = -1; // Selected-only 224x8 vanilla UIMenuSliderButton barBG (ry + 28, Alpha=0.25)
    int drawerSelSliderFill     = -1; // Selected-only 224x8 vanilla UIMenuSliderButton bar (ry + 28, Alpha=1.00, no thumb notch!)
    int drawerSelSliderZeroTick = -1; // Selected-only 2x12 center zero-line tick for BipolarSlider rows
    int drawerSelSliderVal      = -1; // Selected-only crisp value readout right outside right arrow (X=936, zero overlap!)
    int drawerScrollUp          = -1; // Native "WhiteArrow" (32x32, Rot=-90 deg, Alpha=1.00; fallback "NavArrow")
    int drawerScrollDown        = -1; // Native "WhiteArrow" (32x32, Rot=+90 deg, Alpha=1.00; fallback "NavArrow")
    struct DrawerRowSlots {
        int label    = -1; // Tier 3 (32pt) Idle unselected label (Alpha=0.50, hidden on selected row)
        int value    = -1; // Tier 3 (32pt squashable) Selector/Action/Unselected-Slider value (Alpha=0.50 idle / 1.00 selected)
        int lockIcon = -1; // Native "item_locked" padlock icon for disabled/MP-locked rows
    };
    DrawerRowSlots drawerRows[PhotoModeUiViewModel::kMaxVisibleRows]{};

    // Layer 4: Exact MenuOverlayBaseWidget Footer, up to 8 Uncrowded Context-Aware Prompts,
    //          SharedTier1NotificationOneLineWidget Toast & Shutter Flash
    static constexpr int kPromptCount = 8; // Slot 0 = Left Exit, Slots 1..7 = Right Context-Aware Prompts
    int footerRule     = -1; // RaceUIElementHorizontalThreeSliceEntityData (HeaderSection FlipV + HeaderEnd FlipV/FlipBoth, Alpha=0.50)
    int footerRuleFall = -1; // 1px hairline fallback
    int promptKeyBg[kPromptCount]{};
    int promptKeyText[kPromptCount]{};
    int promptKeyIcon[kPromptCount]{};
    int promptLabelText[kPromptCount]{};

    // Exact SharedTier1NotificationOneLineWidget toast (bilateral-fading reward_line + reward_line_blur + additive Flash)
    int toastBg        = -1;
    int toastTopShadow = -1;
    int toastBotShadow = -1;
    int toastTopLine   = -1;
    int toastBotLine   = -1;
    int toastFlash     = -1;
    int toastText      = -1;

    int shutterFlash   = -1;
};

PhotoModeUiLayout g_layout{};

// ============================================================================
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
    float   lastFocusDist         = -1.0f;
    bool    lastAutoFocus         = true;
    float   lastExposureEv        = 0.0f;

    // Exact shipped UIMenuSelectorButton/SliderButton + UIMenuButtonBackground timers (restarted at t = 0 on row switch!)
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
// Runtime Synchronization & Hook State (Zero thread_local!)
// ============================================================================

SRWLOCK g_stateLock = SRWLOCK_INIT;
PhotoModeUiViewModel g_viewModel{};
char    g_toastText[128]{};
int64_t g_toastStartQpc  = 0;
int64_t g_toastExpireQpc = 0;
int64_t g_qpcFreq        = 0;

SRWLOCK g_blueprintLock = SRWLOCK_INIT;
ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_patchedHudBlueprints{};
static_assert(std::is_trivially_destructible_v<decltype(g_patchedHudBlueprints)>);
void* g_cachedFrontEndTitleFont    = nullptr; // Harvested from permanently resident UI/StaticBundle if observed
void* g_cachedFrontEndSubtitleFont = nullptr; // Harvested from permanently resident UI/StaticBundle if observed

std::atomic<bool>        g_installed{false};
std::atomic<bool>        g_shuttingDown{false};
std::atomic<bool>        g_uiAudioReady{false};
std::atomic<DWORD>       g_mainAudioThreadId{0};
std::atomic<int32_t>     g_activeHookCalls{0};
std::atomic<bool>        g_uiActive{false};
std::atomic<bool>        g_currentHudIsCop{false};
std::atomic<bool>        g_pendingShutterFlash{false};
std::atomic<bool>        g_pendingFocusLockPulse{false};
std::atomic<bool>        g_pendingFocusLockAudio{false};
std::atomic<void*>       g_photoModeScreenEntity{nullptr};
std::atomic<const void*> g_photoModeScreenDataRacer{nullptr};
std::atomic<const void*> g_photoModeScreenDataCop{nullptr};

// Main-thread UI audio edge detector (updated ONLY inside SyncPhotoModeUI under g_stateLock;
// broadcast called outside g_stateLock on the exact same client/main thread!)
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
    if (!SafeReadPtr(kGlobalEventBroadcasterMgr, mgrAddr) || !IsPlausibleAddr(mgrAddr)) {
        return;
    }
    uintptr_t vecBegin = 0;
    uintptr_t vecEnd   = 0;
    if (!SafeReadPtr(mgrAddr + 0x00, vecBegin) || !SafeReadPtr(mgrAddr + 0x08, vecEnd) ||
        !IsPlausibleAddr(vecBegin) || !IsPlausibleAddr(vecEnd) ||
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
ru::NoDestruct<SafetyHookInline> g_waypointRenderHook{};
ru::NoDestruct<SafetyHookInline> g_uiElementInitHook{};

struct ScopedHookCall {
    ScopedHookCall() noexcept {
        g_activeHookCalls.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ScopedHookCall() noexcept {
        g_activeHookCalls.fetch_sub(1, std::memory_order_acq_rel);
    }
};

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
    for (size_t i = 0; i < g_slotCount && i < kMaxUiSlots; ++i) {
        g_slots[i].liveEntity.store(nullptr, std::memory_order_release);
    }
}

// ============================================================================
// Priority-Ranked 5-Tier Resident Font & TextureMapping Harvester (Racer/Cop)
// ============================================================================

struct HarvestedHudResources {
    // 5 crisp $FFDIN font tiers verified resident in BOTH uidrivingasracer & uidrivingascop (+ UI/StaticBundle):
    //   Tier 4 (Title / Selected Row, 45pt/40pt, DropShadow): FrontEndTitle > NotificationTitle > EasyDrive_Header
    //   Tier 3 (Unselected Row / Values / Subtitle, 32pt, LetterSpacing=0.0): FrontEndSubtitle > NotificationMessage > EasyDrive_Header > SubObjective
    //   Tier 2 (26pt, DropShadow): SubObjective > FrontEndButtons > RacerFont24pt
    //   Tier 1 (Footer Prompts / Selected Slider Value / Status, 24pt, DropShadow): FrontEndButtons > EventFontShadow24pt > SubObjective > RacerFont24pt
    //   Tier 0 (Compass Numerals / Keycaps, 16pt): RacerFont16pt > HudUnits > FrontEndButtons
    void* fontTitle    = nullptr; int rankTitle    = 99;
    void* fontSubtitle = nullptr; int rankSubtitle = 99;
    void* fontValue    = nullptr; int rankValue    = 99;
    void* fontPrompt   = nullptr; int rankPrompt   = 99;
    void* fontSmall    = nullptr; int rankSmall    = 99;
    void* fontFallback = nullptr;

    std::vector<void*> textureMappings;
    void* textureMappingsArr   = nullptr;
    bool  hasMenuTextures      = false;
    bool  hasEasyDriveTextures = false;
    bool  has360ButtonIcons    = false;
    bool  hasPcButtonIcons     = false;
};

void ConsiderHarvestedFont(void* fontPtr, const char* fontName, HarvestedHudResources& out) noexcept {
    if (!fontPtr || !fontName || fontName[0] == '\0') {
        return;
    }
    if (!out.fontFallback) {
        out.fontFallback = fontPtr;
    }

    auto tryRank = [](void*& dst, int& bestRank, int rank, void* candidate) noexcept {
        if (rank < bestRank) {
            bestRank = rank;
            dst      = candidate;
        }
    };

    // Tier 4: 45pt/40pt $FFDIN + DropShadow (Header Breadcrumb Title & Selected Row Label)
    if (ContainsIgnoreCase(fontName, "FrontEndTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontTitle, out.rankTitle, 2, fontPtr);
    }

    // Tier 3: 32pt $FFDIN + DropShadow (NotificationMessage has LetterSpacing=0.0 matching FrontEndSubtitle; beats EasyDrive_Header LetterSpacing=1.0!)
    if (ContainsIgnoreCase(fontName, "FrontEndSubtitle")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationMessage")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontSubtitle, out.rankSubtitle, 3, fontPtr);
    }

    // Tier 2: 26pt $FFDIN + DropShadow
    if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontValue, out.rankValue, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontValue, out.rankValue, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EventFontShadow24pt")) {
        tryRank(out.fontValue, out.rankValue, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontValue, out.rankValue, 3, fontPtr);
    }

    // Tier 1: 24pt $FFDIN + DropShadow (Exact shipped MenuOverlayWidget Footer Prompt Font & Selected Slider Value)
    if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontPrompt, out.rankPrompt, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EventFontShadow24pt")) {
        tryRank(out.fontPrompt, out.rankPrompt, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontPrompt, out.rankPrompt, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontPrompt, out.rankPrompt, 3, fontPtr);
    }

    // Tier 0: 16pt $FFDIN crisp (Compass Numerals, Scale Caps, Pure Black PC Keycap Text)
    if (ContainsIgnoreCase(fontName, "RacerFont16pt")) {
        tryRank(out.fontSmall, out.rankSmall, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "HudUnits")) {
        tryRank(out.fontSmall, out.rankSmall, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontSmall, out.rankSmall, 2, fontPtr);
    }
}

struct HarvestVtables {
    uintptr_t widgetRef  = 0;
    uintptr_t textField  = 0;
    uintptr_t squashText = 0;
    uintptr_t scrollText = 0;
    uintptr_t dynText    = 0;
    uintptr_t truncText  = 0;

    bool IsTextFieldBase(uintptr_t vft) const noexcept {
        return vft != 0 &&
               (vft == textField || vft == squashText || vft == scrollText || vft == dynText || vft == truncText);
    }
};

void HarvestHudResourcesRecursive(
    uintptr_t widgetBpAddr,
    const HarvestVtables& vfts,
    int depth,
    std::unordered_set<uintptr_t>& visited,
    std::unordered_set<uintptr_t>& seenMappings,
    HarvestedHudResources& out) {
    if (depth > 8 || !IsPlausibleAddr(widgetBpAddr) || !visited.insert(widgetBpAddr).second) {
        return;
    }

    uintptr_t rootObj = 0;
    if (!SafeReadPtr(widgetBpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }

    // Collect ALL unique resident UITextureMappingAsset* across the entire HUD widget hierarchy:
    //   - UI/Textures/Generic/AutoSphere/MenuTextureMapping (HeaderSection, HeaderEnd, TabSquare, TabBox,
    //     arrow, NavArrow, fader, reward_line, reward_line_blur, frontend_fill_*, frontend_line_*, frontend_shadow_*, item_locked)
    //   - UI/Textures/Generic/ControlIcons/360ButtonIconTextureMappingAsset (25 Xbox 360 icons incl. D_ALL)
    //   - UI/Textures/Generic/ControlIcons/PCButtonIconTextureMappingAsset (12 PC keycap textures incl. Arrows/Space/Tab)
    void* const* mappings = nullptr;
    const size_t mappingCount = ReadFbArraySpan<void*>(rootObj + 0x28, mappings);
    for (size_t mi = 0; mi < mappingCount && mi < 128; ++mi) {
        const auto mAddr = reinterpret_cast<uintptr_t>(mappings[mi]);
        if (!IsPlausibleAddr(mAddr) || !seenMappings.insert(mAddr).second) {
            continue;
        }
        out.textureMappings.push_back(mappings[mi]);
        const char* mappingName = nullptr;
        if (SafeReadCStr(mAddr + 0x10, mappingName) && mappingName) {
            if (ContainsIgnoreCase(mappingName, "MenuTextureMapping")) {
                out.hasMenuTextures = true;
            }
            if (ContainsIgnoreCase(mappingName, "SharedEasyDriveTextureMap")) {
                out.hasEasyDriveTextures = true;
            }
            if (ContainsIgnoreCase(mappingName, "360ButtonIconTextureMappingAsset")) {
                out.has360ButtonIcons = true;
            }
            if (ContainsIgnoreCase(mappingName, "PCButtonIconTextureMappingAsset")) {
                out.hasPcButtonIcons = true;
            }
        }
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        void* const* elems = nullptr;
        const size_t elemCount = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(layers[li]) + 0x20, elems);
        for (size_t ei = 0; ei < elemCount; ++ei) {
            if (!elems[ei]) {
                continue;
            }
            const auto elemAddr = reinterpret_cast<uintptr_t>(elems[ei]);
            uintptr_t elemVft = 0;
            if (!SafeReadPtr(elemAddr, elemVft)) {
                continue;
            }

            if (elemVft == vfts.widgetRef) {
                uintptr_t childBp = 0;
                if (SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleAddr(childBp)) {
                    HarvestHudResourcesRecursive(childBp, vfts, depth + 1, visited, seenMappings, out);
                }
                continue;
            }

            if (vfts.IsTextFieldBase(elemVft)) {
                uintptr_t fontPtr = 0;
                const char* fontName = nullptr;
                if (SafeReadPtr(elemAddr + 0x100, fontPtr) && IsPlausibleAddr(fontPtr) &&
                    SafeReadCStr(fontPtr + 0x10, fontName) && fontName && fontName[0] != '\0') {
                    ConsiderHarvestedFont(reinterpret_cast<void*>(fontPtr), fontName, out);
                }
            }
        }
    }
}

void FinalizeHarvestedResources(HarvestedHudResources& res) noexcept {
    if (!res.fontPrompt)   res.fontPrompt   = res.fontValue ? res.fontValue : (res.fontSubtitle ? res.fontSubtitle : res.fontFallback);
    if (!res.fontValue)    res.fontValue    = res.fontPrompt ? res.fontPrompt : res.fontFallback;
    if (!res.fontSubtitle) res.fontSubtitle = res.fontValue ? res.fontValue : res.fontFallback;
    if (!res.fontTitle)    res.fontTitle    = res.fontSubtitle ? res.fontSubtitle : res.fontFallback;
    if (!res.fontSmall)    res.fontSmall    = res.fontPrompt ? res.fontPrompt : res.fontFallback;
    if (!res.textureMappings.empty()) {
        res.textureMappingsArr = AllocFbArray(res.textureMappings.data(), res.textureMappings.size());
    }
}

void* ResolveFontForTier(const HarvestedHudResources& res, uint8_t tier) noexcept {
    switch (tier) {
        case 4:  return res.fontTitle;
        case 3:  return res.fontSubtitle;
        case 2:  return res.fontValue;
        case 1:  return res.fontPrompt;
        case 0:
        default: return res.fontSmall;
    }
}

// ============================================================================
// Self-Contained Native Frostbite 3 Element Builders (Arena-Backed)
// ============================================================================

bool EnsureElementArenaAllocated() noexcept {
    if (g_elementArena != nullptr) {
        return true;
    }
    g_elementArena = static_cast<uint8_t*>(AllocPermanentAligned(kArenaTotalSize, 16));
    if (!g_elementArena) {
        return false;
    }
    g_arenaBegin = reinterpret_cast<uintptr_t>(g_elementArena);
    g_arenaEnd   = g_arenaBegin + kArenaTotalSize;
    return true;
}

void InitUIElementBase(
    uintptr_t addr,
    uintptr_t vft,
    const char* instName,
    float x,
    float y,
    float w,
    float h,
    bool visible,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    float rotZDeg = 0.0f) noexcept {
    const char* const emptyStr = GetEmptyFbCString();
    *reinterpret_cast<uintptr_t*>(addr + 0x00)   = vft;
    PinDataContainerRefCount(reinterpret_cast<void*>(addr));
    *reinterpret_cast<uint32_t*>(addr + 0x10)    = 0x02000000U; // EntityData::Flags
    *reinterpret_cast<const char**>(addr + 0x18) = (instName && instName[0] != '\0') ? instName : emptyStr;
    // UIElementTransform (+0x20): Rotation (+0x20), RotationPivot (+0x30 = {0.5, 0.5, 0.0} verified in vanilla EBX), Z (+0x40), PropertyName (+0x48)
    *reinterpret_cast<float*>(addr + 0x28)       = rotZDeg;
    *reinterpret_cast<float*>(addr + 0x30)       = 0.5f;
    *reinterpret_cast<float*>(addr + 0x34)       = 0.5f;
    *reinterpret_cast<float*>(addr + 0x38)       = 0.0f;
    *reinterpret_cast<const char**>(addr + 0x48) = emptyStr;
    // UIElementColor (+0x50): white (1,1,1,1), PropertyName=""
    *reinterpret_cast<float*>(addr + 0x50)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x54)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x58)       = 1.0f;
    *reinterpret_cast<float*>(addr + 0x60)       = 1.0f;
    *reinterpret_cast<const char**>(addr + 0x68) = emptyStr;
    // InstanceNameHash, Size, LayoutMode(AnchorOffset=0), Offset, Anchor
    // Verified in 0x14034E564: pos = (parentSize - elemSize) * anchor + offset
    *reinterpret_cast<uint32_t*>(addr + 0x90)    = Fnv1Hash32(instName);
    *reinterpret_cast<float*>(addr + 0x94)       = w;
    *reinterpret_cast<float*>(addr + 0x98)       = h;
    *reinterpret_cast<int32_t*>(addr + 0x9C)     = 0; // UILayoutMode_AnchorOffset
    *reinterpret_cast<float*>(addr + 0xA0)       = x;
    *reinterpret_cast<float*>(addr + 0xA4)       = y;
    *reinterpret_cast<float*>(addr + 0xA8)       = anchorX;
    *reinterpret_cast<float*>(addr + 0xAC)       = anchorY;
    *reinterpret_cast<uint8_t*>(addr + 0xC8)     = visible ? 1 : 0;
}

void InitRaceUIElementPart(uintptr_t addr, RgbColor tint, float alpha, int32_t blendMode = kBlendAlpha) noexcept {
    // Tint (+0xD0), Scale (+0xE0 = {1,1,1}), Alpha (+0xF0), BlendMode (+0xF4)
    *reinterpret_cast<float*>(addr + 0xD0)   = tint.r;
    *reinterpret_cast<float*>(addr + 0xD4)   = tint.g;
    *reinterpret_cast<float*>(addr + 0xD8)   = tint.b;
    *reinterpret_cast<float*>(addr + 0xE0)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE4)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE8)   = 1.0f;
    *reinterpret_cast<float*>(addr + 0xF0)   = alpha;
    *reinterpret_cast<int32_t*>(addr + 0xF4) = blendMode;
}

int AllocSlot(ElementKind kind, void*& outDataPtr) noexcept {
    outDataPtr = nullptr;
    if (g_slotCount >= kMaxUiSlots || !EnsureElementArenaAllocated()) {
        return -1;
    }
    const size_t idx = g_slotCount++;
    void* ptr = g_elementArena + idx * kArenaStride;
    std::memset(ptr, 0, kArenaStride);
    g_slots[idx].dataPtr = ptr;
    g_slots[idx].liveEntity.store(nullptr, std::memory_order_relaxed);
    g_slots[idx].kind       = kind;
    g_slots[idx].textBuf[0] = '\0';
    outDataPtr              = ptr;
    return static_cast<int>(idx);
}

int CreateFillElement(
    std::vector<void*>& layerElems,
    const char* name,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    int32_t blendMode = kBlendAlpha) noexcept {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::Fill, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementFillEntityData");
    if (vft == 0) vft = kVtableRaceUIFillEntityData;

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY);
    InitRaceUIElementPart(addr, tint, alpha, blendMode);

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
}

int CreateBitmapElement(
    std::vector<void*>& layerElems,
    const char* name,
    const char* textureId,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = false,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    float rotZDeg = 0.0f,
    int32_t blendMode = kBlendAlpha) noexcept {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::Bitmap, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementBitmapEntityData");
    if (vft == 0) vft = kVtableRaceUIBitmapEntityData;

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY, rotZDeg);
    InitRaceUIElementPart(addr, tint, alpha, blendMode);

    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", textureId ? textureId : "");
    // RaceUIElementBitmapEntityData::TextureId (+0x100) — read live by ClientRaceUIElementBitmapEntity::draw
    *reinterpret_cast<const char**>(addr + 0x100) = (s.textBuf[0] != '\0') ? s.textBuf : GetEmptyFbCString();

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
}

// Native RaceUIElementHorizontalThreeSliceEntityData (vft 0x1415C4D88, sizeof 0x130)
// Exact vanilla MenuOverlayBaseWidget header & footer divider rule with 45-deg angled corner wings!
int CreateHorizontalThreeSliceElement(
    std::vector<void*>& layerElems,
    const char* name,
    const char* centerTex,
    int32_t centerOrient,
    const char* leftTex,
    float leftW,
    int32_t leftOrient,
    const char* rightTex,
    float rightW,
    int32_t rightOrient,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.5f,
    float anchorY = 0.0f) noexcept {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::HorizThreeSlice, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementHorizontalThreeSliceEntityData");
    if (vft == 0) vft = kVtableRaceUIHThreeSliceData;

    const char* const emptyStr = GetEmptyFbCString();
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY);
    InitRaceUIElementPart(addr, tint, alpha);

    *reinterpret_cast<const char**>(addr + 0x100) = (centerTex && centerTex[0]) ? centerTex : emptyStr;
    *reinterpret_cast<int32_t*>(addr + 0x108)     = centerOrient;
    *reinterpret_cast<const char**>(addr + 0x110) = (leftTex && leftTex[0]) ? leftTex : emptyStr;
    *reinterpret_cast<float*>(addr + 0x118)       = leftW;
    *reinterpret_cast<int32_t*>(addr + 0x11C)     = leftOrient;
    *reinterpret_cast<const char**>(addr + 0x120) = (rightTex && rightTex[0]) ? rightTex : emptyStr;
    *reinterpret_cast<float*>(addr + 0x128)       = rightW;
    *reinterpret_cast<int32_t*>(addr + 0x12C)     = rightOrient;

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
}

// Native RaceUIElementNineSliceEntityData (vft 0x1415C4DF8, sizeof 0x190)
// Supports both closed symmetrical panels (MapFilterBG / PopupWidget / ButtonText)
// and right-fading vanilla selection highlights (UIMenuButtonBackground with RightWidth = 0.0 on fill!)
struct NineSliceSpec {
    const char* center   = "";
    const char* left     = "";
    const char* right    = "";
    const char* top      = "";
    const char* bottom   = "";
    const char* topLeft  = "";
    const char* topRight = "";
    const char* botLeft  = "";
    const char* botRight = "";
    float leftW  = 16.0f;
    float rightW = 16.0f;
    float edgeH  = 16.0f;
};

int CreateNineSliceElement(
    std::vector<void*>& layerElems,
    const char* name,
    const NineSliceSpec& spec,
    float x,
    float y,
    float w,
    float h,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    int32_t blendMode = kBlendAlpha) noexcept {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::NineSlice, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementNineSliceEntityData");
    if (vft == 0) vft = kVtableRaceUINineSliceData;

    const char* const emptyStr = GetEmptyFbCString();
    auto texOrEmpty = [emptyStr](const char* t) noexcept -> const char* {
        return (t && t[0] != '\0') ? t : emptyStr;
    };

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY);
    InitRaceUIElementPart(addr, tint, alpha, blendMode);

    *reinterpret_cast<const char**>(addr + 0x100) = texOrEmpty(spec.center);
    *reinterpret_cast<int32_t*>(addr + 0x108)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x110) = texOrEmpty(spec.left);
    *reinterpret_cast<float*>(addr + 0x118)       = spec.leftW;
    *reinterpret_cast<int32_t*>(addr + 0x11C)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x120) = texOrEmpty(spec.right);
    *reinterpret_cast<float*>(addr + 0x128)       = spec.rightW;
    *reinterpret_cast<int32_t*>(addr + 0x12C)     = kTexOrientFlipHorizontal;
    *reinterpret_cast<const char**>(addr + 0x130) = texOrEmpty(spec.top);
    *reinterpret_cast<float*>(addr + 0x138)       = spec.edgeH;
    *reinterpret_cast<int32_t*>(addr + 0x13C)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x140) = texOrEmpty(spec.bottom);
    *reinterpret_cast<float*>(addr + 0x148)       = spec.edgeH;
    *reinterpret_cast<int32_t*>(addr + 0x14C)     = kTexOrientFlipVertical;
    *reinterpret_cast<const char**>(addr + 0x150) = texOrEmpty(spec.topLeft);
    *reinterpret_cast<int32_t*>(addr + 0x158)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x160) = texOrEmpty(spec.topRight);
    *reinterpret_cast<int32_t*>(addr + 0x168)     = kTexOrientFlipHorizontal;
    *reinterpret_cast<const char**>(addr + 0x170) = texOrEmpty(spec.botLeft);
    *reinterpret_cast<int32_t*>(addr + 0x178)     = kTexOrientFlipVertical;
    *reinterpret_cast<const char**>(addr + 0x180) = texOrEmpty(spec.botRight);
    *reinterpret_cast<int32_t*>(addr + 0x188)     = kTexOrientFlipBoth;

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
}

// Preset NineSlice specs verified byte-for-byte from shipped NFS Rivals EBX
// Compact 8px corner NineSlice for small pure white PC ButtonText keycap pills
constexpr NineSliceSpec kSpecPillFill = {
    "frontend_fill_center", "frontend_fill_left", "frontend_fill_left",
    "frontend_fill_top", "frontend_fill_top",
    "frontend_fill_corner", "frontend_fill_corner",
    "frontend_fill_corner", "frontend_fill_corner",
    8.0f, 8.0f, 8.0f,
};
// Exact UIMenuButtonBackground right-fading frosted selection highlight specs!
// NOTE: RightWidth = 0.0 on fill_bg (OBJ[6]) so frontend_fill_center_fade stretches smoothly to right edge!
constexpr NineSliceSpec kSpecFadeFill = {
    "frontend_fill_center_fade", "frontend_fill_left", "",
    "frontend_fill_top_fade", "frontend_fill_top_fade",
    "frontend_fill_corner", "",
    "frontend_fill_corner", "",
    16.0f, 0.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeLine = {
    "", "frontend_line_left", "",
    "frontend_line_top_fade", "frontend_line_top_fade",
    "frontend_line_corner", "",
    "frontend_line_corner", "",
    16.0f, 16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeShadow = {
    "", "frontend_shadow_left", "",
    "frontend_shadow_top_fade", "frontend_shadow_top_fade",
    "frontend_shadow_corner", "",
    "frontend_shadow_corner", "",
    16.0f, 16.0f, 16.0f,
};

// Creates an exact vanilla UIMenuButtonBackground 5-layer right-fading chromatic panel:
// shadow + fill + additive R/G/B outlines!
RivalsChromaticPanelSlots CreateRivalsChromaticPanel(
    std::vector<void*>& layerElems,
    const char* prefix,
    float ox,
    float oy,
    float w,
    float h,
    RgbColor fillTint,
    float fillAlpha,
    float outlineAlpha,
    float shadowAlpha,
    bool visible,
    float ax = 0.0f,
    float ay = 0.0f) noexcept {
    RivalsChromaticPanelSlots p{};
    char nm[32]{};

    const float bx = ox + (2.0f * ax - 1.0f) * kNineSliceBleed;
    const float by = oy + (2.0f * ay - 1.0f) * kNineSliceBleed;
    const float bw = w + 2.0f * kNineSliceBleed;
    const float bh = h + 2.0f * kNineSliceBleed;

    std::snprintf(nm, sizeof(nm), "%s_sh", prefix);
    p.shadow = CreateNineSliceElement(
        layerElems, nm, kSpecFadeShadow, bx, by, bw, bh, kColorBlack, shadowAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_bg", prefix);
    p.bg = CreateNineSliceElement(
        layerElems, nm, kSpecFadeFill, bx, by, bw, bh, fillTint, fillAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_lr", prefix);
    p.lineR = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorRedChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    std::snprintf(nm, sizeof(nm), "%s_lg", prefix);
    p.lineG = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorGreenChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    std::snprintf(nm, sizeof(nm), "%s_lb", prefix);
    p.lineB = CreateNineSliceElement(
        layerElems, nm, kSpecFadeLine, bx, by, bw, bh, kColorBlueChan, outlineAlpha, visible, ax, ay, kBlendAdditive);
    return p;
}

int CreateTextElement(
    std::vector<void*>& layerElems,
    const HarvestedHudResources& res,
    uint8_t fontTier,
    const char* name,
    const char* initialText,
    float x,
    float y,
    float w,
    float h,
    int32_t hAlign,
    RgbColor tint,
    float alpha,
    bool visible = true,
    float anchorX = 0.0f,
    float anchorY = 0.0f,
    bool squashable = false) noexcept {
    void* fontStyle = ResolveFontForTier(res, fontTier);
    if (!fontStyle) {
        return -1; // Never instantiate a TextField with a null FontStyle!
    }
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::TextField, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = squashable
                        ? fb_patch::FindVtableForClass("RaceUIElementSquashableTextFieldEntityData")
                        : fb_patch::FindVtableForClass("RaceUIElementTextFieldEntityData");
    if (vft == 0) {
        vft = squashable ? kVtableRaceUISquashTextData : kVtableRaceUITextFieldData;
    }

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible, anchorX, anchorY);
    InitRaceUIElementPart(addr, tint, alpha);

    s.fontTier = fontTier;
    std::snprintf(s.textBuf, sizeof(s.textBuf), "%s", initialText ? initialText : "");

    // RaceUIElementTextFieldBaseEntityData (+0x100..+0x112) & RaceUIElementTextFieldEntityData (+0x120)
    *reinterpret_cast<void**>(addr + 0x100)       = fontStyle;
    *reinterpret_cast<int32_t*>(addr + 0x108)     = kAlignCenter; // VerticalAlignment
    *reinterpret_cast<int32_t*>(addr + 0x10C)     = hAlign;       // HorizontalAlignment
    *reinterpret_cast<uint8_t*>(addr + 0x110)     = 0;            // Multiline
    *reinterpret_cast<uint8_t*>(addr + 0x111)     = 0;            // Wordwrap
    *reinterpret_cast<uint8_t*>(addr + 0x112)     = 1;            // ApplyTintToEffects
    *reinterpret_cast<const char**>(addr + 0x120) = s.textBuf;

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastAnchorX = anchorX;
    s.lastAnchorY = anchorY;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
}

int CreateLetterBoxElement(
    std::vector<void*>& layerElems,
    const char* name) noexcept {
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::LetterBox, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementLetterBoxEntityData");
    if (vft == 0) vft = kVtableRaceUILetterBoxData;

    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    UiElementSlot& s = g_slots[static_cast<size_t>(idx)];
    std::snprintf(s.nameBuf, sizeof(s.nameBuf), "%s", name ? name : "");
    InitUIElementBase(addr, vft, s.nameBuf, 0.0f, 0.0f, 1920.0f, 804.0f, false, 0.5f, 0.5f);
    // LetterBox reads UIElementEntityData::Color (+0x50..+0x60) directly -> dark cinema bars
    *reinterpret_cast<float*>(addr + 0x50)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x54)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x58)   = 0.0f;
    *reinterpret_cast<float*>(addr + 0x60)   = 0.94f;
    *reinterpret_cast<float*>(addr + 0xD0)   = 0.0f; // PortionToDraw
    *reinterpret_cast<uint8_t*>(addr + 0xD4) = 0;    // DrawSides

    s.lastVisible = false;
    s.lastOffsetX = 0.0f;
    s.lastOffsetY = 0.0f;
    s.lastSizeX   = 1920.0f;
    s.lastSizeY   = 804.0f;
    s.lastAnchorX = 0.5f;
    s.lastAnchorY = 0.5f;
    layerElems.push_back(ptr);
    return idx;
}

void* CreateLayerData(const char* layerName, const std::vector<void*>& elems) noexcept {
    void* layer = AllocPermanentAligned(0x68, 16);
    if (!layer) {
        return nullptr;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("UIElementLayerEntityData");
    if (vft == 0) vft = kVtableUIElementLayerEntityData;

    const char* const emptyStr = GetEmptyFbCString();
    const auto addr = reinterpret_cast<uintptr_t>(layer);
    *reinterpret_cast<uintptr_t*>(addr + 0x00)   = vft;
    PinDataContainerRefCount(layer);
    *reinterpret_cast<uint32_t*>(addr + 0x10)    = 0x02000000U;
    *reinterpret_cast<const char**>(addr + 0x18) = (layerName && layerName[0] != '\0') ? layerName : emptyStr;
    *reinterpret_cast<void***>(addr + 0x20)      =
        elems.empty() ? static_cast<void**>(GetEmptyFbArray()) : AllocFbArray(elems.data(), elems.size());
    *reinterpret_cast<void**>(addr + 0x28)       = GetEmptyFbArray(); // CustomInclusionCritera (NEVER nullptr)
    *reinterpret_cast<uint32_t*>(addr + 0x30)    = 0x01010101U;       // SP, MP, Win32, Xenon
    *reinterpret_cast<uint32_t*>(addr + 0x34)    = 0x01010101U;       // Ps3, Gen4a, Gen4b, SD
    *reinterpret_cast<uint8_t*>(addr + 0x38)     = 1;                 // HD
    *reinterpret_cast<const char**>(addr + 0x50) = emptyStr;
    *reinterpret_cast<const char**>(addr + 0x58) = emptyStr;
    *reinterpret_cast<uint8_t*>(addr + 0x60)     = 1;                 // Visible
    return layer;
}

// Updates resident FontStyle* & TextureMappings* pointers if HUD compartment reloaded (Racer <-> Cop switch)
void RefreshBlueprintResources(const HarvestedHudResources& res) noexcept {
    if (!g_layout.built) {
        return;
    }
    g_layout.hasMenuTextures      = res.hasMenuTextures;
    g_layout.hasEasyDriveTextures = res.hasEasyDriveTextures;
    g_layout.has360ButtonIcons    = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons     = res.hasPcButtonIcons;
    if (g_layout.rootWidgetData && res.textureMappingsArr) {
        *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(g_layout.rootWidgetData) + 0x28) = res.textureMappingsArr;
    }
    for (size_t i = 0; i < g_slotCount && i < kMaxUiSlots; ++i) {
        if (g_slots[i].kind == ElementKind::TextField && g_slots[i].dataPtr) {
            if (void* f = ResolveFontForTier(res, g_slots[i].fontTier); f != nullptr) {
                *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(g_slots[i].dataPtr) + 0x100) = f;
            }
        }
    }
}

void* BuildOrUpdatePhotoModeRootBlueprint(const HarvestedHudResources& res) {
    if (g_layout.built && g_layout.rootBlueprint != nullptr) {
        RefreshBlueprintResources(res);
        return g_layout.rootBlueprint;
    }

    if (!EnsureElementArenaAllocated()) {
        return nullptr;
    }
    g_slotCount                   = 0;
    g_layout.hasMenuTextures      = res.hasMenuTextures;
    g_layout.hasEasyDriveTextures = res.hasEasyDriveTextures;
    g_layout.has360ButtonIcons    = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons     = res.hasPcButtonIcons;

    // ------------------------------------------------------------------------
    // Layer 1: Composition Guides + ALL Background Scrims
    // CRITICAL (MenuDrivingWidget OBJ[29] parity): ALL scrims (headerFade, footerFade,
    // drawerLeftFade) MUST live in Layer 1 BEHIND Header/Paginator/Compass/Drawer/Footer
    // so pure white {1,1,1} text & paginator are NEVER veiled by a 50% black scrim!
    // ------------------------------------------------------------------------
    std::vector<void*> layer1Elems;
    g_layout.letterBox    = CreateLetterBoxElement(layer1Elems, "pm_letterbox");
    g_layout.gridLines[0] = CreateFillElement(layer1Elems, "pm_grid_v1", 0.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.34f, false, 1.0f / 3.0f, 0.0f);
    g_layout.gridLines[1] = CreateFillElement(layer1Elems, "pm_grid_v2", 0.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.34f, false, 2.0f / 3.0f, 0.0f);
    g_layout.gridLines[2] = CreateFillElement(layer1Elems, "pm_grid_h1", 0.0f, 0.0f, 3840.0f, 2.0f, kColorWhite, 0.34f, false, 0.5f, 1.0f / 3.0f);
    g_layout.gridLines[3] = CreateFillElement(layer1Elems, "pm_grid_h2", 0.0f, 0.0f, 3840.0f, 2.0f, kColorWhite, 0.34f, false, 0.5f, 2.0f / 3.0f);

    // Feathered edge dark gradient scrims — strictly behind Layers 2, 3, and 4!
    g_layout.headerFade = CreateBitmapElement(
        layer1Elems, "pm_hdr_fade", "fader",
        0.0f, 0.0f, 3840.0f, 196.0f, kColorBlack, 0.50f, true, 0.5f, 0.0f, 0.0f);
    g_layout.footerFade = CreateBitmapElement(
        layer1Elems, "pm_ftr_fade", "fader",
        0.0f, 0.0f, 3840.0f, 168.0f, kColorBlack, 0.50f, true, 0.5f, 1.0f, 180.0f);
    g_layout.drawerLeftFade = CreateBitmapElement(
        layer1Elems, "pm_drw_lfade", "frontend_fill_center_fade",
        0.0f, 0.0f, 1040.0f, 1080.0f, kColorBlack, 0.50f, true, 0.0f, 0.0f, 0.0f);
    void* layer1 = CreateLayerData("PM_Layer_Guides_Scrims", layer1Elems);

    // ------------------------------------------------------------------------
    // Layer 2: Exact MenuOverlayBaseWidget / MenuOverlayWidget Header & Paginator,
    //          Unified Ghost Games Dual-Axis Visual Optical Compass (Focal Length + Aperture),
    //          Borderless PersistentProfileInfo-Styled Top-Right Status & Viewfinder Reticle
    // ------------------------------------------------------------------------
    std::vector<void*> layer2Elems;

    // Exact MenuOverlayBaseWidget header 3-slice rule (Offset=(0, 68), Size=(1784, 104), Alpha=0.50)
    g_layout.headerRule = CreateHorizontalThreeSliceElement(
        layer2Elems, "pm_hdr_rule",
        "HeaderSection", kTexOrientNormal,
        "HeaderEnd", 104.0f, kTexOrientNormal,
        "HeaderEnd", 104.0f, kTexOrientFlipHorizontal,
        0.0f, 68.0f, 1784.0f, 104.0f, kColorWhite, 0.50f, true, 0.5f, 0.0f);
    g_layout.headerRuleFall = CreateFillElement(
        layer2Elems, "pm_hdr_divf", 0.0f, 158.0f, 1728.0f, 1.0f, kColorWhite, 0.50f, false, 0.5f, 0.0f);

    // Top-Left: Exact MenuOverlayBaseWidget OBJ[3] breadcrumb — pure white {1,1,1} @ 1.0, Y=72, X=192!
    // Uses RaceUIElementSquashableTextFieldEntityData (0x1415C5030, W=420 -> X=[192..612]) so it clears top-center compass cleanly!
    g_layout.headerTitle = CreateTextElement(
        layer2Elems, res, 4, "pm_hdr_title", kTabBreadcrumbTitles[0],
        kMarginX, 72.0f, 420.0f, 48.0f, kAlignLeft, kColorWhite, 1.00f, true, 0.0f, 0.0f, /*squashable=*/true);

    // Exact MenuOverlayWidget Tab Paginator (ZERO animation!):
    // LB at (192, 118), TabSquare at (230 + t*30, 122) @ 0.50, instant-snap TabBox @ 1.00, RB at (320, 118)
    g_layout.headerLbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_lb_bg", kSpecPillFill,
        kMarginX - 3.5f, 118.5f, 39.0f, 31.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerLbText = CreateTextElement(
        layer2Elems, res, 0, "pm_hdr_lb_tx", "[",
        kMarginX, 122.0f, 32.0f, 24.0f, kAlignCenter, kColorBlack, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerLbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_lb_ic", "ID_CONTROL_ID_BUTTON_LEFT_1",
        kMarginX, 124.0f, 35.0f, 20.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f);

    for (size_t t = 0; t < static_cast<size_t>(PhotoModeTab::Count); ++t) {
        char nm[24]{};
        std::snprintf(nm, sizeof(nm), "pm_tpip_%zu", t);
        g_layout.headerTabPips[t] = CreateBitmapElement(
            layer2Elems, nm, "TabSquare",
            230.0f + static_cast<float>(t) * 30.0f, 122.0f, 24.0f, 24.0f,
            kColorWhite, 0.50f, true, 0.0f, 0.0f);
    }
    // Instant-snap solid pure white "TabBox" active tab square (MenuOverlayWidget OBJ[6])
    g_layout.headerTabHi = CreateBitmapElement(
        layer2Elems, "pm_tpip_hi", "TabBox",
        230.0f, 122.0f, 24.0f, 24.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);

    g_layout.headerRbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_rb_bg", kSpecPillFill,
        320.0f - 3.5f, 118.5f, 39.0f, 31.0f, kColorWhite, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerRbText = CreateTextElement(
        layer2Elems, res, 0, "pm_hdr_rb_tx", "]",
        320.0f, 122.0f, 32.0f, 24.0f, kAlignCenter, kColorBlack, 1.00f, true, 0.0f, 0.0f);
    g_layout.headerRbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_rb_ic", "ID_CONTROL_ID_BUTTON_RIGHT_1",
        320.0f, 124.0f, 35.0f, 20.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f);

    // ------------------------------------------------------------------------
    // Top-Center: Unified Ghost Games Dual-Axis Visual Optical Compass
    // Centered cleanly between headerTitle (X<=612) & status (X>=1394), above HeaderSection (Y=158).
    // Soft bilateral-fading reward_line housing (ZERO boxy card, ZERO "28mm | f/5.6" text line!):
    //   Upper Scale (Y=58..99):  11 real 35mm primes (14..200mm) + ticks + downward arrow needle (-90 deg)
    //   Center Spine (Y=100):    reward_line optical horizon + symmetric DoF-aperture iris bar (wide f/1.4 -> narrow f/22)
    //   Lower Scale (Y=103..144): 9 physical f-stops (1.4..22) + ticks + upward arrow needle (+90 deg)
    // ------------------------------------------------------------------------
    g_layout.compassBackdrop = CreateBitmapElement(
        layer2Elems, "pm_cmp_bg", "reward_line",
        0.0f, kCompassTopY, 740.0f, 90.0f, kColorBlack, 0.44f, true, 0.5f, 0.0f, 0.0f);
    g_layout.compassTopRule = CreateBitmapElement(
        layer2Elems, "pm_cmp_tr", "reward_line",
        0.0f, kCompassTopY, 640.0f, 1.0f, kColorWhite, 0.22f, true, 0.5f, 0.0f, 0.0f);
    g_layout.compassBotRule = CreateBitmapElement(
        layer2Elems, "pm_cmp_br", "reward_line",
        0.0f, kCompassTopY + 89.0f, 640.0f, 1.0f, kColorWhite, 0.22f, true, 0.5f, 0.0f, 0.0f);
    g_layout.compassFocalFlash = CreateBitmapElement(
        layer2Elems, "pm_cmp_ffl", "reward_line",
        0.0f, kCompassTopY + 2.0f, 560.0f, 41.0f, kColorIceFrost, 0.0f, false, 0.5f, 0.0f, 0.0f, kBlendAdditive);
    g_layout.compassApertureFlash = CreateBitmapElement(
        layer2Elems, "pm_cmp_afl", "reward_line",
        0.0f, kCompassSpineY + 2.0f, 560.0f, 41.0f, kColorIceFrost, 0.0f, false, 0.5f, 0.0f, 0.0f, kBlendAdditive);

    // Subtle frosted highlight pills behind active prime & active f-stop numerals (gliding smoothly!)
    g_layout.compassFocalGlow = CreateFillElement(
        layer2Elems, "pm_cmp_fgl", 0.0f, kCompassTopY + 5.0f, 38.0f, 22.0f, kColorIceFrost, 0.24f, true, 0.5f, 0.0f);
    g_layout.compassApertureGlow = CreateFillElement(
        layer2Elems, "pm_cmp_agl", 0.0f, kCompassSpineY + 18.0f, 40.0f, 22.0f, kColorIceFrost, 0.24f, true, 0.5f, 0.0f);

    // Central optical horizon spine (508px -> [-254..+254], cleanly clearing left Focus & right EV flanks!)
    g_layout.compassSpine = CreateBitmapElement(
        layer2Elems, "pm_cmp_spn", "reward_line",
        0.0f, kCompassSpineY, 508.0f, 2.0f, kColorWhite, 0.55f, true, 0.5f, 0.0f, 0.0f);
    g_layout.compassIrisBar = CreateFillElement(
        layer2Elems, "pm_cmp_irs", 0.0f, kCompassSpineY, 240.0f, 3.0f, kColorIceFrost, 0.88f, true, 0.5f, 0.0f);
    g_layout.compassIrisLeftCap = CreateFillElement(
        layer2Elems, "pm_cmp_ilc", 0.0f, kCompassSpineY - 3.0f, 2.0f, 9.0f, kColorWhite, 0.90f, true, 0.5f, 0.0f);
    g_layout.compassIrisRightCap = CreateFillElement(
        layer2Elems, "pm_cmp_irc", 0.0f, kCompassSpineY - 3.0f, 2.0f, 9.0f, kColorWhite, 0.90f, true, 0.5f, 0.0f);

    // Tiny crisp optical scale unit caps ("mm" upper-left, "f/" lower-left) right-aligned cleanly at relX=-260 (X=700)
    g_layout.compassFocalUnit = CreateTextElement(
        layer2Elems, res, 0, "pm_cmp_fu", "mm",
        -278.0f, kCompassTopY + 5.0f, 36.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.45f, true, 0.5f, 0.0f);
    g_layout.compassApertureUnit = CreateTextElement(
        layer2Elems, res, 0, "pm_cmp_au", "f/",
        -278.0f, kCompassSpineY + 18.0f, 36.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.45f, true, 0.5f, 0.0f);

    // Symmetrical compass horizon-spine flanks (Y=89..111, centered at Y=100, ZERO overlap with headerTitle X<=612 or status X>=1394!):
    //   Left flank  (Focus): relX=-302, W=84 -> X=[616..700], right-aligned flush with "mm" & "f/" at X=700
    //   Right flank (EV):    relX=+302, W=84 -> X=[1220..1304], left-aligned symmetrically at X=1220
    g_layout.compassFocusText = CreateTextElement(
        layer2Elems, res, 0, "pm_cmp_foc", "AF 4.2m",
        -302.0f, kCompassSpineY - 11.0f, 84.0f, 22.0f, kAlignRight, kColorSoftWhite, 0.62f, true, 0.5f, 0.0f, /*squashable=*/true);
    g_layout.compassEvText = CreateTextElement(
        layer2Elems, res, 0, "pm_cmp_ev", "0.0 EV",
        302.0f, kCompassSpineY - 11.0f, 84.0f, 22.0f, kAlignLeft, kColorSoftWhite, 0.52f, true, 0.5f, 0.0f, /*squashable=*/true);

    // Upper Scale: 11 real 35mm prime ticks & numerals
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        const float relX  = static_cast<float>(i - 5) * kCompassFocalPitch;
        const bool major  = kPrimeIsMajor[i];
        const float tickH = major ? 9.0f : 5.0f;
        const float tickW = major ? 2.0f : 1.0f;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_ptick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_plbl_%d", i);
        g_layout.compassPrimeTicks[i] = CreateFillElement(
            layer2Elems, nTick, relX, kCompassSpineY - tickH, tickW, tickH, kColorWhite, 0.40f, true, 0.5f, 0.0f);
        g_layout.compassPrimeLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kPrimeLabels[i],
            relX, kCompassTopY + 5.0f, 44.0f, 22.0f, kAlignCenter, kColorWhite, 0.40f, true, 0.5f, 0.0f);
    }

    // Lower Scale: 9 physical f-stop ticks & numerals
    for (int i = 0; i < kApertureCount; ++i) {
        const float relX  = static_cast<float>(i - 4) * kCompassAperturePitch;
        const bool major  = kApertureIsMajor[i];
        const float tickH = major ? 8.0f : 5.0f;
        const float tickW = major ? 2.0f : 1.0f;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_atick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_albl_%d", i);
        g_layout.compassApertureTicks[i] = CreateFillElement(
            layer2Elems, nTick, relX, kCompassSpineY + 3.0f, tickW, tickH, kColorWhite, 0.40f, true, 0.5f, 0.0f);
        g_layout.compassApertureLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kApertureLabels[i],
            relX, kCompassSpineY + 18.0f, 48.0f, 22.0f, kAlignCenter, kColorWhite, 0.40f, true, 0.5f, 0.0f);
    }

    // Crisp dual pointer needles: downward ("arrow" Rot=-90 deg) for Focal Length, upward ("arrow" Rot=+90 deg) for Aperture!
    g_layout.compassFocalNeedle = CreateBitmapElement(
        layer2Elems, "pm_cmp_fnd", "arrow",
        0.0f, kCompassSpineY - 14.0f, 12.0f, 12.0f, kColorWhite, 1.00f, true, 0.5f, 0.0f, -90.0f);
    g_layout.compassApertureNeedle = CreateBitmapElement(
        layer2Elems, "pm_cmp_and", "arrow",
        0.0f, kCompassSpineY + 4.0f, 12.0f, 12.0f, kColorWhite, 1.00f, true, 0.5f, 0.0f, 90.0f);

    // Top-Right: Clean Borderless PersistentProfileInfoWidget-styled Status (exact MenuOverlayWidget OBJ[9] Offset=(-166, 74)!)
    g_layout.statusModeText = CreateTextElement(
        layer2Elems, res, 3, "pm_st_md", "ORBIT CAMERA",
        -kProfileRightMarginX, 74.0f, 360.0f, 36.0f, kAlignRight, kColorWhite, 1.00f, true, 1.0f, 0.0f);
    g_layout.statusStateText = CreateTextElement(
        layer2Elems, res, 1, "pm_st_tx", "PAUSED",
        -kProfileRightMarginX, 112.0f, 360.0f, 28.0f, kAlignRight, kColorGoldSp, 1.00f, true, 1.0f, 0.0f);

    // Ultra-Minimal Leica/Sony Center Frame + Working Split Artificial Horizon (13 slots, Anchor=(0.5, 0.5) -> exact 960x540)
    //   1. 4 delicate 1.5px corner L-brackets (zero-overlap corners, 11px outer legs framing clean 72x48px 3:2 box)
    //   2. 1 pinpoint 2x2px center focus dot at exact (960, 540)
    //   3. 2 static horizontal level reference ticks flanking left/right at (-50, 0) & (+50, 0) (12x1.5px)
    //   4. 2 live rotating collinear horizon wings (20x1.5px, Offset=(0,0), orbit radius ±26px -> open ±16px center gap!)
    g_layout.reticleCorners[0] = CreateFillElement(layer2Elems, "pm_ret_tl_h", -30.50f, -23.25f, 11.0f, 1.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[1] = CreateFillElement(layer2Elems, "pm_ret_tl_v", -35.25f, -17.75f,  1.5f, 9.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[2] = CreateFillElement(layer2Elems, "pm_ret_tr_h",  30.50f, -23.25f, 11.0f, 1.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[3] = CreateFillElement(layer2Elems, "pm_ret_tr_v",  35.25f, -17.75f,  1.5f, 9.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[4] = CreateFillElement(layer2Elems, "pm_ret_bl_h", -30.50f,  23.25f, 11.0f, 1.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[5] = CreateFillElement(layer2Elems, "pm_ret_bl_v", -35.25f,  17.75f,  1.5f, 9.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[6] = CreateFillElement(layer2Elems, "pm_ret_br_h",  30.50f,  23.25f, 11.0f, 1.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCorners[7] = CreateFillElement(layer2Elems, "pm_ret_br_v",  35.25f,  17.75f,  1.5f, 9.5f, kColorWhite, 0.40f, true, 0.5f, 0.5f);
    g_layout.reticleCenterDot  = CreateFillElement(layer2Elems, "pm_ret_dot",    0.00f,   0.00f,  2.0f, 2.0f, kColorWhite, 0.55f, true, 0.5f, 0.5f);

    g_layout.horizonRef[0]  = CreateFillElement(layer2Elems, "pm_hor_rl", -50.0f, 0.0f, 12.0f, 1.5f, kColorWhite,     0.34f, true, 0.5f, 0.5f);
    g_layout.horizonRef[1]  = CreateFillElement(layer2Elems, "pm_hor_rr",  50.0f, 0.0f, 12.0f, 1.5f, kColorWhite,     0.34f, true, 0.5f, 0.5f);
    g_layout.horizonBars[0] = CreateFillElement(layer2Elems, "pm_hor_bl",   0.0f, 0.0f, 20.0f, 1.5f, kColorLevelLock, 0.78f, true, 0.5f, 0.5f);
    g_layout.horizonBars[1] = CreateFillElement(layer2Elems, "pm_hor_br",   0.0f, 0.0f, 20.0f, 1.5f, kColorLevelLock, 0.78f, true, 0.5f, 0.5f);

    void* layer2 = CreateLayerData("PM_Layer_Header_Compass", layer2Elems);

    // ------------------------------------------------------------------------
    // Layer 3: Borderless Left Settings List (100% Shipped Vanilla ALL DRIVE / PC SETTINGS Parity!)
    // Exact UIMenuButtonBackground (6 layers, center-pivoted Scale.y unfold + 0.95 recoil, ZERO sliding!)
    // + UIMenuSelectorButton / UIMenuSliderButton (32pt Idle @ 0.50 -> 45/40pt Selected @ 1.00!)
    // ------------------------------------------------------------------------
    std::vector<void*> layer3Elems;

    // Exact UIMenuButtonBackground right-fading frosted highlight + RGB additive chromatic outline (778x64 -> 792x78 at -7,-7)
    g_layout.drawerSel = CreateRivalsChromaticPanel(
        layer3Elems, "pm_dsel",
        kListX, kListFirstRowY, kListW, kListRowH,
        kColorIceFrost, 0.50f, 1.00f, 0.75f, true, 0.0f, 0.0f);

    // Exact UIMenuButtonBackground OBJ[2] Flash sweep overlay (AlphaBlend, {1,1,1}, 792x78 at -7,-7, RightWidth=0)
    g_layout.drawerSelFlash = CreateNineSliceElement(
        layer3Elems, "pm_dsel_fl", kSpecFadeFill,
        kListX - kNineSliceBleed, kListFirstRowY - kNineSliceBleed,
        kListW + 2.0f * kNineSliceBleed, kListRowH + 2.0f * kNineSliceBleed,
        kColorWhite, 0.0f, false, 0.0f, 0.0f, kBlendAlpha);

    // Exact UIMenuSelectorButton/SliderButton Selected label (Tier 4 45pt/40pt, Offset=(24, -2), Alpha=1.00, 0ms snap!)
    g_layout.drawerSelLabel = CreateTextElement(
        layer3Elems, res, 4, "pm_dsel_lbl", "",
        kListLabelX, kListFirstRowY - 2.0f, kListLabelW, kListRowH,
        kAlignLeft, kColorWhite, 1.00f, false, 0.0f, 0.0f, /*squashable=*/true);

    // Exact UIMenuSelectorButton & UIMenuSliderButton flanking "arrow" chevrons (24x24, ry+20, Rot=0 / 180 deg)
    g_layout.drawerSelLeftArrow = CreateBitmapElement(
        layer3Elems, "pm_sarr_l", "arrow",
        kListLeftArrowX, kListFirstRowY + 20.0f, 24.0f, 24.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f, 0.0f);
    g_layout.drawerSelRightArrow = CreateBitmapElement(
        layer3Elems, "pm_sarr_r", "arrow",
        kListRightArrowX, kListFirstRowY + 20.0f, 24.0f, 24.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f, 180.0f);

    // Selected-row-only exact vanilla UIMenuSliderButton barBG (224x8 @ 0.25) + bar (224x8 @ 1.00) at ry + 28,
    // plus subtle bipolar zeroTick (2x12) and crisp live value readout cleanly outside right arrow (X=936, zero overlap!)
    g_layout.drawerSelSliderTrack = CreateFillElement(
        layer3Elems, "pm_strk", kListValueX, kListFirstRowY + 28.0f, kListValueW, 8.0f, kColorWhite, 0.25f, false, 0.0f, 0.0f);
    g_layout.drawerSelSliderFill = CreateFillElement(
        layer3Elems, "pm_sfil", kListValueX, kListFirstRowY + 28.0f, 112.0f, 8.0f, kColorWhite, 1.00f, false, 0.0f, 0.0f);
    g_layout.drawerSelSliderZeroTick = CreateFillElement(
        layer3Elems, "pm_szro", kListValueX + kListValueW * 0.5f - 1.0f, kListFirstRowY + 26.0f, 2.0f, 12.0f, kColorWhite, 0.72f, false, 0.0f, 0.0f);
    g_layout.drawerSelSliderVal = CreateTextElement(
        layer3Elems, res, 1, "pm_sval", "",
        kListSliderValX, kListFirstRowY, kListSliderValW, kListRowH,
        kAlignLeft, kColorWhite, 0.96f, false, 0.0f, 0.0f, /*squashable=*/true);

    // Exact SubMenuSettingsDisplayWidget OBJ[2,3] scroll arrows: "WhiteArrow" (32x32, Alpha=1.0, Rot=-90 Up / +90 Down), fallback "NavArrow"
    const char* scrollTex = res.hasEasyDriveTextures ? "WhiteArrow" : "NavArrow";
    const float scrollW   = res.hasEasyDriveTextures ? 32.0f : 12.0f;
    const float scrollH   = res.hasEasyDriveTextures ? 32.0f : 24.0f;
    g_layout.drawerScrollUp = CreateBitmapElement(
        layer3Elems, "pm_scr_up", scrollTex,
        kListX + kListW * 0.5f - scrollW * 0.5f, kListFirstRowY - scrollH - 4.0f, scrollW, scrollH,
        kColorWhite, 1.00f, false, 0.0f, 0.0f, -90.0f);
    g_layout.drawerScrollDown = CreateBitmapElement(
        layer3Elems, "pm_scr_dn", scrollTex,
        kListX + kListW * 0.5f - scrollW * 0.5f, kListFirstRowY + 8.0f * kListRowPitch + kListRowH + 8.0f, scrollW, scrollH,
        kColorWhite, 1.00f, false, 0.0f, 0.0f, 90.0f);

    for (int r = 0; r < PhotoModeUiViewModel::kMaxVisibleRows; ++r) {
        const float ry = kListFirstRowY + static_cast<float>(r) * kListRowPitch;
        char nLbl[32]{}, nVal[32]{}, nLck[32]{};
        std::snprintf(nLbl, sizeof(nLbl), "pm_rlbl_%d", r);
        std::snprintf(nVal, sizeof(nVal), "pm_rval_%d", r);
        std::snprintf(nLck, sizeof(nLck), "pm_rlck_%d", r);

        auto& slot    = g_layout.drawerRows[r];
        // Tier 3 (32pt FrontEndSubtitle / NotificationMessage): exact Idle label (Alpha=0.50)
        slot.label    = CreateTextElement(layer3Elems, res, 3, nLbl, "", kListLabelX, ry, kListLabelW, kListRowH, kAlignLeft, kColorWhite, 0.50f, false, 0.0f, 0.0f, /*squashable=*/true);
        // Tier 3 (32pt squashable): exact UIMenuSquashableSelectorButton & Idle Slider percent value (Alpha=0.50 idle / 1.00 selected)
        slot.value    = CreateTextElement(layer3Elems, res, 3, nVal, "", kListValueX, ry, kListValueW, kListRowH, kAlignCenter, kColorWhite, 0.50f, false, 0.0f, 0.0f, /*squashable=*/true);
        slot.lockIcon = CreateBitmapElement(layer3Elems, nLck, "item_locked", kListValueX - 32.0f, ry + 21.0f, 22.0f, 22.0f, kColorWhite, 0.30f, false, 0.0f, 0.0f);
    }

    void* layer3 = CreateLayerData("PM_Layer_Drawer", layer3Elems);

    // ------------------------------------------------------------------------
    // Layer 4: Exact MenuOverlayBaseWidget Footer (CenterOrientation = FlipVertical, Alpha=0.50),
    //          7 Context-Aware Uncrowded Vanilla Prompts (Y=958, Alpha=0.75, 8px/24px gaps),
    //          Exact SharedTier1NotificationOneLineWidget Toast & Shutter Flash
    // ------------------------------------------------------------------------
    std::vector<void*> layer4Elems;
    // Exact MenuOverlayBaseWidget footer (Offset=(0, -68), Center=HeaderSection FlipVertical, Ends=HeaderEnd FlipV/FlipBoth, Alpha=0.50)
    g_layout.footerRule = CreateHorizontalThreeSliceElement(
        layer4Elems, "pm_ftr_rule",
        "HeaderSection", kTexOrientFlipVertical,
        "HeaderEnd", 104.0f, kTexOrientFlipVertical,
        "HeaderEnd", 104.0f, kTexOrientFlipBoth,
        0.0f, -68.0f, 1784.0f, 104.0f, kColorWhite, 0.50f, true, 0.5f, 1.0f);
    g_layout.footerRuleFall = CreateFillElement(
        layer4Elems, "pm_ftr_divf", 0.0f, -158.0f, 1728.0f, 1.0f, kColorWhite, 0.50f, false, 0.5f, 1.0f);

    // 7 dynamically positioned prompt slots (Anchor=(0, 1), centerline exact Y=958 / -122 from bottom!)
    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        char nKBg[32]{}, nKTxt[32]{}, nKIco[32]{}, nLbl[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_pkbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_pktx_%d", i);
        std::snprintf(nKIco, sizeof(nKIco), "pm_pkic_%d", i);
        std::snprintf(nLbl,  sizeof(nLbl),  "pm_plb_%d",  i);

        g_layout.promptKeyBg[i] = CreateNineSliceElement(
            layer4Elems, nKBg, kSpecPillFill,
            kMarginX, -106.5f, 52.0f, 31.0f, kColorWhite, 1.00f, false, 0.0f, 1.0f);
        g_layout.promptKeyText[i] = CreateTextElement(
            layer4Elems, res, 0, nKTxt, "",
            kMarginX, -110.0f, 45.0f, 24.0f, kAlignCenter, kColorBlack, 1.00f, false, 0.0f, 1.0f);
        g_layout.promptKeyIcon[i] = CreateBitmapElement(
            layer4Elems, nKIco, "ID_CONTROL_ID_BUTTON_PRIMARY",
            kMarginX, -108.0f, 28.0f, 28.0f, kColorWhite, 1.00f, false, 0.0f, 1.0f);
        // Tier 1 (24pt FrontEndButtons + DropShadow): exact shipped MenuOverlayWidget prompt font (Alpha=0.75)!
        g_layout.promptLabelText[i] = CreateTextElement(
            layer4Elems, res, 1, nLbl, "",
            kMarginX + 36.0f, -108.0f, 150.0f, 28.0f, kAlignLeft, kColorWhite, 0.75f, false, 0.0f, 1.0f);
    }

    // Exact SharedTier1NotificationOneLineWidget Toast Banner (top-center below header rule, works while driving too!)
    constexpr float kToastY = 176.0f;
    g_layout.toastBg = CreateBitmapElement(
        layer4Elems, "pm_tst_bg", "reward_line",
        0.0f, kToastY, 820.0f, 56.0f, kColorBlack, 0.52f, false, 0.5f, 0.0f, 0.0f);
    g_layout.toastTopShadow = CreateBitmapElement(
        layer4Elems, "pm_tst_tsh", "reward_line_blur",
        0.0f, kToastY - 4.0f, 820.0f, 8.0f, kColorBlack, 0.28f, false, 0.5f, 0.0f, 0.0f);
    g_layout.toastBotShadow = CreateBitmapElement(
        layer4Elems, "pm_tst_bsh", "reward_line_blur",
        0.0f, kToastY + 52.0f, 820.0f, 8.0f, kColorBlack, 0.28f, false, 0.5f, 0.0f, 0.0f);
    g_layout.toastTopLine = CreateBitmapElement(
        layer4Elems, "pm_tst_tln", "reward_line",
        0.0f, kToastY, 860.0f, 2.0f, kColorWhite, 0.45f, false, 0.5f, 0.0f, 0.0f);
    g_layout.toastBotLine = CreateBitmapElement(
        layer4Elems, "pm_tst_bln", "reward_line",
        0.0f, kToastY + 54.0f, 860.0f, 2.0f, kColorWhite, 0.45f, false, 0.5f, 0.0f, 0.0f);
    g_layout.toastFlash = CreateBitmapElement(
        layer4Elems, "pm_tst_fl", "reward_line",
        0.0f, kToastY, 920.0f, 56.0f, kColorWhite, 0.0f, false, 0.5f, 0.0f, 0.0f, kBlendAdditive);
    g_layout.toastText = CreateTextElement(
        layer4Elems, res, 3, "pm_tst_tx", "",
        0.0f, kToastY + 2.0f, 780.0f, 52.0f, kAlignCenter, kColorWhite, 1.00f, false, 0.5f, 0.0f);

    // Full-screen Camera Shutter White Flash Overlay (drawn last, decays smoothly AFTER capture!)
    g_layout.shutterFlash = CreateFillElement(
        layer4Elems, "pm_shutter", 0.0f, 0.0f, 3840.0f, 2160.0f, kColorWhite, 0.0f, false, 0.5f, 0.5f);

    void* layer4 = CreateLayerData("PM_Layer_Footer", layer4Elems);

    // ------------------------------------------------------------------------
    // Root RaceUIWidgetEntityData + UIWidgetBlueprint
    // ------------------------------------------------------------------------
    void* rootWidget = AllocPermanentAligned(0xB0, 16);
    void* rootBp     = AllocPermanentAligned(0x48, 16);
    if (!rootWidget || !rootBp || !layer1 || !layer2 || !layer3 || !layer4) {
        return nullptr;
    }

    void* allLayers[4]{layer1, layer2, layer3, layer4};
    uintptr_t widgetVft = fb_patch::FindVtableForClass("RaceUIWidgetEntityData");
    if (widgetVft == 0) widgetVft = kVtableRaceUIWidgetEntityData;
    uintptr_t bpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
    if (bpVft == 0) bpVft = kVtableUIWidgetBlueprint;

    const char* const emptyStr = GetEmptyFbCString();
    const auto wAddr = reinterpret_cast<uintptr_t>(rootWidget);
    *reinterpret_cast<uintptr_t*>(wAddr + 0x00)   = widgetVft;
    PinDataContainerRefCount(rootWidget);
    *reinterpret_cast<uint32_t*>(wAddr + 0x10)    = 0x02000000U;
    *reinterpret_cast<float*>(wAddr + 0x18)       = 1920.0f;
    *reinterpret_cast<float*>(wAddr + 0x1C)       = 1080.0f;
    *reinterpret_cast<void***>(wAddr + 0x20)      = AllocFbArray(allLayers, 4);
    *reinterpret_cast<void**>(wAddr + 0x28)       = res.textureMappingsArr ? res.textureMappingsArr : GetEmptyFbArray();
    *reinterpret_cast<void**>(wAddr + 0x30)       = GetEmptyFbArray(); // Components
    *reinterpret_cast<const char**>(wAddr + 0x48) = emptyStr;
    *reinterpret_cast<const char**>(wAddr + 0x50) = emptyStr;
    *reinterpret_cast<void**>(wAddr + 0x58)       = GetEmptyFbArray(); // InputEvents
    *reinterpret_cast<uint8_t*>(wAddr + 0x60)     = 1;    // Visible
    *reinterpret_cast<float*>(wAddr + 0x68)       = 1.0f; // WidgetAlpha
    *reinterpret_cast<float*>(wAddr + 0x70)       = 1.0f; // WidgetTint
    *reinterpret_cast<float*>(wAddr + 0x74)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0x78)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0xA0)       = 1.0f; // WidgetScale
    *reinterpret_cast<float*>(wAddr + 0xA4)       = 1.0f;
    *reinterpret_cast<float*>(wAddr + 0xA8)       = 1.0f;

    const auto bAddr = reinterpret_cast<uintptr_t>(rootBp);
    *reinterpret_cast<uintptr_t*>(bAddr + 0x00)   = bpVft;
    PinDataContainerRefCount(rootBp);
    *reinterpret_cast<const char**>(bAddr + 0x10) = kPhotoModeBlueprintName;
    *reinterpret_cast<void**>(bAddr + 0x18)       = GetEmptyFbArray(); // PropertyConnections
    *reinterpret_cast<void**>(bAddr + 0x20)       = GetEmptyFbArray(); // LinkConnections
    *reinterpret_cast<void**>(bAddr + 0x28)       = nullptr;           // Interface
    *reinterpret_cast<void**>(bAddr + 0x38)       = GetEmptyFbArray(); // EventConnections
    *reinterpret_cast<void**>(bAddr + 0x40)       = rootWidget;

    g_layout.rootWidgetData = rootWidget;
    g_layout.rootBlueprint  = rootBp;
    g_layout.built          = true;

    log::Info(
        "PhotoModeUI: built 1:1 vanilla Frostbite UIWidgetBlueprint (%zu/%zu slots, menuTex=%s, easyDriveTex=%s, 360icons=%s, pcIcons=%s).",
        g_slotCount,
        kMaxUiSlots,
        res.hasMenuTextures ? "yes" : "no",
        res.hasEasyDriveTextures ? "yes" : "no",
        res.has360ButtonIcons ? "yes" : "no",
        res.hasPcButtonIcons ? "yes" : "no");
    return rootBp;
}

// ============================================================================
// Live Per-Frame Entity Mutation Helpers (Works While Main::m_isPaused == true)
// ============================================================================

void SetSlotVisible(int slotIdx, bool visible) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
// reads entity+0x70 every frame, so we update BOTH m_data+0x88 (persistence) and entity+0x70 (live)!
void SetSlotRotationZ(int slotIdx, float deg) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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
// ClientRaceUIWidgetEntity::vt[27] (0x140999150 -> BuildElementTransform 0x140869D40) around RotationPivot={0.5, 0.5, 0}!
void SetSlotScale(int slotIdx, float sx, float sy) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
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

void SetLetterBoxMode(int slotIdx, CompositionGuide guide, bool visible) noexcept {
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= g_slotCount) {
        return;
    }
    UiElementSlot& s = g_slots[static_cast<size_t>(slotIdx)];
    if (!s.dataPtr || s.kind != ElementKind::LetterBox) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    if (!visible || (guide != CompositionGuide::Cinemascope239 && guide != CompositionGuide::Portrait45)) {
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 0.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
        SetSlotVisible(slotIdx, false);
        return;
    }
    if (guide == CompositionGuide::Cinemascope239) {
        SetSlotRect(slotIdx, 0.0f, 0.0f, 1920.0f, 804.0f);
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 1.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
    } else {
        SetSlotRect(slotIdx, 0.0f, 0.0f, 864.0f, 1080.0f);
        *reinterpret_cast<float*>(dAddr + 0xD0)   = 1.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 1;
    }
    SetSlotVisible(slotIdx, true);
}

void HideAllPhotoModeLayersExceptToastAndFlash() noexcept {
    // Layer 1: Guides & Scrims
    SetLetterBoxMode(g_layout.letterBox, CompositionGuide::Off, false);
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

    // Camera Shutter White Flash Overlay (fires strictly AFTER capture completes!)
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
        g_anim.lastAutoFocus             = vm.autoFocus;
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

    // Crisp vanilla tab switch & row switch: ZERO sliding, ZERO paginator/page-swap animation!
    // Every selection change restarts the exact shipped 500ms UIMenuButtonBackground unfold/recoil + 4 looping tracks at t = 0!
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
        g_anim.bgAnimClock  = std::fmod(g_anim.bgAnimClock + dt, 24.0f); // LCM(1s, 3s, 8s) = 24s seamless loop!
    }

    // Combined Visual Optical Compass: detect Focal Length (D-Pad Up/Down or drawer) & Aperture (D-Pad Left/Right or drawer) changes!
    if (g_anim.lastPrimeIndex >= 0 && primeIdx != g_anim.lastPrimeIndex) {
        g_anim.compassFocalFlashAlpha = 0.90f;
    }
    g_anim.lastPrimeIndex = primeIdx;

    if (g_anim.lastApertureIndex >= 0 && apIdx != g_anim.lastApertureIndex) {
        g_anim.compassApertureFlashAlpha = 0.90f;
    }
    g_anim.lastApertureIndex = apIdx;

    // Mirrorless optical focus-lock feedback:
    //   - Mode switch (AF <-> MF): immediate crisp contraction + frost glint
    //   - AF panning (distance changing): brighten micro focus tag & arm lock confirmation; fire crisp lock contraction when settled (~85ms)
    //   - Manual Focus adjusting: immediate live tactile response & bright distance readout
    const float focusDistDelta =
        (g_anim.lastFocusDist > 0.0f) ? std::fabs(vm.focusDistanceMeters - g_anim.lastFocusDist) : 0.0f;
    const bool focusModeChanged = (vm.autoFocus != g_anim.lastAutoFocus);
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
        if (!vm.autoFocus) {
            g_anim.focusLockPulse   = std::max(g_anim.focusLockPulse, 0.55f);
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
    g_anim.lastAutoFocus = vm.autoFocus;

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
    // Layer 1: Composition Guides + ALL Background Scrims (strictly BEHIND Layers 2/3/4!)
    // ------------------------------------------------------------------------
    const bool showLetterBox =
        (vm.guide == CompositionGuide::Cinemascope239 || vm.guide == CompositionGuide::Portrait45);
    SetLetterBoxMode(g_layout.letterBox, vm.guide, showLetterBox);

    const bool showGrid =
        (vm.guide == CompositionGuide::RuleOfThirds || vm.guide == CompositionGuide::GoldenRatio);
    if (showGrid) {
        const float ratioA = (vm.guide == CompositionGuide::GoldenRatio) ? 0.382f : (1.0f / 3.0f);
        const float ratioB = 1.0f - ratioA;
        SetSlotAnchor(g_layout.gridLines[0], ratioA, 0.0f);
        SetSlotAnchor(g_layout.gridLines[1], ratioB, 0.0f);
        SetSlotAnchor(g_layout.gridLines[2], 0.5f, ratioA);
        SetSlotAnchor(g_layout.gridLines[3], 0.5f, ratioB);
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
            SetSlotPositionOffset(g_layout.headerTabPips[t], 0.0f, headerSlideY);
            SetSlotColor(g_layout.headerTabPips[t], kColorWhite, 0.50f * pagerAlpha);
        }
    }
    if (showPager && useMenuTex) {
        // Exact MenuOverlayWidget OBJ[6]: INSTANT 0ms snap to activeTab * 30.0 (ZERO gliding!)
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

        // Pure white {1,1,1} @ 1.00 Top-Left Header Breadcrumb (never occluded by dark scrim!)
        SetSlotPositionOffset(g_layout.headerTitle, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerTitle, kColorWhite, 1.00f * hudEase);
        SetSlotText(g_layout.headerTitle, vm.showEffectsDrawer ? kTabBreadcrumbTitles[tabIdx] : "PHOTO MODE");

        if (showPager) {
            // Static pure white LB/RB at exact vanilla coordinates (ZERO bumper nudge/kick!)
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
                SetSlotText(g_layout.headerLbText, vm.usingController ? "LB" : "[");
                SetSlotText(g_layout.headerRbText, vm.usingController ? "RB" : "]");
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

        // Symmetrical Compass Flanks: Left = Focus ("AF 14.2m" / "MF 6.0m" / "AF INF"), Right = Exposure ("0.0 EV" / "+0.3 EV")
        const char* focusModeTag     = vm.autoFocus ? "AF" : "MF";
        const float focusDistClamped = std::max(0.1f, vm.focusDistanceMeters);
        char focusBuf[32]{};
        if (focusDistClamped >= 99.5f) {
            std::snprintf(focusBuf, sizeof(focusBuf), "%s INF", focusModeTag);
        } else {
            std::snprintf(focusBuf, sizeof(focusBuf), "%s %.1fm", focusModeTag, focusDistClamped);
        }
        const float focusAct    = g_anim.focusTagActivity;
        const RgbColor focusCol = LerpColor(kColorSoftWhite, kColorWhite, focusAct);
        const float focusA      = std::min(1.0f, 0.62f + focusAct * 0.36f) * hudEase;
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
        // Gently attenuates to 0.25x when Effects Drawer is open; 100% hidden when Hide UI or Capture is active!
        const float drawerAtten = 1.0f - drawerEase * 0.75f; // 1.00 closed -> 0.25 open
        const float afLock      = g_anim.focusLockPulse;
        const float afPullX     = afLock * 3.0f; // Gentle 3px inward contraction on 72x48px corner brackets
        const float afPullY     = afLock * 2.0f; // Proportional 3:2 vertical contraction

        const RgbColor retCol = LerpColor(kColorWhite, kColorIceFrost, afLock);
        const float cornerA   = std::min(1.0f, (0.40f + afLock * 0.38f) * drawerAtten) * hudEase;
        const float dotA      = std::min(1.0f, (0.55f + afLock * 0.35f) * drawerAtten) * hudEase;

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
        //   - Therefore horizonRotDeg = -vm.rollDegrees keeps both wings 100% parallel & collinear with the real world horizon!
        const bool isLevel          = (std::fabs(vm.rollDegrees) <= 0.5f);
        const float horizonRotDeg   = -vm.rollDegrees;
        constexpr float kDegToRad   = 3.14159265358979323846f / 180.0f;
        const float horizonRad      = horizonRotDeg * kDegToRad;
        constexpr float kWingRadius = 26.0f; // 20px wings at ±26px -> open ±16px gap around 2x2 dot, outer tips flush at ±36px!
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
    // Layer 3: Borderless Left Settings List (1:1 Shipped Vanilla Selection Unfold/Recoil!)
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
        //   - INSTANT 0ms snap to targetSelDy (ZERO vertical highlight sliding!)
        //   - Exact 500ms Catmull-Rom WidgetAlpha (0..200ms -> 0..1) + WidgetScale.y (0->1.0->0.95->1.0) via SetSlotScale!
        //   - Exact 3000ms AlphaBlend Flash + 1s R/B diagonal + 8s G vertical glitch restarted at t = 0!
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

            // Selected Row Label: INSTANT 0ms snap at exact targetSelDy, Offset=(24, -2), pure white @ 1.00 (0.30 disabled)!
            SetSlotPositionOffset(g_layout.drawerSelLabel, drawerSlideX, targetSelDy);
            SetSlotColor(g_layout.drawerSelLabel, kColorWhite, (selDisabled ? 0.30f : 1.00f) * drawerAlpha);
            SetSlotText(g_layout.drawerSelLabel, selRow.label);

            const bool selIsSlider  = (selRow.kind == UiRowKind::Slider || selRow.kind == UiRowKind::BipolarSlider);
            const bool selIsBipolar = (selRow.kind == UiRowKind::BipolarSlider);

            // Exact vanilla UIMenuSelectorButton & UIMenuSliderButton flanking 24x24 arrows (ry+20, exact 0.50 endpoint dim, ZERO kick!)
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

            // Selected-row-only exact vanilla 224x8 slider bar (ry+28, Alpha 0.25 track / 1.00 fill, NO thumb notch!)
            // + crisp value readout cleanly outside right arrow (X=936, zero overlap!)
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

        // Bind all 9 visible borderless rows crisply in-place (ZERO horizontal tab slide, ZERO cascade!)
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

            // Idle 32pt label (hidden on selected row -> drawerSelLabel snaps in at 0ms!)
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
            //   - Unselected Slider rows show crisp centered 32pt @ 0.50 value text ONLY (NO bar!)
            //   - Selected Slider rows hide slot.value (224x8 bar + arrows + right-side readout active!)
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
        float       pillW;
        const char* caption;
        float       captionW;
        bool        visible;
    };

    const bool drawerOpen = vm.showEffectsDrawer;
    const bool showPause  = !vm.isLiveOnlineSession;

    // Slot 0 = Left-aligned Exit (exact MenuOverlayWidget bottom-left anchor at X=192, Y=958)
    // Slots 1..7 = Right-aligned context-aware prompts (LS Focus appears ONLY in Manual Focus on controller)
    const PromptSpec prompts[PhotoModeUiLayout::kPromptCount] = {
        // 0: Left-aligned Exit
        {"ID_CONTROL_ID_BUTTON_SECONDARY",   28.0f, 28.0f, nullptr,        0.0f,  0.0f, "B",     "ESC",   44.0f, "Exit",           58.0f, true},
        // 1..7: Right-aligned group ending cleanly at X=1728 (8px icon gap, 24px inter-prompt gap)
        // Verified directly from BC3/DXT5 360ButtonIconTextureMappingAsset: MODIFIER = X (Effects), TERTIARY = Y (Hide UI)!
        {"ID_CONTROL_ID_BUTTON_D_ALL",       28.0f, 28.0f, nullptr,        0.0f,  0.0f, "D-PAD", "WHEEL", 62.0f, vm.usingController ? "Zoom / f-Stop" : "Prime Lens", vm.usingController ? 132.0f : 112.0f, !drawerOpen},
        {"ID_CONTROL_ID_BUTTON_MODIFIER",    28.0f, 28.0f, "btn_PC_Tab",    48.0f, 26.0f, "X",     "TAB",   48.0f, drawerOpen ? "Close Effects" : "Effects", drawerOpen ? 132.0f : 76.0f, true},
        {"ID_CONTROL_ID_BUTTON_LEFT_CLICK",  30.0f, 30.0f, nullptr,        0.0f,  0.0f, "LS",    "",      30.0f, "Focus",          64.0f, vm.usingController && !vm.autoFocus},
        {"ID_CONTROL_ID_BUTTON_RIGHT_CLICK", 30.0f, 30.0f, nullptr,        0.0f,  0.0f, "RS",    "C",     30.0f, "Orbit / Free",  120.0f, true},
        {"ID_CONTROL_ID_BUTTON_START",       32.0f, 24.0f, nullptr,        0.0f,  0.0f, "START", "P",     vm.usingController ? 62.0f : 30.0f, "Pause", 68.0f, showPause},
        {"ID_CONTROL_ID_BUTTON_TERTIARY",    28.0f, 28.0f, nullptr,        0.0f,  0.0f, "Y",     "V",     30.0f, "Hide UI",        78.0f, true},
        {"ID_CONTROL_ID_BUTTON_PRIMARY",     28.0f, 28.0f, "btn_PC_Space",  62.0f, 26.0f, "A",     "SPACE", 62.0f, "Snapshot",       96.0f, true},
    };

    constexpr float kFooterCenterFromBottom = -122.0f; // Exact vanilla MenuOverlayWidget Y=958 centerline!
    constexpr float kPromptIconGap          = 8.0f;    // Exact RightAlignMenuButtonPrompt OBJ[6] 8.0px gap!
    constexpr float kPromptInterGap         = 24.0f;   // Exact MenuOverlayWidget OBJ[22] 24.0px inter-prompt spacing!

    auto applyPromptAt = [&](int idx, float startX) noexcept {
        const PromptSpec& pr = prompts[idx];
        const bool vis = showHudChrome && pr.visible;
        const bool useNative =
            vis && ((use360Icons && pr.icon360 != nullptr) || (usePcIcons && pr.iconPc != nullptr));
        const bool usePill = vis && !useNative;

        SetSlotVisible(g_layout.promptKeyIcon[idx], useNative);
        SetSlotVisible(g_layout.promptKeyBg[idx],   usePill);
        SetSlotVisible(g_layout.promptKeyText[idx], usePill);
        SetSlotVisible(g_layout.promptLabelText[idx], vis);
        if (!vis) {
            return;
        }

        float glyphW = pr.pillW;
        if (useNative) {
            const char* texId = use360Icons ? pr.icon360 : pr.iconPc;
            const float iw    = use360Icons ? pr.w360    : pr.wPc;
            const float ih    = use360Icons ? pr.h360    : pr.hPc;
            glyphW            = iw;
            SetSlotTextureId(g_layout.promptKeyIcon[idx], texId);
            SetSlotRect(g_layout.promptKeyIcon[idx], startX, kFooterCenterFromBottom + ih * 0.5f, iw, ih);
            SetSlotPositionOffset(g_layout.promptKeyIcon[idx], 0.0f, footerSlideY);
            SetSlotColor(g_layout.promptKeyIcon[idx], kColorWhite, 1.00f * hudEase);
        } else {
            const float pw = pr.pillW;
            const float ph = 24.0f;
            glyphW         = pw;
            SetSlotRect(g_layout.promptKeyBg[idx],   startX - 3.5f, kFooterCenterFromBottom + (ph + 7.0f) * 0.5f, pw + 7.0f, ph + 7.0f);
            SetSlotRect(g_layout.promptKeyText[idx], startX,        kFooterCenterFromBottom + ph * 0.5f,          pw,        ph);
            SetSlotPositionOffset(g_layout.promptKeyBg[idx],   0.0f, footerSlideY);
            SetSlotPositionOffset(g_layout.promptKeyText[idx], 0.0f, footerSlideY);
            SetSlotColor(g_layout.promptKeyBg[idx],   kColorWhite, 1.00f * hudEase);
            SetSlotColor(g_layout.promptKeyText[idx], kColorBlack, 1.00f * hudEase);
            SetSlotText(g_layout.promptKeyText[idx], vm.usingController ? pr.keyLabelPad : pr.keyLabelKb);
        }

        const float lblX = startX + glyphW + kPromptIconGap;
        SetSlotRect(g_layout.promptLabelText[idx], lblX, kFooterCenterFromBottom + 14.0f, pr.captionW + 12.0f, 28.0f);
        SetSlotPositionOffset(g_layout.promptLabelText[idx], 0.0f, footerSlideY);
        SetSlotColor(g_layout.promptLabelText[idx], kColorWhite, 0.75f * hudEase);
        SetSlotText(g_layout.promptLabelText[idx], pr.caption);
    };

    // Prompt 0: Bottom-Left Exit at exact X = 192
    applyPromptAt(0, kMarginX);

    // Prompts 1..6: Computed right-to-left from exact right margin X = 1728 with exact vanilla 24px spacing!
    float cursorRight = 1920.0f - kMarginX;
    for (int i = PhotoModeUiLayout::kPromptCount - 1; i >= 1; --i) {
        const PromptSpec& pr = prompts[i];
        if (!pr.visible) {
            applyPromptAt(i, 0.0f);
            continue;
        }
        const bool useNative = (use360Icons && pr.icon360 != nullptr) || (usePcIcons && pr.iconPc != nullptr);
        const float glyphW   = useNative ? (use360Icons ? pr.w360 : pr.wPc) : pr.pillW;
        const float itemW    = glyphW + kPromptIconGap + pr.captionW;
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
// Blueprint Injection into RacerHUD & CopHUD (100% Driving Residency)
// ============================================================================

void PatchDrivingHudBlueprint(uintptr_t bpAddr, bool isCopHud) {
    uintptr_t liveObjectsArr = 0;
    (void)SafeReadPtr(bpAddr + 0x40, liveObjectsArr);

    AcquireSRWLockExclusive(&g_blueprintLock);
    const auto it = g_patchedHudBlueprints->find(bpAddr);
    const bool alreadyPatched =
        (it != g_patchedHudBlueprints->end() && liveObjectsArr != 0 && it->second == liveObjectsArr);
    ReleaseSRWLockExclusive(&g_blueprintLock);

    void* const* origObjects = nullptr;
    const size_t objCount = ReadFbArraySpan<void*>(bpAddr + 0x40, origObjects);
    if (objCount == 0 || !origObjects) {
        return;
    }

    uintptr_t screenRenderVft = fb_patch::FindVtableForClass("UIScreenRenderEntityData");
    if (screenRenderVft == 0) screenRenderVft = kVtableUIScreenRenderEntityData;

    const void* hudScreenData = nullptr;
    uintptr_t hudWidgetBp     = 0;
    bool alreadyHasPhotoScreen = false;
    for (size_t i = 0; i < objCount; ++i) {
        if (!origObjects[i]) {
            continue;
        }
        const auto objAddr = reinterpret_cast<uintptr_t>(origObjects[i]);
        uintptr_t vft      = 0;
        uintptr_t childBp  = 0;
        const char* childName = nullptr;
        if (SafeReadPtr(objAddr, vft) && vft == screenRenderVft &&
            SafeReadPtr(objAddr + 0x18, childBp) && IsPlausibleAddr(childBp) &&
            SafeReadCStr(childBp + 0x10, childName) && childName) {
            if (std::strcmp(childName, kPhotoModeBlueprintName) == 0) {
                alreadyHasPhotoScreen = true;
                if (isCopHud) {
                    g_photoModeScreenDataCop.store(origObjects[i], std::memory_order_release);
                } else {
                    g_photoModeScreenDataRacer.store(origObjects[i], std::memory_order_release);
                }
            } else if (MatchSuffixIgnoreCase(childName, "RacerHudRootWidget") ||
                       MatchSuffixIgnoreCase(childName, "CopHudRootWidget")) {
                hudScreenData = origObjects[i];
                hudWidgetBp   = childBp;
            }
        }
    }
    if (!hudScreenData || hudWidgetBp == 0) {
        return;
    }

    // Harvest resident fonts & TextureMappings from RacerHudRootWidget / CopHudRootWidget
    // (always refresh even when alreadyPatched so cross-faction Racer <-> Cop switches never hold stale pointers)
    HarvestVtables vfts{};
    vfts.widgetRef  = fb_patch::FindVtableForClass("UIElementWidgetReferenceEntityData");
    vfts.textField  = fb_patch::FindVtableForClass("RaceUIElementTextFieldEntityData");
    vfts.squashText = fb_patch::FindVtableForClass("RaceUIElementSquashableTextFieldEntityData");
    vfts.scrollText = fb_patch::FindVtableForClass("RaceUIElementScrollableTextFieldEntityData");
    vfts.dynText    = fb_patch::FindVtableForClass("RaceUIElementDynamicTextFieldEntityData");
    vfts.truncText  = fb_patch::FindVtableForClass("RaceUIElementTruncatableTextFieldEntityData");
    if (vfts.widgetRef  == 0) vfts.widgetRef  = kVtableWidgetRefEntityData;
    if (vfts.textField  == 0) vfts.textField  = kVtableRaceUITextFieldData;
    if (vfts.squashText == 0) vfts.squashText = kVtableRaceUISquashTextData;
    if (vfts.scrollText == 0) vfts.scrollText = kVtableRaceUIScrollTextData;
    if (vfts.dynText    == 0) vfts.dynText    = kVtableRaceUIDynTextData;
    if (vfts.truncText  == 0) vfts.truncText  = kVtableRaceUITruncTextData;

    HarvestedHudResources res{};
    // Feed permanently resident UI/StaticBundle FrontEndTitle (45pt) & FrontEndSubtitle (32pt) if harvested
    AcquireSRWLockShared(&g_blueprintLock);
    void* staticTitleFont    = g_cachedFrontEndTitleFont;
    void* staticSubtitleFont = g_cachedFrontEndSubtitleFont;
    ReleaseSRWLockShared(&g_blueprintLock);
    auto isCachedFontLive = [](void* fontPtr, const char* expectedSubstr) noexcept -> bool {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(fontPtr);
        if (!IsPlausibleAddr(addr)) {
            return false;
        }
        uintptr_t vtbl = 0;
        const char* fontName = nullptr;
        return SafeReadPtr(addr, vtbl) && IsPlausibleAddr(vtbl) &&
               SafeReadCStr(addr + 0x10, fontName) && fontName &&
               ContainsIgnoreCase(fontName, expectedSubstr);
    };

    if (staticTitleFont) {
        if (isCachedFontLive(staticTitleFont, "FrontEndTitle")) {
            ConsiderHarvestedFont(staticTitleFont, "FrontEndTitle", res);
        } else {
            AcquireSRWLockExclusive(&g_blueprintLock);
            if (g_cachedFrontEndTitleFont == staticTitleFont) {
                g_cachedFrontEndTitleFont = nullptr;
            }
            ReleaseSRWLockExclusive(&g_blueprintLock);
        }
    }
    if (staticSubtitleFont) {
        if (isCachedFontLive(staticSubtitleFont, "FrontEndSubtitle")) {
            ConsiderHarvestedFont(staticSubtitleFont, "FrontEndSubtitle", res);
        } else {
            AcquireSRWLockExclusive(&g_blueprintLock);
            if (g_cachedFrontEndSubtitleFont == staticSubtitleFont) {
                g_cachedFrontEndSubtitleFont = nullptr;
            }
            ReleaseSRWLockExclusive(&g_blueprintLock);
        }
    }

    std::unordered_set<uintptr_t> visited;
    std::unordered_set<uintptr_t> seenMappings;
    HarvestHudResourcesRecursive(hudWidgetBp, vfts, 0, visited, seenMappings, res);
    FinalizeHarvestedResources(res);

    AcquireSRWLockExclusive(&g_blueprintLock);
    void* photoModeBp = BuildOrUpdatePhotoModeRootBlueprint(res);
    ReleaseSRWLockExclusive(&g_blueprintLock);
    if (!photoModeBp) {
        return;
    }

    if (alreadyPatched || alreadyHasPhotoScreen) {
        g_currentHudIsCop.store(isCopHud, std::memory_order_release);
        AcquireSRWLockExclusive(&g_blueprintLock);
        (*g_patchedHudBlueprints)[bpAddr] = liveObjectsArr;
        ReleaseSRWLockExclusive(&g_blueprintLock);
        return;
    }

    // Clone sibling UIScreenRenderEntityData (size 0x100) AND clone UICppScreenData (size 0x28)
    // with LayoutWithSafeZone = false (+0x27 = 0, matching UI/Menu/InGameMenuScreenData!)
    void* photoScreenData = CloneDataContainer(hudScreenData, 0x100);
    if (!photoScreenData) {
        return;
    }
    const auto psAddr = reinterpret_cast<uintptr_t>(photoScreenData);
    uintptr_t origCppScreenData = 0;
    if (SafeReadPtr(psAddr + 0x90, origCppScreenData) && IsPlausibleAddr(origCppScreenData)) {
        if (void* clonedCppScreen = CloneDataContainer(reinterpret_cast<const void*>(origCppScreenData), 0x28)) {
            *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(clonedCppScreen) + 0x27) = 0; // LayoutWithSafeZone = false
            *reinterpret_cast<void**>(psAddr + 0x90) = clonedCppScreen;
        }
    }
    *reinterpret_cast<void**>(psAddr + 0x18)    = photoModeBp;     // Blueprint
    *reinterpret_cast<uint8_t*>(psAddr + 0x74)  = 0;               // Excluded = false
    *reinterpret_cast<int32_t*>(psAddr + 0x9C)  = kProjDefault;    // ProjectionMode = Default (2D)
    *reinterpret_cast<int32_t*>(psAddr + 0xA0)  = kPassAboveFlash; // RenderPass = AboveFlash
    *reinterpret_cast<int32_t*>(psAddr + 0xA8)  = 0;               // RenderToRootView = 0

    // Valid empty fb::Array sentinel for all dynamic property/event lists (NEVER nullptr!)
    void* const emptyArr = GetEmptyFbArray();
    *reinterpret_cast<void**>(psAddr + 0xB0) = emptyArr; // InputEvents
    *reinterpret_cast<void**>(psAddr + 0xB8) = emptyArr; // OutputEvents
    *reinterpret_cast<void**>(psAddr + 0xC0) = emptyArr; // InputFloatProperties
    *reinterpret_cast<void**>(psAddr + 0xC8) = emptyArr; // InputIntProperties
    *reinterpret_cast<void**>(psAddr + 0xD0) = emptyArr; // InputBoolProperties
    *reinterpret_cast<void**>(psAddr + 0xD8) = emptyArr; // InputStringProperties
    *reinterpret_cast<void**>(psAddr + 0xE0) = emptyArr; // InputTransformProperties
    *reinterpret_cast<void**>(psAddr + 0xE8) = emptyArr; // InputVec3Properties
    *reinterpret_cast<void**>(psAddr + 0xF0) = emptyArr; // InputVec4Properties

    // Append photoScreenData to PrefabBlueprint::Objects (+0x40)
    std::vector<void*> newObjects(origObjects, origObjects + objCount);
    newObjects.push_back(photoScreenData);
    if (void** newObjArr = AllocFbArray(newObjects.data(), newObjects.size())) {
        WriteFieldSafe<void**>(bpAddr + 0x40, newObjArr);
    }

    // Duplicate lifecycle EventConnections targeting hudScreenData (Enable / Disable / Release)
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, origEvents);
    if (eventCount > 0 && origEvents) {
        std::vector<EventConnection> newEvents;
        newEvents.reserve(eventCount + 6);
        for (size_t i = 0; i < eventCount; ++i) {
            newEvents.push_back(origEvents[i]);
            if (origEvents[i].target == hudScreenData) {
                EventConnection dup = origEvents[i];
                dup.target          = static_cast<fb::DataContainer*>(photoScreenData);
                newEvents.push_back(dup);
            }
        }
        if (newEvents.size() > eventCount) {
            if (EventConnection* newEvArr = AllocFbArray(newEvents.data(), newEvents.size())) {
                WriteFieldSafe<EventConnection*>(bpAddr + 0x38, newEvArr);
            }
        }
    }

    if (isCopHud) {
        g_photoModeScreenDataCop.store(photoScreenData, std::memory_order_release);
    } else {
        g_photoModeScreenDataRacer.store(photoScreenData, std::memory_order_release);
    }
    g_currentHudIsCop.store(isCopHud, std::memory_order_release);

    uintptr_t postObjectsArr = 0;
    if (SafeReadPtr(bpAddr + 0x40, postObjectsArr) && postObjectsArr != 0) {
        AcquireSRWLockExclusive(&g_blueprintLock);
        (*g_patchedHudBlueprints)[bpAddr] = postObjectsArr;
        ReleaseSRWLockExclusive(&g_blueprintLock);
    }

    log::Info(
        "PhotoModeUI: injected native PhotoModeRootWidget sibling screen into %s (mappings=%zu, menuTex=%s, 360=%s, pc=%s).",
        isCopHud ? "UI/Hud/Cop/CopHUD" : "UI/Hud/Racer/RacerHUD",
        res.textureMappings.size(),
        res.hasMenuTextures ? "yes" : "no",
        res.has360ButtonIcons ? "yes" : "no",
        res.hasPcButtonIcons ? "yes" : "no");
}

void TryHarvestStaticBundleFonts(uintptr_t bpAddr) noexcept {
    if (!IsPlausibleAddr(bpAddr)) {
        return;
    }
    uintptr_t bpVft = 0;
    if (!SafeReadPtr(bpAddr, bpVft)) {
        return;
    }
    uintptr_t expectedBpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
    if (expectedBpVft == 0) expectedBpVft = kVtableUIWidgetBlueprint;
    if (bpVft != expectedBpVft) {
        return;
    }

    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }

    HarvestVtables vfts{};
    vfts.textField  = fb_patch::FindVtableForClass("RaceUIElementTextFieldEntityData");
    vfts.squashText = fb_patch::FindVtableForClass("RaceUIElementSquashableTextFieldEntityData");
    vfts.scrollText = fb_patch::FindVtableForClass("RaceUIElementScrollableTextFieldEntityData");
    vfts.dynText    = fb_patch::FindVtableForClass("RaceUIElementDynamicTextFieldEntityData");
    vfts.truncText  = fb_patch::FindVtableForClass("RaceUIElementTruncatableTextFieldEntityData");
    if (vfts.textField  == 0) vfts.textField  = kVtableRaceUITextFieldData;
    if (vfts.squashText == 0) vfts.squashText = kVtableRaceUISquashTextData;
    if (vfts.scrollText == 0) vfts.scrollText = kVtableRaceUIScrollTextData;
    if (vfts.dynText    == 0) vfts.dynText    = kVtableRaceUIDynTextData;
    if (vfts.truncText  == 0) vfts.truncText  = kVtableRaceUITruncTextData;

    void* foundTitle    = nullptr;
    void* foundSubtitle = nullptr;
    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        void* const* elems = nullptr;
        const size_t elemCount = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(layers[li]) + 0x20, elems);
        for (size_t ei = 0; ei < elemCount; ++ei) {
            if (!elems[ei]) {
                continue;
            }
            const auto elemAddr = reinterpret_cast<uintptr_t>(elems[ei]);
            uintptr_t elemVft = 0;
            if (!SafeReadPtr(elemAddr, elemVft) || !vfts.IsTextFieldBase(elemVft)) {
                continue;
            }
            uintptr_t fontPtr = 0;
            const char* fontName = nullptr;
            if (SafeReadPtr(elemAddr + 0x100, fontPtr) && IsPlausibleAddr(fontPtr) &&
                SafeReadCStr(fontPtr + 0x10, fontName) && fontName) {
                if (!foundTitle && ContainsIgnoreCase(fontName, "FrontEndTitle")) {
                    foundTitle = reinterpret_cast<void*>(fontPtr);
                } else if (!foundSubtitle && ContainsIgnoreCase(fontName, "FrontEndSubtitle")) {
                    foundSubtitle = reinterpret_cast<void*>(fontPtr);
                }
            }
        }
    }

    if (foundTitle || foundSubtitle) {
        AcquireSRWLockExclusive(&g_blueprintLock);
        if (foundTitle && !g_cachedFrontEndTitleFont) {
            g_cachedFrontEndTitleFont = foundTitle;
        }
        if (foundSubtitle && !g_cachedFrontEndSubtitleFont) {
            g_cachedFrontEndSubtitleFont = foundSubtitle;
        }
        ReleaseSRWLockExclusive(&g_blueprintLock);
    }
}

void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (g_shuttingDown.load(std::memory_order_acquire) || !dataBusPtr || !rawAssetName) {
        return;
    }
    const bool isRacerHud = MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Racer/RacerHUD");
    const bool isCopHud   = !isRacerHud && MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Cop/CopHUD");
    if (isRacerHud || isCopHud) {
        PatchDrivingHudBlueprint(reinterpret_cast<uintptr_t>(dataBusPtr), isCopHud);
        return;
    }

    // Opportunistically cache permanently resident UI/StaticBundle FrontEndTitle (45pt) & FrontEndSubtitle (32pt)
    if (ContainsIgnoreCase(rawAssetName, "CriticalPopup") ||
        ContainsIgnoreCase(rawAssetName, "MenuOverlay") ||
        ContainsIgnoreCase(rawAssetName, "UIMenuSelector") ||
        ContainsIgnoreCase(rawAssetName, "UIMenuSlider")) {
        AcquireSRWLockShared(&g_blueprintLock);
        const bool needFonts = (!g_cachedFrontEndTitleFont || !g_cachedFrontEndSubtitleFont);
        ReleaseSRWLockShared(&g_blueprintLock);
        if (needFonts) {
            TryHarvestStaticBundleFonts(reinterpret_cast<uintptr_t>(dataBusPtr));
        }
    }
}

// ============================================================================
// Selective HUD & 3D AR Suppression + Live Entity Tracking Hooks
// ============================================================================

bool IsPhotoModeScreenEntitySeh(const void* screenRenderEnt) noexcept {
    if (!screenRenderEnt) {
        return false;
    }
    if (screenRenderEnt == g_photoModeScreenEntity.load(std::memory_order_acquire)) {
        return true;
    }
    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(screenRenderEnt) + 0x28, dataPtr) || !IsPlausibleAddr(dataPtr)) {
        return false;
    }
    const void* rawData = reinterpret_cast<const void*>(dataPtr);
    if (rawData == g_photoModeScreenDataRacer.load(std::memory_order_acquire) ||
        rawData == g_photoModeScreenDataCop.load(std::memory_order_acquire)) {
        return true;
    }
    uintptr_t bpPtr    = 0;
    const char* bpName = nullptr;
    if (SafeReadPtr(dataPtr + 0x18, bpPtr) && IsPlausibleAddr(bpPtr) &&
        SafeReadCStr(bpPtr + 0x10, bpName) && bpName) {
        return std::strcmp(bpName, kPhotoModeBlueprintName) == 0;
    }
    return false;
}

void __fastcall Hooked_ScreenRenderEntityRender(void* self) {
    ScopedHookCall activeCall;

    if (g_shuttingDown.load(std::memory_order_acquire) || !self) {
        g_screenRenderHook->call<void>(self);
        return;
    }

    // ALWAYS allow deferred teardowns ([self + 0x4A] != 0) to run cleanly!
    uint8_t pendingDestroy = 0;
    (void)SafeReadU8(reinterpret_cast<uintptr_t>(self) + 0x4A, pendingDestroy);

    const bool isPhotoScreen = IsPhotoModeScreenEntitySeh(self);
    if (pendingDestroy != 0) {
        if (isPhotoScreen) {
            if (g_photoModeScreenEntity.load(std::memory_order_acquire) == self) {
                g_photoModeScreenEntity.store(nullptr, std::memory_order_release);
                ClearAllLiveEntities();
            }
        }
        g_screenRenderHook->call<void>(self);
        return;
    }

    if (isPhotoScreen) {
        uintptr_t mScreen = 0;
        if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x40, mScreen) || !IsPlausibleAddr(mScreen)) {
            g_screenRenderHook->call<void>(self);
            return;
        }

        g_photoModeScreenEntity.store(self, std::memory_order_release);

        uintptr_t selfData = 0;
        if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleAddr(selfData)) {
            const void* rawData = reinterpret_cast<const void*>(selfData);
            if (rawData == g_photoModeScreenDataCop.load(std::memory_order_acquire)) {
                g_currentHudIsCop.store(true, std::memory_order_release);
            } else if (rawData == g_photoModeScreenDataRacer.load(std::memory_order_acquire)) {
                g_currentHudIsCop.store(false, std::memory_order_release);
            }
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

        const float dt = ComputeFrameDeltaSeconds(nowQpc);

        if (snap.hideAllForCapture) {
            g_anim.wasHideAllForCapture = true;
            return; // Completely hidden during Shutter Capture
        }

        const bool hasFlash =
            g_anim.shutterFlashAlpha > 0.005f || g_pendingShutterFlash.load(std::memory_order_acquire);
        if (!snap.active && !hasToast && !hasFlash) {
            g_anim.wasActive = false;
            return; // Idle zero-cost skip during normal driving
        }

        // Allow smooth Hide-UI fade-out to complete before skipping screen draw
        const bool hudFullyFadedOut = snap.hideUi && g_anim.hudProgress <= 0.001f;
        if (snap.active && hudFullyFadedOut && snap.guide == CompositionGuide::Off && !hasToast && !hasFlash) {
            AdvanceUiAnimations(snap, dt);
            return;
        }

        ApplyLiveVisualsToEntities(snap, dt, hasToast, toastBuf, toastAlpha, toastFlashAlpha, toastSlideProgress);
        g_screenRenderHook->call<void>(self);
        return;
    }

    // Non-PhotoMode screen (RacerHud, CopHud, EasyDrive, Driving Pause Menu, UI/AugmentedReality/*):
    if (g_uiActive.load(std::memory_order_acquire)) {
        return; // Clean selective suppression without mutating gameplay HUD state!
    }

    g_screenRenderHook->call<void>(self);
}

void __fastcall Hooked_ScreenRenderDestroyScreen(void* self) {
    ScopedHookCall activeCall;

    if (!g_shuttingDown.load(std::memory_order_acquire) && self && IsPhotoModeScreenEntitySeh(self)) {
        uint8_t inRender = 0;
        (void)SafeReadU8(reinterpret_cast<uintptr_t>(self) + 0x49, inRender);
        if (inRender == 0) {
            if (g_photoModeScreenEntity.load(std::memory_order_acquire) == self) {
                g_photoModeScreenEntity.store(nullptr, std::memory_order_release);
            }
            ClearAllLiveEntities();
        }
    }

    g_screenDestroyHook->call<void>(self);
}

void __fastcall Hooked_WaypointRenderEntityRender(void* self) {
    ScopedHookCall activeCall;

    if (!g_shuttingDown.load(std::memory_order_acquire) &&
        g_uiActive.load(std::memory_order_acquire)) {
        return; // Suppress all 3D AR race checkpoints / waypoints / route arrows during Photo Mode
    }
    g_waypointRenderHook->call<void>(self);
}

void __fastcall Hooked_UIElementEntityInit(void* self) {
    ScopedHookCall activeCall;

    g_uiElementInitHook->call<void>(self);

    if (g_shuttingDown.load(std::memory_order_acquire) || !self || g_arenaBegin == 0) {
        return;
    }

    // Ultra-fast O(1) range check: 99.99% of vanilla UI elements exit in 2 instructions with zero locks!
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
    if (slotIdx < g_slotCount && g_slots[slotIdx].dataPtr == reinterpret_cast<void*>(dataPtr)) {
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
    if (!mem::IsMemoryReadable(targetAddr, sizeof(expectedProlog))) {
        log::Warn("PhotoModeUI: %s (0x%llX) not readable; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    DWORD64 imageBase = 0;
    RUNTIME_FUNCTION* rtFn = RtlLookupFunctionEntry(static_cast<DWORD64>(targetAddr), &imageBase, nullptr);
    if (!rtFn) {
        log::Warn("PhotoModeUI: %s (0x%llX) missing .pdata entry; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    const uintptr_t beginAddr = static_cast<uintptr_t>(imageBase) + static_cast<uintptr_t>(rtFn->BeginAddress);
    if (beginAddr != targetAddr) {
        log::Warn(
            "PhotoModeUI: %s (0x%llX) .pdata BeginAddress mismatch (0x%llX); skipping.",
            label,
            static_cast<unsigned long long>(targetAddr),
            static_cast<unsigned long long>(beginAddr));
        return false;
    }

    if (std::memcmp(reinterpret_cast<const void*>(targetAddr), expectedProlog, sizeof(expectedProlog)) != 0) {
        log::Warn("PhotoModeUI: %s (0x%llX) prologue mismatch; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    auto res = SafetyHookInline::create(reinterpret_cast<void*>(targetAddr), reinterpret_cast<void*>(detour));
    if (!res) {
        log::Warn("PhotoModeUI: failed to hook %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    outHook = std::move(*res);
    return true;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

void InstallPhotoModeUI() {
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

    fb_patch::RegisterPreInstantiateCallback(&OnPreInstantiateBlueprint);
    fb_patch::InstallBlueprintPatcher();

    // Verify native Frostbite EventBroadcasterManager::broadcast (0x140897FE0) once for resident UI menu audio
    bool audioVerified = false;
    if (mem::IsMemoryReadable(kAddrEventBroadcasterBroadcast, sizeof(kPrologEventBroadcasterBroadcast))) {
        DWORD64 audioImgBase = 0;
        if (RUNTIME_FUNCTION* rtFn = RtlLookupFunctionEntry(
                static_cast<DWORD64>(kAddrEventBroadcasterBroadcast), &audioImgBase, nullptr)) {
            const uintptr_t beginAddr = static_cast<uintptr_t>(audioImgBase) + static_cast<uintptr_t>(rtFn->BeginAddress);
            if (beginAddr == kAddrEventBroadcasterBroadcast &&
                std::memcmp(
                    reinterpret_cast<const void*>(kAddrEventBroadcasterBroadcast),
                    kPrologEventBroadcasterBroadcast,
                    sizeof(kPrologEventBroadcasterBroadcast)) == 0) {
                audioVerified = true;
            }
        }
    }
    g_uiAudioReady.store(audioVerified, std::memory_order_release);

    log::Info(
        "PhotoModeUI active (%zu/4 inline Frostbite UI hooks + RacerHUD/CopHUD native screen injector, nativeUiAudio=%s).",
        hooked,
        audioVerified ? "verified" : "unavailable");
}

void ShutdownPhotoModeUI() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_uiActive.store(false, std::memory_order_release);
    g_uiAudioReady.store(false, std::memory_order_release);
    g_mainAudioThreadId.store(0, std::memory_order_release);
    ru::ui::SetLaunchPhotoModeFromMenuCallback(nullptr);

    g_screenRenderHook->reset();
    g_screenDestroyHook->reset();
    g_waypointRenderHook->reset();
    g_uiElementInitHook->reset();

    // Drain any in-flight hook calls cleanly (bounded wait)
    for (int i = 0; i < 200 && g_activeHookCalls.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(1);
    }

    g_photoModeScreenEntity.store(nullptr, std::memory_order_release);
    ClearAllLiveEntities();

    AcquireSRWLockExclusive(&g_stateLock);
    g_audioPrev = UiAudioPrevState{};
    ReleaseSRWLockExclusive(&g_stateLock);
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
                    } else if (selIdx >= 0 && std::strcmp(g_audioPrev.selectedVal, vm.rows[selIdx].valueText) != 0) {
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
                    // Menu-off D-Pad Up/Down (Focal Length) or Left/Right (Aperture) optical click!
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
        vm.active && !vm.hideAllForCapture && sfxToPlay == 0U) {
        sfxToPlay = kUiSfxToggle;
    }

    g_uiActive.store(vm.active, std::memory_order_release);

    // EventBroadcasterManager::unregister (0x140898D30) is lock-free and frees mgr when the last receiver
    // unregisters on level unload / shutdown. Only broadcast on the verified main client thread while our
    // Photo Mode screen is live and allowAudio == true (never under Loader Lock or level/session teardown!).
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

    if (ContainsIgnoreCase(text, "SNAPSHOT SAVED")) {
        g_pendingShutterFlash.store(true, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&g_stateLock);
    std::snprintf(g_toastText, sizeof(g_toastText), "%s", text);
    g_toastStartQpc  = nowQpc;
    g_toastExpireQpc = expire;
    ReleaseSRWLockExclusive(&g_stateLock);
}

void TriggerPhotoModeShutterFlash() noexcept {
    g_pendingShutterFlash.store(true, std::memory_order_release);
}

void TriggerPhotoModeFocusLockFeedback() noexcept {
    g_pendingFocusLockPulse.store(true, std::memory_order_release);
    g_pendingFocusLockAudio.store(true, std::memory_order_release);
}

void SetLaunchFromMenuCallback(void (*callback)()) noexcept {
    ru::ui::SetLaunchPhotoModeFromMenuCallback(callback);
}

bool IsPhotoModeUiActive() noexcept {
    return g_uiActive.load(std::memory_order_acquire);
}

bool IsCurrentHudCopFaction() noexcept {
    return g_currentHudIsCop.load(std::memory_order_acquire);
}

} // namespace ru::photomode
