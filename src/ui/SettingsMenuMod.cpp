// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuMod.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "display/DisplayAndInputFix.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"
#include "gameplay/IntroSkipFix.h"
#include "input/ImpulseTriggerFix.h"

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
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ru::ui {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Virtual Addresses, Vtables & Prologues
// ============================================================================

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// Localization & Persistence
constexpr uintptr_t kAddrGetStringById              = 0x140661C90ULL; // .pdata 0x140661C90..0x140661D1E
constexpr uintptr_t kAddrLocMgrGetStringVt17        = 0x140666E50ULL; // .pdata 0x140666E50..0x140666ED4
constexpr uintptr_t kAddrProfileOptionsSaveSettings = 0x1402A7730ULL; // .pdata 0x1402A7730..0x1402A77D7
constexpr uintptr_t kAddrProfileOptionsMgrGlobal    = 0x141D043A8ULL; // ProfileOptionsManager*

// Direct Frostbite helpers
constexpr uintptr_t kAddrNotifyPropertyChanged      = 0x140150CB0ULL; // void(void* propWriter, uint8_t flag)
constexpr uintptr_t kAddrEntityFireEvent            = 0x140240550ULL; // void(void* ent, void* bus, const void* data, uint32_t evId)
constexpr uintptr_t kAddrCategoryGetBool            = 0x1402A13E0ULL; // bool(void* cat, const char* uniqueId)
constexpr uintptr_t kAddrCategoryFindOptionData     = 0x1402A1420ULL; // void*(void* cat, const char* uniqueId)
constexpr uintptr_t kAddrCategoryGetEnumIndex       = 0x1402A16B0ULL; // int32_t(void* cat, const char* uniqueId)
constexpr uintptr_t kAddrCategorySetBool            = 0x1402A7CB0ULL; // void(void* cat, const char* uniqueId, uint8_t val)
constexpr uintptr_t kAddrCategorySetFloat           = 0x1402A7DB0ULL; // void(void* cat, const char* uniqueId, float val)
constexpr uintptr_t kAddrCategorySetEnumIndex       = 0x1402A7F20ULL; // void(void* cat, const char* uniqueId, int32_t idx)
constexpr uintptr_t kAddrResolutionGetModes         = 0x14098A4F0ULL; // void(void** outModes, uint32_t* outCount)
constexpr uintptr_t kAddrSelectorRefreshArrows      = 0x1409F2110ULL; // void(void* selectorWidget)
constexpr uintptr_t kAddrSelectorSyncValueText      = 0x1409F39D0ULL; // void(void* selectorWidget)

// EAAudioCore Master Bus & Speaker/HRTF Globals
constexpr uintptr_t kAddrUpdateMasterPatchParams    = 0x14075C560ULL; // .pdata 0x14075C560..0x14075C5A6
constexpr uintptr_t kAddrSpeakerCountToDacMode      = 0x141A464B8ULL; // uint32_t[9]: SpeakerCount -> Dac mode
constexpr uintptr_t kAddrSoundMasterPatchReady      = 0x141D85E89ULL; // uint8_t
constexpr uintptr_t kAddrSupportedDacModes          = 0x141DF2330ULL; // uint32_t[6]
constexpr uintptr_t kAddrSupportedDacModeCount      = 0x141DF2348ULL; // uint8_t
constexpr uintptr_t kAddrSoundSystemGlobal          = 0x141DF2BA8ULL; // SoundSystem*
constexpr uintptr_t kAddrAudioSettingsGlobal        = 0x141DF2BD0ULL; // fb::AudioSettings* (+0x6C = DacAmplitude)
constexpr uint32_t  kParam_MasterPatchSpeakerCount  = 0xDD343F5DU;    // MasterPatch "SpeakerCount"

// Hooked UI Entity Methods (.pdata exact BeginAddress + 16B prologue verified)
constexpr uintptr_t kAddrSelectorListGetValue       = 0x1409EAAC0ULL; // vt[23] .pdata 0x1409EAAC0..0x1409EAADF
constexpr uintptr_t kAddrSelectorListCanPrev        = 0x1409E83A0ULL; // vt[24] .pdata 0x1409E83A0..0x1409E83BF
constexpr uintptr_t kAddrSelectorListCanNext        = 0x1409E8310ULL; // vt[25] .pdata 0x1409E8310..0x1409E832F
constexpr uintptr_t kAddrSelectorListSelPrev        = 0x1409F0490ULL; // vt[26] .pdata 0x1409F0490..0x1409F04CC
constexpr uintptr_t kAddrSelectorListSelNext        = 0x1409F03D0ULL; // vt[27] .pdata 0x1409F03D0..0x1409F040C
constexpr uintptr_t kAddrSelectorIfaceOnPropChanged = 0x1409EE750ULL; // vt[9]  .pdata 0x1409EE750..0x1409EE809
constexpr uintptr_t kAddrSelectorWidgetOnInit       = 0x1409F27E0ULL; // vt[38] .pdata 0x1409F27E0..0x1409F2A5F
constexpr uintptr_t kAddrSliderWidgetOnInput        = 0x1409EB380ULL; // vt[36] .pdata 0x1409EB380..0x1409EB3C5
constexpr uintptr_t kAddrSliderWidgetOnInit         = 0x1409F2A60ULL; // vt[38] .pdata 0x1409F2A60..0x1409F2C65
constexpr uintptr_t kAddrProfileOptionResCtor       = 0x140984290ULL; // ctor   .pdata 0x140984290..0x14098463B
constexpr uintptr_t kAddrProfileOptionBoolOnEvent   = 0x140988E50ULL; // vt[5]  .pdata 0x140988E50..0x14098905D
constexpr uintptr_t kAddrProfileOptionResOnEvent    = 0x1409896A0ULL; // vt[5]  .pdata 0x1409896A0..0x140989B0E
constexpr uintptr_t kAddrProfileOptionBoolSyncOut   = 0x14098E0C0ULL; // vt[22] .pdata 0x14098E0C0..0x14098E137
constexpr uintptr_t kAddrProfileOptionEnumSyncOut   = 0x14098E760ULL; // helper .pdata 0x14098E760..0x14098E954
constexpr uintptr_t kAddrMenuRootSetActiveSubMenu   = 0x1409F0510ULL; // helper .pdata 0x1409F0510..0x1409F0680

// Runtime Entity Vtables & EBX DataContainer Vtable Fallbacks
constexpr uintptr_t kVtableProfileOptionEntityBool  = 0x14159E2F0ULL;
constexpr uintptr_t kVtableProfileOptionEntityEnum  = 0x14159E3B0ULL;
constexpr uintptr_t kVtableProfileOptionEntityRes   = 0x14159E470ULL;
constexpr uintptr_t kVtableSelectorWidget           = 0x1415BEDD0ULL;
constexpr uintptr_t kVtableSliderWidget             = 0x1415BF0E0ULL;
constexpr uintptr_t kVtableUIWidgetBlueprint        = 0x1414AB278ULL;
constexpr uintptr_t kVtableWidgetRefEntityData      = 0x1414AB7D8ULL;
constexpr uintptr_t kVtableSelectorListIfaceData    = 0x1415E3710ULL;
constexpr uintptr_t kVtableProfileOptionEnumData    = 0x1415DF628ULL;
constexpr uintptr_t kVtableSubMenuEmptyData         = 0x1415E12F0ULL;

constexpr uint8_t kPrologGetStringById[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F,
};
constexpr uint8_t kPrologLocMgrVt17[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48,
};
constexpr uint8_t kPrologSaveSettings[16] = {
    0x40, 0x53, 0x48, 0x81, 0xEC, 0x60, 0x01, 0x00,
    0x00, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF,
};
constexpr uint8_t kPrologSelectorGetValue[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x15, 0x1D,
    0x47, 0x54, 0x01, 0x48, 0x81, 0xC1, 0xA8, 0x00,
};
constexpr uint8_t kPrologSelectorCanPrev[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x15, 0x1D,
    0x70, 0x54, 0x01, 0x48, 0x81, 0xC1, 0xB8, 0x00,
};
constexpr uint8_t kPrologSelectorCanNext[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x15, 0xAD,
    0x70, 0x54, 0x01, 0x48, 0x81, 0xC1, 0xC8, 0x00,
};
constexpr uint8_t kPrologSelectorSelPrev[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0x01, 0x48, 0x8B, 0xD9, 0xFF, 0x90, 0xC0, 0x00,
};
constexpr uint8_t kPrologSelectorSelNext[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0x01, 0x48, 0x8B, 0xD9, 0xFF, 0x90, 0xC8, 0x00,
};
constexpr uint8_t kPrologSelectorWidgetOnInit[16] = {
    0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC,
    0xA0, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kPrologSliderWidgetOnInput[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x28,
    0x3B, 0x90, 0xC4, 0x00, 0x00, 0x00, 0x75, 0x13,
};
constexpr uint8_t kPrologSliderWidgetOnInit[16] = {
    0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC,
    0xA0, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kPrologProfileOptionBoolOnEvent[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kPrologSelectorIfaceOnPropChanged[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x02,
    0x48, 0x8B, 0xD9, 0x3D, 0x3B, 0x5A, 0xD1, 0xF9,
};
constexpr uint8_t kPrologProfileOptionBoolSyncOut[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0x41, 0x28, 0x48, 0x8B,
};
constexpr uint8_t kPrologProfileOptionResCtor[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24,
};
constexpr uint8_t kPrologProfileOptionResOnEvent[16] = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x8D, 0x6C, 0x24,
    0x90, 0x48, 0x81, 0xEC, 0x70, 0x01, 0x00, 0x00,
};
constexpr uint8_t kPrologProfileOptionEnumSyncOut[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, 0x40, 0x04, 0x00, 0x00, 0x48,
};
constexpr uint8_t kPrologUpdateMasterPatchParams[16] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x05, 0x9D,
    0xC9, 0x59, 0x01, 0x0F, 0x29, 0x7C, 0x24, 0x20,
};
constexpr uint8_t kPrologMenuRootSetActiveSubMenu[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};

// ============================================================================
// Frostbite 32-bit FNV-1 / DJB2 Field, Event & Link Hashes
// ============================================================================

constexpr fb::s32 kLink_MenuItems             = static_cast<fb::s32>(0x8CEFF3B0u);
constexpr fb::s32 kLink_Interface             = static_cast<fb::s32>(0xE2BAAAE0u);
constexpr fb::s32 kLink_ButtonInterfaces      = static_cast<fb::s32>(0xDA8D77C5u);
constexpr fb::s32 kLink_SubMenu               = static_cast<fb::s32>(0x7F422412u);
constexpr fb::s32 kLink_SubMenus              = static_cast<fb::s32>(0x6786A621u);
constexpr fb::s32 kLink_Manual                = static_cast<fb::s32>(0x35BC2CCEu);
constexpr fb::s32 kLink_RivalsUnleashed       = static_cast<fb::s32>(0x52554558u); // Custom link pin

constexpr fb::s32 kProp_Vec3                  = static_cast<fb::s32>(0x7C874D06u);
constexpr fb::s32 kProp_PositionOffset        = static_cast<fb::s32>(0xE88D5991u);
constexpr fb::s32 kProp_Flash                 = static_cast<fb::s32>(0x0C579195u);
constexpr fb::s32 kProp_Alpha                 = static_cast<fb::s32>(0x0C426471u);
constexpr fb::s32 kProp_WidgetAlpha           = static_cast<fb::s32>(0x85D3829Du);
constexpr fb::s32 kProp_Value                 = static_cast<fb::s32>(0x0D6EF36Eu);
constexpr fb::s32 kProp_EnumDisplayString     = static_cast<fb::s32>(0x80CB5A51u);
constexpr fb::s32 kProp_MenuModified          = static_cast<fb::s32>(0x2EFA2B77u);
constexpr fb::s32 kProp_InfoText              = static_cast<fb::s32>(0xCFB7779Eu);
constexpr fb::s32 kProp_SwitchIn2             = static_cast<fb::s32>(0x2B534105u); // "In2"

constexpr fb::s32 kEvent_SelectNext           = static_cast<fb::s32>(0x4C7BF5CAu);
constexpr fb::s32 kEvent_SelectPrevious       = static_cast<fb::s32>(0xD15A9D7Cu);
constexpr fb::s32 kEvent_EnumNext             = static_cast<fb::s32>(0x7C82EB22u);
constexpr fb::s32 kEvent_EnumPrevious         = static_cast<fb::s32>(0x9CD5EFD4u);
constexpr fb::s32 kEvent_SliderIncrease       = static_cast<fb::s32>(0xD4977021u);
constexpr fb::s32 kEvent_SliderDecrease       = static_cast<fb::s32>(0xC1395587u);
constexpr fb::s32 kEvent_SetTrue              = static_cast<fb::s32>(0xA4253151u);
constexpr fb::s32 kEvent_SetFalse             = static_cast<fb::s32>(0x27D4023Au);
constexpr fb::s32 kEvent_Toggle               = static_cast<fb::s32>(0xC0E8C897u);
constexpr fb::s32 kEvent_SplitterOut          = static_cast<fb::s32>(0xF7CE107Fu);
constexpr fb::s32 kEvent_Snapshot             = static_cast<fb::s32>(0x24823778u);
constexpr fb::s32 kEvent_Apply                = static_cast<fb::s32>(0x0C487271u);
constexpr fb::s32 kEvent_Revert               = static_cast<fb::s32>(0xEF818526u);
constexpr fb::s32 kEvent_RestoreDefault       = static_cast<fb::s32>(0x4B4ED1A6u);
constexpr uint32_t kEvent_CloseMenu           = 0x25B81880U;

constexpr uint32_t kEventTargetClient         = 2U;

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

// ============================================================================
// Frostbite EBX Struct Views (Verified Sizes & Offsets in NFS14_typeinfo.bin)
// ============================================================================

struct DynamicLink {
    fb::s32 id;
};
static_assert(sizeof(DynamicLink) == 0x04);

struct EventSpec {
    fb::s32 id;
};
static_assert(sizeof(EventSpec) == 0x04);

struct EventConnection {
    fb::DataContainer* source;
    fb::DataContainer* target;
    EventSpec sourceEvent;
    EventSpec targetEvent;
    uint32_t targetType;
};
static_assert(sizeof(EventConnection) == 0x20);

struct ProfileOptionDataEnumItem {
    const char* displayName;
    bool isDefault;
    uint8_t pad[7];
};
static_assert(sizeof(ProfileOptionDataEnumItem) == 0x10);

// ============================================================================
// Localization Table ("ID_RU_*" -> UTF-8)
// ============================================================================

struct LocEntry {
    std::string_view key;
    const char* value;
};

constexpr LocEntry kCustomStrings[] = {
    // GAME Settings
    {"ID_RU_IMPULSE_TRIGGERS", "Impulse Triggers"},
    {"ID_RU_IMPULSE_TRIGGERS_HELP",
     "Enables trigger vibration feedback for throttle, braking, wheel slip, and impacts on Xbox controllers."},
    {"ID_RU_SKIP_INTRO", "Skip Intro"},
    {"ID_RU_SKIP_INTRO_HELP",
     "Automatically skips the startup logos and opening intro video when launching the game."},
    {"ID_RU_SP_PAUSE", "Pause in Single-Player"},
    {"ID_RU_SP_PAUSE_HELP",
     "Pauses gameplay simulation and world audio when opening the Pause Menu while driving in Single-Player mode."},

    // GAME Settings - Photo Mode
    {"ID_RU_PHOTO_MODE", "PHOTO MODE"},
    {"ID_RU_PHOTO_MODE_ENABLE", "Photo Mode"},
    {"ID_RU_PHOTO_MODE_ENABLE_HELP",
     "Enables native Frostbite 3 Photo Mode with optical prime lenses, post-processing, world controls, and lossless PNG snapshots."},
    {"ID_RU_PHOTO_MODE_BUTTON", "Photo Mode Button"},
    {"ID_RU_PHOTO_MODE_BUTTON_HELP",
     "Selects the controller stick button for Quick Snapshot (tap) and Photo Mode (hold). Keyboard F2 is always available."},
    {"ID_RU_PHOTO_MODE_BTN_L3", "L3"},
    {"ID_RU_PHOTO_MODE_BTN_R3", "R3 (NFS 2015)"},
    {"ID_RU_PHOTO_MODE_CAPTURE_RES", "Photo Capture Resolution"},
    {"ID_RU_PHOTO_MODE_CAPTURE_RES_HELP",
     "Sets the internal super-sampling scale used when taking Photo Mode snapshots."},
    {"ID_RU_PHOTO_MODE_SCALE_CURRENT", "Render Scale"},
    {"ID_RU_PHOTO_MODE_SCALE_150", "150%"},
    {"ID_RU_PHOTO_MODE_SCALE_200", "200%"},
    {"ID_RU_PHOTO_MODE_CROP_GUIDE", "Crop Photo to Guide"},
    {"ID_RU_PHOTO_MODE_CROP_GUIDE_HELP",
     "Automatically crops saved PNG snapshots to match the active 2.39:1 Cinemascope or 4:5 Portrait composition guide."},

    // Photo Mode UI - Tabs
    {"ID_RU_PHOTO_MODE_TAB_FILTERS", "FILTERS"},
    {"ID_RU_PHOTO_MODE_TAB_CAMERA", "CAMERA"},
    {"ID_RU_PHOTO_MODE_TAB_COLOR", "COLOR"},
    {"ID_RU_PHOTO_MODE_TAB_WORLD", "WORLD & CAR"},

    // Photo Mode UI - Sliders & Selectors
    {"ID_RU_PHOTO_MODE_LUT", "Color Filter (LUT)"},
    {"ID_RU_PHOTO_MODE_LUT_STRENGTH", "Filter Strength"},
    {"ID_RU_PHOTO_MODE_CAMERA_MODE", "Camera Mode"},
    {"ID_RU_PHOTO_MODE_CAM_ORBIT", "Orbit"},
    {"ID_RU_PHOTO_MODE_CAM_FREEFLY", "Free-Fly"},
    {"ID_RU_PHOTO_MODE_FOCAL_LENGTH", "Focal Length"},
    {"ID_RU_PHOTO_MODE_ROLL", "Camera Roll"},
    {"ID_RU_PHOTO_MODE_DOF_ENABLE", "Depth of Field"},
    {"ID_RU_PHOTO_MODE_DOF_MODE", "DoF Method"},
    {"ID_RU_PHOTO_MODE_DOF_BOKEH", "Bokeh"},
    {"ID_RU_PHOTO_MODE_DOF_GAUSSIAN", "Gaussian Near+Far"},
    {"ID_RU_PHOTO_MODE_APERTURE", "Aperture"},
    {"ID_RU_PHOTO_MODE_FOCUS_MODE", "Focus Mode"},
    {"ID_RU_PHOTO_MODE_FOCUS_AF", "Auto Focus"},
    {"ID_RU_PHOTO_MODE_FOCUS_MF", "Manual Focus"},
    {"ID_RU_PHOTO_MODE_FOCUS_DIST", "Focus Distance"},
    {"ID_RU_PHOTO_MODE_VIGNETTE", "Vignette"},
    {"ID_RU_PHOTO_MODE_FILM_GRAIN", "Film Grain"},
    {"ID_RU_PHOTO_MODE_CHROMATIC_AB", "Chromatic Aberration"},
    {"ID_RU_PHOTO_MODE_LENS_DISTORT", "Lens Distortion"},
    {"ID_RU_PHOTO_MODE_LENS_FLARE", "Lens Flare"},
    {"ID_RU_PHOTO_MODE_EXPOSURE", "Exposure (EV)"},
    {"ID_RU_PHOTO_MODE_CONTRAST", "Contrast"},
    {"ID_RU_PHOTO_MODE_BRIGHTNESS", "Brightness"},
    {"ID_RU_PHOTO_MODE_SATURATION", "Saturation"},
    {"ID_RU_PHOTO_MODE_HUE", "Hue Shift"},
    {"ID_RU_PHOTO_MODE_TINT_R", "Red Tint"},
    {"ID_RU_PHOTO_MODE_TINT_G", "Green Tint"},
    {"ID_RU_PHOTO_MODE_TINT_B", "Blue Tint"},
    {"ID_RU_PHOTO_MODE_BLOOM", "Bloom Scale"},
    {"ID_RU_PHOTO_MODE_TONEMAPPER", "Tonemapper"},
    {"ID_RU_PHOTO_MODE_WORLD_PAUSE", "World Simulation"},
    {"ID_RU_PHOTO_MODE_TIME_SCALE", "Slow-Motion"},
    {"ID_RU_PHOTO_MODE_TOD", "Time of Day"},
    {"ID_RU_PHOTO_MODE_WEATHER", "Weather"},
    {"ID_RU_PHOTO_MODE_DRIVER", "Driver Visibility"},
    {"ID_RU_PHOTO_MODE_LIGHTS", "Vehicle Lights"},
    {"ID_RU_PHOTO_MODE_AERO", "Active Aero"},
    {"ID_RU_PHOTO_MODE_GUIDE", "Composition Guide"},
    {"ID_RU_PHOTO_MODE_GUIDE_OFF", "Off"},
    {"ID_RU_PHOTO_MODE_GUIDE_THIRDS", "Rule of Thirds"},
    {"ID_RU_PHOTO_MODE_GUIDE_GOLDEN", "Golden Ratio"},
    {"ID_RU_PHOTO_MODE_GUIDE_239", "2.39:1 Cinemascope"},
    {"ID_RU_PHOTO_MODE_GUIDE_45", "4:5 Portrait"},
    {"ID_RU_PHOTO_MODE_RESET_ALL", "Reset Effects"},

    // Photo Mode UI - Optical Primes & F-Stops
    {"ID_RU_PHOTO_MODE_PRIME_14", "14mm"},
    {"ID_RU_PHOTO_MODE_PRIME_18", "18mm"},
    {"ID_RU_PHOTO_MODE_PRIME_24", "24mm"},
    {"ID_RU_PHOTO_MODE_PRIME_28", "28mm"},
    {"ID_RU_PHOTO_MODE_PRIME_35", "35mm"},
    {"ID_RU_PHOTO_MODE_PRIME_50", "50mm"},
    {"ID_RU_PHOTO_MODE_PRIME_55", "55mm"},
    {"ID_RU_PHOTO_MODE_PRIME_85", "85mm"},
    {"ID_RU_PHOTO_MODE_PRIME_105", "105mm"},
    {"ID_RU_PHOTO_MODE_PRIME_135", "135mm"},
    {"ID_RU_PHOTO_MODE_PRIME_200", "200mm"},
    {"ID_RU_PHOTO_MODE_FSTOP_OFF", "OFF"},
    {"ID_RU_PHOTO_MODE_FSTOP_14", "f/1.4"},
    {"ID_RU_PHOTO_MODE_FSTOP_20", "f/2.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_28", "f/2.8"},
    {"ID_RU_PHOTO_MODE_FSTOP_40", "f/4.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_56", "f/5.6"},
    {"ID_RU_PHOTO_MODE_FSTOP_80", "f/8.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_11", "f/11"},
    {"ID_RU_PHOTO_MODE_FSTOP_16", "f/16"},
    {"ID_RU_PHOTO_MODE_FSTOP_22", "f/22"},

    // Photo Mode UI - Controls Legend, Prompts & Toasts
    {"ID_RU_PHOTO_MODE_CTRL_TITLE", "CAMERA & UI CONTROLS"},
    {"ID_RU_PHOTO_MODE_PROMPT_SNAP", "TAKE SNAPSHOT"},
    {"ID_RU_PHOTO_MODE_PROMPT_EFFECTS", "EFFECTS"},
    {"ID_RU_PHOTO_MODE_PROMPT_CONTROLS", "CONTROLS"},
    {"ID_RU_PHOTO_MODE_PROMPT_HIDE_UI", "HIDE UI"},
    {"ID_RU_PHOTO_MODE_PROMPT_PAUSE", "PAUSE / +1 TICK"},
    {"ID_RU_PHOTO_MODE_PROMPT_RESET", "RESET CAMERA"},
    {"ID_RU_PHOTO_MODE_PROMPT_EXIT", "EXIT"},
    {"ID_RU_PHOTO_MODE_BADGE_PAUSED", "PAUSED"},
    {"ID_RU_PHOTO_MODE_BADGE_LIVE", "LIVE"},
    {"ID_RU_PHOTO_MODE_TOAST_SAVED", "SNAPSHOT SAVED"},
    {"ID_RU_PHOTO_MODE_TOAST_LIVE", "LIVE SESSION — PAUSE DISABLED"},

    // AUDIO Settings
    {"ID_RU_AUDIO_SPEAKERS_HELP",
     "Selects the audio output mix: Stereo downmix for two-speaker setups, Headphones for binaural virtual surround, or discrete 5.1 and 7.1 Surround."},
    {"ID_RU_AUDIO_STEREO", "Stereo"},
    {"ID_RU_AUDIO_SURROUND_51", "5.1 Surround"},
    {"ID_RU_AUDIO_SURROUND_71", "7.1 Surround"},
    {"ID_MENU_CONTENT_AUDIO_DYNAMICS_HELPTEXT",
     "Controls audio dynamic range. Lower values compress loud and quiet sounds for late-night listening, while 100 delivers full dynamic range."},

    // PC SETTINGS - Custom Options
    {"ID_RU_WINDOW_MODE", "Window Mode"},
    {"ID_RU_WINDOW_MODE_HELP",
     "Selects between Windowed, Borderless, and Fullscreen display modes."},
    {"ID_RU_WM_WINDOWED", "Windowed"},
    {"ID_RU_WM_BORDERLESS", "Borderless"},
    {"ID_RU_WM_FULLSCREEN", "Fullscreen"},

    {"ID_RU_VSYNC", "VSync"},
    {"ID_RU_VSYNC_HELP",
     "Synchronizes frame delivery with your display refresh rate to prevent screen tearing."},

    {"ID_RU_LIMIT_FPS", "Limit FPS"},
    {"ID_RU_LIMIT_FPS_HELP",
     "Limits the maximum frame rate to match your display, keep frame pacing consistent, or run uncapped."},
    {"ID_RU_FPS_UNLIMITED", "Unlimited"},

    {"ID_RU_RESOLUTION_SCALE", "Resolution Scale"},
    {"ID_RU_RESOLUTION_SCALE_HELP",
     "Scales internal 3D rendering resolution from 50% to 150% while keeping menus and HUD elements sharp."},

    {"ID_RU_GRAPHICS_PRESET", "Graphics Preset"},
    {"ID_RU_GRAPHICS_PRESET_HELP",
     "Applies an overall visual quality preset across all graphics settings, or shows Custom when individual options are adjusted."},
    {"ID_RU_PRESET_CUSTOM", "Custom"},

    {"ID_RU_ANTIALIASING", "Anti-Aliasing"},
    {"ID_RU_ANTIALIASING_HELP",
     "Smooths jagged edges and shimmering. FXAA is fast, SMAA stays crisp, and SMAA T2x adds 2x temporal anti-aliasing."},
    {"ID_RU_AA_NONE", "None"},
    {"ID_RU_AA_FXAA_LOW", "FXAA Low"},
    {"ID_RU_AA_FXAA_MED", "FXAA Medium"},
    {"ID_RU_AA_FXAA", "FXAA"},
    {"ID_RU_AA_SMAA", "SMAA"},
    {"ID_RU_AA_SMAA_T2X", "SMAA T2x"},

    // PC SETTINGS - Restored & Polished Quality Descriptions
    {"ID_MENU_CONTENT_SETTINGS_HEADLIGHT_SHADOWS_HELPTEXT",
     "Casts dynamic shadows from car headlights onto the road, traffic, and roadside objects at night."},
    {"ID_RU_TEXTURE_QUALITY", "Texture Quality"},
    {"ID_RU_TEXTURE_QUALITY_HELP",
     "Adjusts surface texture sharpness and material clarity across vehicles, roads, and environments."},
    {"ID_RU_MESH_QUALITY", "Mesh Quality"},
    {"ID_RU_MESH_QUALITY_HELP",
     "Adjusts 3D model detail and draw distance for cars, buildings, and roadside objects."},
    {"ID_RU_TERRAIN_QUALITY", "Terrain Quality"},
    {"ID_RU_TERRAIN_QUALITY_HELP",
     "Adjusts surface detail and geometric smoothness across roads, hills, and distant landscapes."},
    {"ID_RU_UNDERGROWTH_QUALITY", "Undergrowth Quality"},
    {"ID_RU_UNDERGROWTH_QUALITY_HELP",
     "Adjusts the density and draw distance of grass, shrubs, and roadside foliage."},
    {"ID_RU_HBAO_FULL", "HBAO Full"},

    // EXTRAS - Rivals Unleashed Easter Egg Page
    {"ID_RU_EXTRAS_BTN", "RIVALS UNLEASHED"},
    {"ID_RU_EXTRAS_BTN_HELP",
     "Read the story behind Rivals Unleashed and how Redview County was freed from its 30 FPS lock."},
    {"ID_RU_EXTRAS_TITLE", "RIVALS UNLEASHED"},

    {"ID_RU_CH1_TITLE", "ABOUT RIVALS UNLEASHED"},
    {"ID_RU_CH1_BODY",
     "Welcome to Redview County, unbound.\n\n"
     "When Need for Speed Rivals launched in November 2013, Ghost Games built a breathtaking "
     "storm-swept playground of coastal highways, snowy peaks, and relentless pursuits, "
     "yet locked its entire simulation and presentation to 30 frames per second.\n\n"
     "Rivals Unleashed is a labor of love crafted to let this Frostbite 3 classic breathe "
     "at modern refresh rates without losing an ounce of its original soul."},

    {"ID_RU_CH2_TITLE", "BREAKING THE 30 FPS BARRIER"},
    {"ID_RU_CH2_BODY",
     "Simply raising the frame rate cap in Rivals originally caused sped-up gameplay, "
     "camera judder, broken pursuit tech timing, and physics instability.\n\n"
     "Under the hood, Rivals Unleashed decouples rendering from the fixed simulation tick "
     "and smoothly interpolates vehicle transforms, chase cameras, world-space HUD reticles, "
     "and EMP lock-on tracking across every single frame.\n\n"
     "Whether you cruise at 60 Hz, 144 Hz, or beyond, every drift and takedown feels razor-sharp."},

    {"ID_RU_CH3_TITLE", "RESTORED ENGINE TECH"},
    {"ID_RU_CH3_BODY",
     "Deep inside Frostbite 3 lay genuine PC features that never surfaced in the original menus.\n\n"
     "Rivals Unleashed unlocks native subpixel morphological anti-aliasing, internal resolution scaling "
     "with Lanczos resampling, borderless fullscreen, and the four hidden PC quality tiers "
     "(texture, mesh, terrain, and undergrowth quality), alongside stabilized mountain terrain "
     "streaming and native Xbox controller impulse trigger feedback."},

    {"ID_RU_CH4_TITLE", "THANK YOU FOR PLAYING"},
    {"ID_RU_CH4_BODY",
     "Great racing games deserve to outlive the hardware limits of their launch era.\n\n"
     "Thank you to the original developers who poured their craft into Redview County's "
     "dynamic weather, roaring engines, and high-stakes cop-versus-racer chases, "
     "and thank you for strapping in and keeping Need for Speed Rivals alive.\n\n"
     "See you on Kingfisher Road. Drive safe, or don't."},
};

const char* LookupCustomString(const char* sid) noexcept {
    if (!sid || sid[0] != 'I' || sid[1] != 'D' || sid[2] != '_') {
        return nullptr;
    }
    if (!((sid[3] == 'R' && sid[4] == 'U' && sid[5] == '_') ||
          (sid[3] == 'M' && sid[4] == 'E' && sid[5] == 'N'))) {
        return nullptr;
    }
    const std::string_view target{sid};
    for (const auto& entry : kCustomStrings) {
        if (entry.key == target) {
            return entry.value;
        }
    }
    return nullptr;
}

bool SafeCopyCustomStringSeh(const char* sid, char* outBuf, uint32_t bufSize) noexcept {
    if (!sid || !outBuf || bufSize == 0) {
        return false;
    }
    __try {
        const char* resolved = LookupCustomString(sid);
        if (!resolved) {
            return false;
        }
        const size_t len = std::strlen(resolved);
        const size_t copyLen = std::min<size_t>(len, static_cast<size_t>(bufSize - 1U));
        if (copyLen > 0) {
            std::memcpy(outBuf, resolved, copyLen);
        }
        outBuf[copyLen] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ============================================================================
// Permanent Aligned EBX Allocator & Low-Level SEH Helpers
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

bool SafeReadU32(uintptr_t addr, uint32_t& out) noexcept {
    if (!IsPlausibleAddr(addr) || (addr & 0x3ULL) != 0) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint32_t*>(addr);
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
    // Pin m_refCnt to 0x7FFF (32767 headroom both ways so 32-bit xadd never hits 0 or carries into m_flags),
    // clear 0x0100 & 0x0800, and mark 0x2000 (in-place / non-heap-owned).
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

// Frostbite fb::Array<T> stores `int32_t size` at `((int32_t*)m_firstElement)[-1]`.
// Frostbite 3 fb::Array<T> / fb::RefArray<T> NEVER allows nullptr: every empty array MUST
// point to a 16B-aligned buffer whose preceding int32_t ([-1]) == 0 (matching NFS14.exe 0x141CA6E18).
void* GetEmptyFbArray() noexcept {
    alignas(16) static uint8_t s_emptyArrayBuf[32]{};
    return s_emptyArrayBuf + 16;
}

// Allocate with a 16-byte prefix so `m_firstElement` is 16-byte aligned and `[-1]` holds count.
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

template <typename T>
void WriteFieldSafe(uintptr_t fieldAddr, const T& value) {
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

// ============================================================================
// Direct Engine Call Wrappers (SEH-Guarded)
// ============================================================================

using FnGetStringById          = void(__fastcall*)(const char*, char*, uint32_t);
using FnLocMgrGetStringVt17    = void(__fastcall*)(void*, const char*, char*, uint32_t);
using FnSaveSettings           = bool(__fastcall*)(void*);
using FnNotifyPropChanged      = void(__fastcall*)(void*, uint8_t);
using FnEntityFireEvent        = void(__fastcall*)(void*, void*, const void*, uint32_t);
using FnCategoryGetBool        = bool(__fastcall*)(void*, const char*);
using FnCategoryFindOptionData = void*(__fastcall*)(void*, const char*);
using FnCategoryGetEnumIndex   = int32_t(__fastcall*)(void*, const char*);
using FnCategorySetBool        = void(__fastcall*)(void*, const char*, uint8_t);
using FnCategorySetFloat       = void(__fastcall*)(void*, const char*, float);
using FnCategorySetEnumIndex   = void(__fastcall*)(void*, const char*, int32_t);
using FnResolutionGetModes     = void(__fastcall*)(void**, uint32_t*);
using FnSoundGetMasterPatch    = void*(__fastcall*)(void*);
using FnPatchSetParamFloat     = void(__fastcall*)(void*, uint32_t, float);
using FnWidgetAction           = void(__fastcall*)(void*);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookInline> g_getStringByIdHook{};
ru::NoDestruct<SafetyHookInline> g_locMgrVt17Hook{};
ru::NoDestruct<SafetyHookInline> g_saveSettingsHook{};
ru::NoDestruct<SafetyHookInline> g_selectorGetValueHook{};
ru::NoDestruct<SafetyHookInline> g_selectorCanPrevHook{};
ru::NoDestruct<SafetyHookInline> g_selectorCanNextHook{};
ru::NoDestruct<SafetyHookInline> g_selectorSelPrevHook{};
ru::NoDestruct<SafetyHookInline> g_selectorSelNextHook{};
ru::NoDestruct<SafetyHookInline> g_selectorIfaceOnPropChangedHook{};
ru::NoDestruct<SafetyHookInline> g_selectorWidgetOnInitHook{};
ru::NoDestruct<SafetyHookInline> g_sliderWidgetOnInputHook{};
ru::NoDestruct<SafetyHookInline> g_sliderWidgetOnInitHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionBoolOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionBoolSyncOutHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionResCtorHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionResOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionEnumSyncOutHook{};
ru::NoDestruct<SafetyHookInline> g_updateMasterPatchHook{};
ru::NoDestruct<SafetyHookInline> g_menuRootSetActiveSubMenuHook{};

std::atomic<LaunchPhotoModeCallback> g_launchPhotoModeCallback{nullptr};
std::atomic<void*> g_photoModeSubMenuData{nullptr};

void SyncPhotoModeMenuTabAvailability(bool enabled) noexcept {
    if (void* pmSubData = g_photoModeSubMenuData.load(std::memory_order_acquire); pmSubData != nullptr) {
        const auto addr = reinterpret_cast<uintptr_t>(pmSubData);
        if (IsPlausibleAddr(addr)) {
            __try {
                *reinterpret_cast<uint8_t*>(addr + 0xD3) = enabled ? 1U : 0U;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
}

void* GetProfileOptionsCategoryPtr(int categoryIndex) noexcept {
    uintptr_t mgr = 0;
    if (!SafeReadPtr(kAddrProfileOptionsMgrGlobal, mgr) || !IsPlausibleAddr(mgr)) {
        return nullptr;
    }
    return reinterpret_cast<void*>(mgr + 0x10ULL + static_cast<uintptr_t>(categoryIndex) * 0x60ULL);
}

void* FindProfileOptionDataSeh(int categoryIndex, const char* uniqueId) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return nullptr;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategoryFindOptionData>(kAddrCategoryFindOptionData);
        return fn(cat, uniqueId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void* FindRenderProfileOptionDataSeh(const char* uniqueId) noexcept {
    return FindProfileOptionDataSeh(1, uniqueId); // 1 = GstRender
}

int32_t GetProfileEnumIndexSeh(int categoryIndex, const char* uniqueId, int32_t fallback = 0) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return fallback;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategoryGetEnumIndex>(kAddrCategoryGetEnumIndex);
        return fn(cat, uniqueId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return fallback;
    }
}

void SetProfileEnumIndexSeh(int categoryIndex, const char* uniqueId, int32_t index) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategorySetEnumIndex>(kAddrCategorySetEnumIndex);
        fn(cat, uniqueId, index);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

bool GetResolutionModeCountSeh(uint32_t& outCount) noexcept {
    outCount = 0;
    __try {
        void* modeList = nullptr;
        uint32_t count = 0;
        const auto fn = reinterpret_cast<FnResolutionGetModes>(kAddrResolutionGetModes);
        fn(&modeList, &count);
        outCount = count;
        return modeList != nullptr || count > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outCount = 0;
        return false;
    }
}

bool GetRenderProfileBoolSeh(const char* uniqueId, bool fallback) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(1);
    if (!cat || !uniqueId) {
        return fallback;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategoryGetBool>(kAddrCategoryGetBool);
        return fn(cat, uniqueId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return fallback;
    }
}

void SetProfileFloatSeh(int categoryIndex, const char* uniqueId, float value) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategorySetFloat>(kAddrCategorySetFloat);
        fn(cat, uniqueId, value);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

bool EnsureHeadphonesDacSlotPatchedSeh() noexcept {
    if (!mem::IsMemoryReadable(kAddrSpeakerCountToDacMode, 9 * sizeof(uint32_t))) {
        return false;
    }
    uint32_t slot2 = 0;
    uint32_t slot3 = 0;
    uint32_t slot6 = 0;
    uint32_t slot8 = 0;
    if (!SafeReadU32(kAddrSpeakerCountToDacMode + 2 * sizeof(uint32_t), slot2) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 3 * sizeof(uint32_t), slot3) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 6 * sizeof(uint32_t), slot6) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 8 * sizeof(uint32_t), slot8)) {
        return false;
    }
    if (slot2 != 1U || slot6 != 3U || slot8 != 4U) {
        return false;
    }
    if (slot3 != 6U) {
        WriteFieldSafe<uint32_t>(kAddrSpeakerCountToDacMode + 3 * sizeof(uint32_t), 6U);
    }
    return true;
}

bool IsDacModeHardwareSupportedSeh(uint32_t targetDacMode) noexcept {
    uint8_t count = 0;
    if (!SafeReadU8(kAddrSupportedDacModeCount, count) || count == 0 || count > 6) {
        return true;
    }
    for (uint8_t i = 0; i < count; ++i) {
        uint32_t mode = 0;
        if (SafeReadU32(kAddrSupportedDacModes + static_cast<uintptr_t>(i) * sizeof(uint32_t), mode) &&
            mode == targetDacMode) {
            return true;
        }
    }
    return false;
}

float ResolveSpeakerCountFloatForMode(AudioSpeakersMode mode) noexcept {
    const bool headphonesSlotReady = EnsureHeadphonesDacSlotPatchedSeh();
    uint32_t targetDacMode = 1U;
    float speakerCount = 2.0f;
    switch (mode) {
    case AudioSpeakersMode::Stereo:
        targetDacMode = 1U;
        speakerCount = 2.0f;
        break;
    case AudioSpeakersMode::Headphones:
        if (headphonesSlotReady) {
            targetDacMode = 6U;
            speakerCount = 3.0f;
        }
        break;
    case AudioSpeakersMode::Surround51:
        targetDacMode = 3U;
        speakerCount = 6.0f;
        break;
    case AudioSpeakersMode::Surround71:
        targetDacMode = 4U;
        speakerCount = 8.0f;
        break;
    default:
        break;
    }

    if (targetDacMode != 1U && !IsDacModeHardwareSupportedSeh(targetDacMode)) {
        return 2.0f; // Fall back to Stereo (Dac mode 1) on 2ch-only audio drivers
    }
    return speakerCount;
}

void ApplyMasterVolumeLiveSeh(int volPercent) noexcept {
    const float norm = static_cast<float>(std::clamp(volPercent, 0, 100)) / 100.0f;
    uintptr_t audioSettings = 0;
    if (SafeReadPtr(kAddrAudioSettingsGlobal, audioSettings) && IsPlausibleAddr(audioSettings)) {
        __try {
            *reinterpret_cast<float*>(audioSettings + 0x6C) = norm;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    SetProfileFloatSeh(0, "Volume", norm);
}

void ApplyAudioSpeakersLiveSeh(AudioSpeakersMode mode) noexcept {
    const float speakerCountFloat = ResolveSpeakerCountFloatForMode(mode);
    uintptr_t soundSys = 0;
    uint8_t ready = 0;
    if (!SafeReadPtr(kAddrSoundSystemGlobal, soundSys) || !IsPlausibleAddr(soundSys) ||
        !SafeReadU8(kAddrSoundMasterPatchReady, ready) || ready == 0) {
        return;
    }

    __try {
        const uintptr_t sysVft = *reinterpret_cast<const uintptr_t*>(soundSys);
        if (!mem::IsRangeWithin(sysVft, 4 * sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return;
        }
        const auto getPatchFn = *reinterpret_cast<FnSoundGetMasterPatch const*>(sysVft + 0x18);
        void* patch = getPatchFn ? getPatchFn(reinterpret_cast<void*>(soundSys)) : nullptr;
        const auto patchAddr = reinterpret_cast<uintptr_t>(patch);
        if (!IsPlausibleAddr(patchAddr)) {
            return;
        }
        const uintptr_t patchVft = *reinterpret_cast<const uintptr_t*>(patchAddr);
        if (!mem::IsRangeWithin(patchVft, 4 * sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return;
        }
        const auto setParamFn = *reinterpret_cast<FnPatchSetParamFloat const*>(patchVft + 0x18);
        if (setParamFn) {
            setParamFn(patch, kParam_MasterPatchSpeakerCount, speakerCountFloat);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void ApplyAudioSettingsLive() noexcept {
    const Config cfg = Config::Get();
    ApplyMasterVolumeLiveSeh(cfg.masterVolume);
    ApplyAudioSpeakersLiveSeh(cfg.speakers);
}

void SetRenderProfileBoolSeh(const char* uniqueId, bool enabled) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(1);
    if (!cat || !uniqueId) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnCategorySetBool>(kAddrCategorySetBool);
        fn(cat, uniqueId, enabled ? uint8_t{1} : uint8_t{0});
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void LocalizeSidToBuffer(const char* sid, char* outBuf, uint32_t bufSize) noexcept {
    if (!outBuf || bufSize == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (!sid || sid[0] == '\0') {
        return;
    }
    if (SafeCopyCustomStringSeh(sid, outBuf, bufSize)) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnGetStringById>(kAddrGetStringById);
        fn(sid, outBuf, bufSize);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::snprintf(outBuf, bufSize, "%s", sid);
    }
}

void WritePropertyWriterFloatSeh(uintptr_t propWriterFieldAddr, float value) noexcept {
    __try {
        const uintptr_t pw = *reinterpret_cast<const uintptr_t*>(propWriterFieldAddr);
        if (!IsPlausibleAddr(pw)) {
            return;
        }
        const uintptr_t hdr = *reinterpret_cast<const uintptr_t*>(pw);
        const uintptr_t storage = hdr & ~uintptr_t{3};
        if (!IsPlausibleAddr(storage)) {
            return;
        }
        *reinterpret_cast<uintptr_t*>(pw) = hdr | uintptr_t{3};
        *reinterpret_cast<float*>(storage) = value;
        const auto notifyFn = reinterpret_cast<FnNotifyPropChanged>(kAddrNotifyPropertyChanged);
        notifyFn(reinterpret_cast<void*>(pw), static_cast<uint8_t>((~hdr) & uintptr_t{1}));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void FireEntityEventOnSelfSeh(void* entity, uint32_t eventId) noexcept {
    if (!entity) {
        return;
    }
    __try {
        const auto base = reinterpret_cast<uintptr_t>(entity);
        void* bus = *reinterpret_cast<void* const*>(base + 0x20);
        const void* data = *reinterpret_cast<const void* const*>(base + 0x28);
        if (!bus || !data) {
            return;
        }
        const auto fireFn = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);
        fireFn(entity, bus, data, eventId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

// ============================================================================
// Custom Settings State & Active Widget Registry
// ============================================================================

enum class CustomSelectorKind : size_t {
    ImpulseTriggers       = 0,
    SkipIntro             = 1,
    WindowMode            = 2,
    VSync                 = 3,
    LimitFps              = 4,
    AntiAliasing          = 5,
    GraphicsPreset        = 6,
    AudioSpeakers         = 7,
    SinglePlayerPause     = 8,
    PhotoModeEnable       = 9,
    PhotoModeButton       = 10,
    PhotoModeCaptureScale = 11,
    PhotoModeCropToGuide  = 12,
    Count                 = 13,
};

struct EnumSelectorBinding {
    const void* listIfaceData = nullptr;
    const void* optionAsset   = nullptr;
};

struct FpsChoice {
    int displayHz = 0;     // 0 for Unlimited
    int storedMaxFps = 0;  // -1 for Native, 0 for Unlimited, >0 for exact FPS
    char label[32]{};
};

struct AaChoice {
    AntiAliasingMode mode = AntiAliasingMode::SMAA;
    const char* stringId = "ID_RU_AA_SMAA";
};

struct StagedDisplayState {
    WindowMode windowMode = WindowMode::Borderless;
    bool vsyncOn = true;
    int configVsync = -1;
    int maxFps = -1;
    int fpsIndex = 0;
    int resolutionScale = 100;
    AntiAliasingMode antiAliasing = AntiAliasingMode::SMAA;
    int aaIndex = 2;
    bool hbaoFull = false;
};

constexpr size_t kSelectorKindCount = static_cast<size_t>(CustomSelectorKind::Count);
constexpr size_t kMaxFpsChoices = 8;
constexpr size_t kMaxAaChoices  = 6;
constexpr size_t kMaxEnumSelectorBindings = 32;
constexpr size_t kMaxTrackedRenderEntities = 24;
constexpr size_t kMaxTrackedRenderBoolEntities = 8;

SRWLOCK g_uiLock = SRWLOCK_INIT; // Leaf lock ONLY - never held across engine or external calls!

StagedDisplayState g_stagedDisplay{};
StagedDisplayState g_snapshotDisplay{};

std::array<FpsChoice, kMaxFpsChoices> g_fpsChoices{};
size_t g_fpsChoiceCount = 0;

std::array<AaChoice, kMaxAaChoices> g_aaChoices{};
size_t g_aaChoiceCount = 0;

std::array<EnumSelectorBinding, kMaxEnumSelectorBindings> g_enumSelectorBindings{};
size_t g_enumSelectorBindingCount = 0;

// Static buffers returned by SelectorListIface::vt[23] (read synchronously on UI main thread)
std::array<std::array<char, 64>, kSelectorKindCount> g_selectorValueBufs{};

constexpr size_t kMaxTrackedWidgetSlots = 4;

std::array<const void*, kSelectorKindCount> g_selectorIfaceDataPtrs{};
std::array<std::array<void*, kMaxTrackedWidgetSlots>, kSelectorKindCount> g_activeSelectorWidgets{};

std::atomic<void*> g_resScaleIfaceData{nullptr};
std::array<void*, kMaxTrackedWidgetSlots> g_activeResScaleSliderWidgets{};

std::atomic<void*> g_masterVolIfaceData{nullptr};
std::array<void*, kMaxTrackedWidgetSlots> g_activeMasterVolSliderWidgets{};

std::atomic<const void*> g_screenResIfaceData{nullptr};
std::atomic<void*> g_activeResolutionEntity{nullptr};
std::array<void*, kMaxTrackedWidgetSlots> g_activeScreenResWidgets{};
std::array<void*, kMaxTrackedRenderEntities> g_activeRenderEnumEntities{};
std::array<void*, kMaxTrackedRenderBoolEntities> g_activeRenderBoolEntities{};
std::atomic<bool> g_applyingGraphicsPreset{false};
std::atomic<bool> g_aoPromotedToProfile{false};

std::atomic<const void*> g_gameplayAnchorBoolData{nullptr};
std::atomic<const void*> g_gameplayAnchorOptionAsset{nullptr};
std::atomic<const void*> g_audioAnchorBoolData{nullptr};
std::atomic<const void*> g_audioAnchorOptionAsset{nullptr};
std::atomic<const void*> g_displayAnchorBoolData{nullptr};
std::atomic<const void*> g_displayAnchorOptionAsset{nullptr};

SRWLOCK g_patchLock = SRWLOCK_INIT;
ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_patchedBlueprints{};
static_assert(std::is_trivially_destructible_v<decltype(g_patchedBlueprints)>);
std::atomic<void*> g_cachedGettingStartedBp{nullptr};
alignas(16) uint8_t g_templateListIfaceBytes[0x38]{};
std::atomic<bool> g_hasTemplateListIfaceSnapshot{false};

struct DisplayScrollTemplate {
    const void* subMenuObj  = nullptr;
    const void* seqEntity   = nullptr;
    const void* vecBuilder  = nullptr;
    const void* mathOp      = nullptr;
    const void* propCast    = nullptr;
    const void* logicRef    = nullptr;
    const void* floatA      = nullptr;
    const void* floatB      = nullptr;
    const void* notTop      = nullptr;
    const void* notBot      = nullptr;
    const void* topArrow    = nullptr;
    const void* bottomArrow = nullptr;
    std::vector<void*> textureMappings;
    std::vector<fb::PropertyConnection> scrollProps;
    std::vector<EventConnection> scrollEvents;
    std::vector<fb::LinkConnection> scrollLinks;
};
SRWLOCK g_scrollTemplateLock = SRWLOCK_INIT;
ru::NoDestruct<DisplayScrollTemplate> g_displayScrollTemplate{};
static_assert(std::is_trivially_destructible_v<decltype(g_displayScrollTemplate)>);
std::atomic<bool> g_hasScrollTemplate{false};

int ClampResolutionScaleStep(int rawScale) noexcept {
    return std::clamp(rawScale, 50, 150);
}

float ScalePercentToNormalized(int scalePercent) noexcept {
    const int clamped = ClampResolutionScaleStep(scalePercent);
    return static_cast<float>(clamped - 50) / 100.0f;
}

// +0.005/100 bias prevents UIUnitLocalizationEntity (0x140725960 cvttsd2si) truncation on e.g. 53/59
float MasterVolumeToSliderNorm(int volPercent) noexcept {
    const int clamped = std::clamp(volPercent, 0, 100);
    if (clamped <= 0) {
        return 0.0f;
    }
    if (clamped >= 100) {
        return 1.0f;
    }
    return (static_cast<float>(clamped) + 0.005f) / 100.0f;
}

void RebuildDisplayChoiceTablesLocked(int currentMaxFps, AntiAliasingMode currentAa, double primaryHz) noexcept {
    const double safeHz = (primaryHz >= 24.0 && primaryHz <= 1000.0) ? primaryHz : 60.0;
    const int nativeHz = std::max(30, static_cast<int>(std::lround(safeHz)));
    const int native95Hz = std::max(30, static_cast<int>(std::lround(safeHz * 0.95)));

    struct CandidateFps {
        int hz;
        bool isNative;
    };
    CandidateFps candidates[6]{
        {30, false},
        {60, false},
        {120, false},
        {native95Hz, false},
        {nativeHz, true},
        {0, false},
    };
    size_t candCount = 5;
    if (currentMaxFps > 0) {
        candidates[candCount++] = {std::clamp(currentMaxFps, 30, 10000), false};
    }

    // Deduplicate colliding Hz values (preferring isNative = true so <Native> stores -1)
    CandidateFps uniqueCands[6]{};
    size_t uniqueCount = 0;
    for (size_t i = 0; i < candCount; ++i) {
        bool merged = false;
        for (size_t j = 0; j < uniqueCount; ++j) {
            if (uniqueCands[j].hz == candidates[i].hz) {
                if (candidates[i].isNative) {
                    uniqueCands[j].isNative = true;
                }
                merged = true;
                break;
            }
        }
        if (!merged && uniqueCount < 6) {
            uniqueCands[uniqueCount++] = candidates[i];
        }
    }

    std::sort(uniqueCands, uniqueCands + uniqueCount, [](const CandidateFps& a, const CandidateFps& b) {
        return a.hz < b.hz;
    });

    g_fpsChoiceCount = 0;
    for (size_t i = 0; i < uniqueCount && g_fpsChoiceCount + 1 < kMaxFpsChoices; ++i) {
        FpsChoice& dst = g_fpsChoices[g_fpsChoiceCount++];
        dst.displayHz = uniqueCands[i].hz;
        dst.storedMaxFps = uniqueCands[i].isNative ? -1 : uniqueCands[i].hz;
        std::snprintf(dst.label, sizeof(dst.label), "%d", uniqueCands[i].hz);
    }
    {
        FpsChoice& unlim = g_fpsChoices[g_fpsChoiceCount++];
        unlim.displayHz = 0;
        unlim.storedMaxFps = 0;
        unlim.label[0] = '\0'; // Localized via ID_RU_FPS_UNLIMITED
    }

    // Resolve active FPS index
    int resolvedFpsIdx = 0;
    bool matchedFps = false;
    for (size_t i = 0; i < g_fpsChoiceCount; ++i) {
        if (g_fpsChoices[i].storedMaxFps == currentMaxFps) {
            resolvedFpsIdx = static_cast<int>(i);
            matchedFps = true;
            break;
        }
    }
    if (!matchedFps && currentMaxFps > 0) {
        for (size_t i = 0; i < g_fpsChoiceCount; ++i) {
            if (g_fpsChoices[i].displayHz == currentMaxFps) {
                resolvedFpsIdx = static_cast<int>(i);
                break;
            }
        }
    }
    g_stagedDisplay.fpsIndex = resolvedFpsIdx;
    g_stagedDisplay.maxFps = currentMaxFps;

    // Anti-Aliasing choices: < None | FXAA | SMAA | SMAA T2x > (+ preserve FxaaLow / FxaaMedium if set in INI)
    g_aaChoiceCount = 0;
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::None, "ID_RU_AA_NONE"};
    if (currentAa == AntiAliasingMode::FxaaLow) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::FxaaLow, "ID_RU_AA_FXAA_LOW"};
    } else if (currentAa == AntiAliasingMode::FxaaMedium) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::FxaaMedium, "ID_RU_AA_FXAA_MED"};
    }
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::FXAA, "ID_RU_AA_FXAA"};
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::SMAA, "ID_RU_AA_SMAA"};
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::SmaaT2x, "ID_RU_AA_SMAA_T2X"};

    int resolvedAaIdx = static_cast<int>(g_aaChoiceCount - 1);
    for (size_t i = 0; i < g_aaChoiceCount; ++i) {
        if (g_aaChoices[i].mode == currentAa) {
            resolvedAaIdx = static_cast<int>(i);
            break;
        }
    }
    g_stagedDisplay.antiAliasing = currentAa;
    g_stagedDisplay.aaIndex = resolvedAaIdx;
}

bool TryFindCustomSelectorKindSeh(const void* ifaceEntity, CustomSelectorKind& outKind) noexcept {
    if (!ifaceEntity) {
        return false;
    }
    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, dataPtr) || !IsPlausibleAddr(dataPtr)) {
        return false;
    }
    AcquireSRWLockShared(&g_uiLock);
    for (size_t i = 0; i < kSelectorKindCount; ++i) {
        if (g_selectorIfaceDataPtrs[i] == reinterpret_cast<const void*>(dataPtr)) {
            outKind = static_cast<CustomSelectorKind>(i);
            ReleaseSRWLockShared(&g_uiLock);
            return true;
        }
    }
    ReleaseSRWLockShared(&g_uiLock);

    const char* sid = nullptr;
    if (!SafeReadCStr(dataPtr + 0x18, sid) || !sid) {
        return false;
    }
    if (std::strcmp(sid, "ID_RU_IMPULSE_TRIGGERS") == 0) {
        outKind = CustomSelectorKind::ImpulseTriggers;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_SKIP_INTRO") == 0) {
        outKind = CustomSelectorKind::SkipIntro;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_SP_PAUSE") == 0) {
        outKind = CustomSelectorKind::SinglePlayerPause;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_PHOTO_MODE_ENABLE") == 0) {
        outKind = CustomSelectorKind::PhotoModeEnable;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_PHOTO_MODE_BUTTON") == 0) {
        outKind = CustomSelectorKind::PhotoModeButton;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_PHOTO_MODE_CAPTURE_RES") == 0) {
        outKind = CustomSelectorKind::PhotoModeCaptureScale;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_PHOTO_MODE_CROP_GUIDE") == 0) {
        outKind = CustomSelectorKind::PhotoModeCropToGuide;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_WINDOW_MODE") == 0) {
        outKind = CustomSelectorKind::WindowMode;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_VSYNC") == 0) {
        outKind = CustomSelectorKind::VSync;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_LIMIT_FPS") == 0) {
        outKind = CustomSelectorKind::LimitFps;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_ANTIALIASING") == 0) {
        outKind = CustomSelectorKind::AntiAliasing;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_GRAPHICS_PRESET") == 0) {
        outKind = CustomSelectorKind::GraphicsPreset;
        return true;
    }
    if (std::strcmp(sid, "ID_MENU_CONTENT_AUDIO_SPEAKERS") == 0) {
        outKind = CustomSelectorKind::AudioSpeakers;
        return true;
    }
    return false;
}

void RegisterEnumSelectorBinding(const void* listIfaceData, const void* optionAsset) noexcept {
    if (!listIfaceData || !optionAsset) {
        return;
    }
    AcquireSRWLockExclusive(&g_uiLock);
    for (size_t i = 0; i < g_enumSelectorBindingCount; ++i) {
        if (g_enumSelectorBindings[i].listIfaceData == listIfaceData) {
            g_enumSelectorBindings[i].optionAsset = optionAsset;
            ReleaseSRWLockExclusive(&g_uiLock);
            return;
        }
    }
    if (g_enumSelectorBindingCount < kMaxEnumSelectorBindings) {
        g_enumSelectorBindings[g_enumSelectorBindingCount++] = {listIfaceData, optionAsset};
    } else {
        for (size_t i = 1; i < kMaxEnumSelectorBindings; ++i) {
            g_enumSelectorBindings[i - 1] = g_enumSelectorBindings[i];
        }
        g_enumSelectorBindings[kMaxEnumSelectorBindings - 1] = {listIfaceData, optionAsset};
    }
    ReleaseSRWLockExclusive(&g_uiLock);
}

const void* ResolveProfileEnumAssetByLabelSid(const char* sid) noexcept {
    if (!sid) {
        return nullptr;
    }
    struct KnownEnumRow {
        const char* labelSid;
        int categoryIndex;
        const char* uniqueId;
    };
    constexpr KnownEnumRow kKnownRows[] = {
        {"ID_MENU_CONTENT_SETTINGS_AMBIENT_OCCLUSION",  1, "AmbientOcclusion"},
        {"ID_MENU_CONTENT_SETTINGS_SHADOW_QUALITY",     1, "ShadowQuality"},
        {"ID_MENU_CONTENT_SETTINGS_REFLECTION_QUALITY", 1, "ReflectionQuality"},
        {"ID_MENU_CONTENT_SETTINGS_EFFECTS_QUALITY",    1, "EffectsQuality"},
        {"ID_RU_TEXTURE_QUALITY",                       1, "TextureQuality"},
        {"ID_RU_MESH_QUALITY",                          1, "MeshQuality"},
        {"ID_RU_TERRAIN_QUALITY",                       1, "TerrainQuality"},
        {"ID_RU_UNDERGROWTH_QUALITY",                   1, "UndergrowthQuality"},
    };
    for (const auto& row : kKnownRows) {
        if (std::strcmp(sid, row.labelSid) == 0) {
            return FindProfileOptionDataSeh(row.categoryIndex, row.uniqueId);
        }
    }
    return nullptr;
}

bool TryEvalProfileEnumBoundsSeh(const void* ifaceEntity, bool& outCanPrev, bool& outCanNext) noexcept {
    if (!ifaceEntity) {
        return false;
    }
    uintptr_t ifaceData = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, ifaceData) || !IsPlausibleAddr(ifaceData)) {
        return false;
    }

    const void* optAsset = nullptr;
    AcquireSRWLockShared(&g_uiLock);
    for (size_t i = 0; i < g_enumSelectorBindingCount; ++i) {
        if (g_enumSelectorBindings[i].listIfaceData == reinterpret_cast<const void*>(ifaceData)) {
            optAsset = g_enumSelectorBindings[i].optionAsset;
            break;
        }
    }
    ReleaseSRWLockShared(&g_uiLock);

    if (!optAsset) {
        const char* labelSid = nullptr;
        if (SafeReadCStr(ifaceData + 0x18, labelSid) && labelSid) {
            optAsset = ResolveProfileEnumAssetByLabelSid(labelSid);
            if (optAsset) {
                RegisterEnumSelectorBinding(reinterpret_cast<const void*>(ifaceData), optAsset);
            }
        }
    }
    if (!optAsset) {
        return false;
    }

    const auto optAddr = reinterpret_cast<uintptr_t>(optAsset);
    int32_t catIdx = -1;
    const char* uniqueId = nullptr;
    const ProfileOptionDataEnumItem* items = nullptr;
    const size_t itemCount = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, items);
    if (!SafeReadI32(optAddr + 0x20, catIdx) || catIdx < 0 ||
        !SafeReadCStr(optAddr + 0x18, uniqueId) || !uniqueId || itemCount == 0) {
        return false;
    }

    const int32_t curIdx = GetProfileEnumIndexSeh(catIdx, uniqueId, 0);
    outCanPrev = (curIdx > 0);
    outCanNext = (itemCount > 1) && (curIdx >= 0) && (static_cast<size_t>(curIdx + 1) < itemCount);
    return true;
}

bool IsScreenResSelectorIfaceSeh(const void* ifaceEntity) noexcept {
    if (!ifaceEntity) {
        return false;
    }
    uintptr_t ifaceData = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, ifaceData) || !IsPlausibleAddr(ifaceData)) {
        return false;
    }
    if (reinterpret_cast<const void*>(ifaceData) == g_screenResIfaceData.load(std::memory_order_acquire)) {
        return true;
    }
    const char* labelSid = nullptr;
    return SafeReadCStr(ifaceData + 0x18, labelSid) && labelSid &&
           std::strcmp(labelSid, "ID_MENU_CONTENT_SETTINGS_SCREEN_RESOLUTION") == 0;
}

bool TryEvalResolutionBoundsSeh(const void* ifaceEntity, bool& outCanPrev, bool& outCanNext) noexcept {
    if (!IsScreenResSelectorIfaceSeh(ifaceEntity)) {
        return false;
    }

    void* resEnt = g_activeResolutionEntity.load(std::memory_order_acquire);
    const auto resAddr = reinterpret_cast<uintptr_t>(resEnt);
    uintptr_t resVft = 0;
    int32_t curIdx = 0;
    uint32_t modeCount = 0;
    if (!IsPlausibleAddr(resAddr) ||
        !SafeReadPtr(resAddr, resVft) || resVft != kVtableProfileOptionEntityRes ||
        !SafeReadI32(resAddr + 0x44, curIdx) ||
        !GetResolutionModeCountSeh(modeCount)) {
        return false;
    }

    outCanPrev = (curIdx > 0);
    outCanNext = (modeCount > 0) && ((curIdx + 1) < static_cast<int32_t>(modeCount));
    return true;
}

bool IsCustomResScaleSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    if (outIfaceData) {
        *outIfaceData = 0;
    }
    if (!sliderWidget) {
        return false;
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(sliderWidget);
    uintptr_t vft = 0;
    uintptr_t ifaceAddr = 0;
    uintptr_t ifaceData = 0;
    if (!SafeReadPtr(wAddr, vft) || vft != kVtableSliderWidget ||
        !SafeReadPtr(wAddr + 0x1D8, ifaceAddr) || !IsPlausibleAddr(ifaceAddr) ||
        !SafeReadPtr(ifaceAddr + 0x28, ifaceData) || !IsPlausibleAddr(ifaceData)) {
        return false;
    }
    const void* cachedIfaceData = g_resScaleIfaceData.load(std::memory_order_acquire);
    if (cachedIfaceData != nullptr && reinterpret_cast<const void*>(ifaceData) == cachedIfaceData) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    const char* sid = nullptr;
    if (SafeReadCStr(ifaceData + 0x18, sid) && sid && std::strcmp(sid, "ID_RU_RESOLUTION_SCALE") == 0) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    return false;
}

void SyncResScaleSliderWidgetVisuals(void* sliderWidget, int scalePercent) noexcept {
    uintptr_t liveIfaceData = 0;
    if (!IsCustomResScaleSliderWidgetSeh(sliderWidget, &liveIfaceData)) {
        return;
    }
    const float norm = ScalePercentToNormalized(scalePercent);
    if (liveIfaceData != 0) {
        WriteFieldSafe<float>(liveIfaceData + 0x30, norm);
    }
    if (void* cached = g_resScaleIfaceData.load(std::memory_order_acquire);
        cached != nullptr && reinterpret_cast<uintptr_t>(cached) != liveIfaceData) {
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(cached) + 0x30, norm);
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(sliderWidget);
    WritePropertyWriterFloatSeh(wAddr + 0x1C8, norm);
}

bool IsCustomMasterVolSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    if (outIfaceData) {
        *outIfaceData = 0;
    }
    if (!sliderWidget) {
        return false;
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(sliderWidget);
    uintptr_t vft = 0;
    uintptr_t ifaceAddr = 0;
    uintptr_t ifaceData = 0;
    if (!SafeReadPtr(wAddr, vft) || vft != kVtableSliderWidget ||
        !SafeReadPtr(wAddr + 0x1D8, ifaceAddr) || !IsPlausibleAddr(ifaceAddr) ||
        !SafeReadPtr(ifaceAddr + 0x28, ifaceData) || !IsPlausibleAddr(ifaceData)) {
        return false;
    }
    const void* cachedIfaceData = g_masterVolIfaceData.load(std::memory_order_acquire);
    if (cachedIfaceData != nullptr && reinterpret_cast<const void*>(ifaceData) == cachedIfaceData) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    const char* sid = nullptr;
    if (SafeReadCStr(ifaceData + 0x18, sid) && sid &&
        std::strcmp(sid, "ID_MENU_CONTENT_AUDIO_MASTERVOL") == 0) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    return false;
}

void SyncMasterVolSliderWidgetVisuals(void* sliderWidget, int volPercent) noexcept {
    uintptr_t liveIfaceData = 0;
    if (!IsCustomMasterVolSliderWidgetSeh(sliderWidget, &liveIfaceData)) {
        return;
    }
    const float norm = MasterVolumeToSliderNorm(volPercent);
    if (liveIfaceData != 0) {
        WriteFieldSafe<float>(liveIfaceData + 0x30, norm);
    }
    if (void* cached = g_masterVolIfaceData.load(std::memory_order_acquire);
        cached != nullptr && reinterpret_cast<uintptr_t>(cached) != liveIfaceData) {
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(cached) + 0x30, norm);
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(sliderWidget);
    WritePropertyWriterFloatSeh(wAddr + 0x1C8, norm);
}

void RegisterWidgetSlotLocked(
    std::array<void*, kMaxTrackedWidgetSlots>& slots,
    void* widget,
    uintptr_t expectedVft) noexcept {
    if (!widget) {
        return;
    }
    for (void* existing : slots) {
        if (existing == widget) {
            return;
        }
    }
    for (void*& slot : slots) {
        if (!slot) {
            slot = widget;
            return;
        }
        uintptr_t vft = 0;
        if (!SafeReadPtr(reinterpret_cast<uintptr_t>(slot), vft) || vft != expectedVft) {
            slot = widget;
            return;
        }
    }
    for (size_t i = 1; i < kMaxTrackedWidgetSlots; ++i) {
        slots[i - 1] = slots[i];
    }
    slots[kMaxTrackedWidgetSlots - 1] = widget;
}

template <size_t N>
void RegisterEntitySlotLocked(
    std::array<void*, N>& slots,
    void* entity,
    uintptr_t expectedVft) noexcept {
    if (!entity) {
        return;
    }
    for (void* existing : slots) {
        if (existing == entity) {
            return;
        }
    }
    for (void*& slot : slots) {
        if (!slot) {
            slot = entity;
            return;
        }
        uintptr_t vft = 0;
        if (!SafeReadPtr(reinterpret_cast<uintptr_t>(slot), vft) || vft != expectedVft) {
            slot = entity;
            return;
        }
    }
    for (size_t i = 1; i < N; ++i) {
        slots[i - 1] = slots[i];
    }
    slots[N - 1] = entity;
}

void InvokeSelectorArrowsRefreshSeh(void* widget) noexcept {
    if (!widget) {
        return;
    }
    __try {
        const auto syncArrowsFn = reinterpret_cast<FnWidgetAction>(kAddrSelectorRefreshArrows);
        syncArrowsFn(widget);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void InvokeProfileEntitySyncSeh(void* entity, uintptr_t syncFnAddr) noexcept {
    if (!entity || syncFnAddr == 0) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnWidgetAction>(syncFnAddr);
        fn(entity);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void InvokeSelectorWidgetRefreshSeh(void* widget) noexcept {
    __try {
        const auto syncTextFn = reinterpret_cast<FnWidgetAction>(kAddrSelectorSyncValueText);
        const auto syncArrowsFn = reinterpret_cast<FnWidgetAction>(kAddrSelectorRefreshArrows);
        syncTextFn(widget);
        syncArrowsFn(widget);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
}

void RefreshTrackedSelectorWidgetSeh(CustomSelectorKind kind) noexcept {
    const size_t idx = static_cast<size_t>(kind);
    std::array<void*, kMaxTrackedWidgetSlots> widgets{};
    AcquireSRWLockShared(&g_uiLock);
    widgets = g_activeSelectorWidgets[idx];
    ReleaseSRWLockShared(&g_uiLock);

    for (void* widget : widgets) {
        if (!widget) {
            continue;
        }
        uintptr_t vft = 0;
        uintptr_t ifaceAddr = 0;
        const auto wAddr = reinterpret_cast<uintptr_t>(widget);
        if (!SafeReadPtr(wAddr, vft) || vft != kVtableSelectorWidget ||
            !SafeReadPtr(wAddr + 0x1C8, ifaceAddr) || !IsPlausibleAddr(ifaceAddr)) {
            continue;
        }
        CustomSelectorKind liveKind{};
        if (!TryFindCustomSelectorKindSeh(reinterpret_cast<const void*>(ifaceAddr), liveKind) || liveKind != kind) {
            continue;
        }
        InvokeSelectorWidgetRefreshSeh(widget);
    }
}

// Returns 0 = Low, 1 = Medium, 2 = High, 3 = Ultra, 4 = Custom.
// Matches Frostbite DefaultValues.lua general quality tiers + Rivals Unleashed AA defaults.
int DetectCurrentGraphicsPreset() noexcept {
    AntiAliasingMode curAa = AntiAliasingMode::SMAA;
    AcquireSRWLockShared(&g_uiLock);
    curAa = g_stagedDisplay.antiAliasing;
    ReleaseSRWLockShared(&g_uiLock);

    const int32_t tex    = GetProfileEnumIndexSeh(1, "TextureQuality", 3);
    const int32_t mesh   = GetProfileEnumIndexSeh(1, "MeshQuality", 3);
    const int32_t shadow = GetProfileEnumIndexSeh(1, "ShadowQuality", 3);
    const int32_t refl   = GetProfileEnumIndexSeh(1, "ReflectionQuality", 3);
    const int32_t fx     = GetProfileEnumIndexSeh(1, "EffectsQuality", 3);
    const int32_t terr   = GetProfileEnumIndexSeh(1, "TerrainQuality", 3);
    const int32_t under  = GetProfileEnumIndexSeh(1, "UndergrowthQuality", 3);
    const int32_t ao     = GetProfileEnumIndexSeh(1, "AmbientOcclusion", 2);
    const bool headlight = GetRenderProfileBoolSeh("HeadlightShadowsEnabled", true);
    const bool mblur     = GetRenderProfileBoolSeh("MotionBlurEnabled", true);

    if (tex != mesh || tex != shadow || tex != refl || tex != fx || tex != terr || tex != under) {
        return 4;
    }

    switch (tex) {
    case 0: // Low
        if (curAa == AntiAliasingMode::None && ao == 0 && !headlight && !mblur) {
            return 0;
        }
        break;
    case 1: // Medium
        if ((curAa == AntiAliasingMode::FXAA || curAa == AntiAliasingMode::FxaaMedium) &&
            ao == 1 && !headlight && !mblur) {
            return 1;
        }
        break;
    case 2: // High
        if (curAa == AntiAliasingMode::FXAA && ao == 2 && headlight && mblur) {
            return 2;
        }
        break;
    case 3: // Ultra
        if (curAa == AntiAliasingMode::SMAA && ao == 2 && headlight && mblur) {
            return 3;
        }
        break;
    default:
        break;
    }
    return 4;
}

void ApplyGraphicsPreset(int presetIdx) noexcept {
    const int clampedPreset = std::clamp(presetIdx, 0, 3);
    const AntiAliasingMode targetAa =
        (clampedPreset == 0) ? AntiAliasingMode::None
      : (clampedPreset == 3) ? AntiAliasingMode::SMAA
                             : AntiAliasingMode::FXAA;
    const int32_t targetQuality = static_cast<int32_t>(clampedPreset);
    const int32_t targetAo      = (clampedPreset == 0) ? 0 : (clampedPreset == 1 ? 1 : 2);
    const bool targetHeadlights = (clampedPreset >= 2);
    const bool targetMotionBlur = (clampedPreset >= 2);

    g_applyingGraphicsPreset.store(true, std::memory_order_release);

    std::array<void*, kMaxTrackedRenderEntities> enumEntities{};
    std::array<void*, kMaxTrackedRenderBoolEntities> boolEntities{};
    AcquireSRWLockExclusive(&g_uiLock);
    g_stagedDisplay.antiAliasing = targetAa;
    for (size_t i = 0; i < g_aaChoiceCount; ++i) {
        if (g_aaChoices[i].mode == targetAa) {
            g_stagedDisplay.aaIndex = static_cast<int>(i);
            break;
        }
    }
    enumEntities = g_activeRenderEnumEntities;
    boolEntities = g_activeRenderBoolEntities;
    ReleaseSRWLockExclusive(&g_uiLock);

    constexpr const char* kQualityEnumIds[] = {
        "TextureQuality",
        "MeshQuality",
        "ShadowQuality",
        "ReflectionQuality",
        "EffectsQuality",
        "TerrainQuality",
        "UndergrowthQuality",
    };
    for (const char* uid : kQualityEnumIds) {
        SetProfileEnumIndexSeh(1, uid, targetQuality);
    }
    SetProfileEnumIndexSeh(1, "AmbientOcclusion", targetAo);
    SetRenderProfileBoolSeh("HeadlightShadowsEnabled", targetHeadlights);
    SetRenderProfileBoolSeh("MotionBlurEnabled", targetMotionBlur);

    // Sync all live GstRender enum & quality bool UI entities so row labels and < > arrows update immediately.
    for (void* ent : enumEntities) {
        const auto entAddr = reinterpret_cast<uintptr_t>(ent);
        uintptr_t vft = 0;
        uintptr_t entData = 0;
        uintptr_t optAddr = 0;
        int32_t cat = -1;
        if (IsPlausibleAddr(entAddr) &&
            SafeReadPtr(entAddr, vft) && vft == kVtableProfileOptionEntityEnum &&
            SafeReadPtr(entAddr + 0x28, entData) && IsPlausibleAddr(entData) &&
            SafeReadPtr(entData + 0x18, optAddr) && IsPlausibleAddr(optAddr) &&
            SafeReadI32(optAddr + 0x20, cat) && cat == 1) {
            InvokeProfileEntitySyncSeh(ent, kAddrProfileOptionEnumSyncOut);
        }
    }
    for (void* ent : boolEntities) {
        const auto entAddr = reinterpret_cast<uintptr_t>(ent);
        uintptr_t vft = 0;
        uintptr_t entData = 0;
        uintptr_t optAddr = 0;
        int32_t cat = -1;
        const char* uid = nullptr;
        if (IsPlausibleAddr(entAddr) &&
            SafeReadPtr(entAddr, vft) && vft == kVtableProfileOptionEntityBool &&
            SafeReadPtr(entAddr + 0x28, entData) && IsPlausibleAddr(entData) &&
            SafeReadPtr(entData + 0x18, optAddr) && IsPlausibleAddr(optAddr) &&
            SafeReadI32(optAddr + 0x20, cat) && cat == 1 &&
            SafeReadCStr(optAddr + 0x18, uid) && uid &&
            (std::strcmp(uid, "HeadlightShadowsEnabled") == 0 || std::strcmp(uid, "MotionBlurEnabled") == 0)) {
            InvokeProfileEntitySyncSeh(ent, kAddrProfileOptionBoolSyncOut);
        }
    }

    g_applyingGraphicsPreset.store(false, std::memory_order_release);

    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiAliasing);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
}

void RefreshTrackedScreenResArrowsSeh() noexcept {
    std::array<void*, kMaxTrackedWidgetSlots> widgets{};
    AcquireSRWLockShared(&g_uiLock);
    widgets = g_activeScreenResWidgets;
    ReleaseSRWLockShared(&g_uiLock);

    for (void* widget : widgets) {
        if (!widget) {
            continue;
        }
        uintptr_t vft = 0;
        uintptr_t ifaceAddr = 0;
        const auto wAddr = reinterpret_cast<uintptr_t>(widget);
        if (!SafeReadPtr(wAddr, vft) || vft != kVtableSelectorWidget ||
            !SafeReadPtr(wAddr + 0x1C8, ifaceAddr) || !IsPlausibleAddr(ifaceAddr)) {
            continue;
        }
        if (IsScreenResSelectorIfaceSeh(reinterpret_cast<const void*>(ifaceAddr))) {
            InvokeSelectorArrowsRefreshSeh(widget);
        }
    }
}

void RefreshAllDisplayCustomWidgets() noexcept {
    RefreshTrackedScreenResArrowsSeh();
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::WindowMode);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::VSync);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::LimitFps);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiAliasing);

    std::array<void*, kMaxTrackedWidgetSlots> sliderWidgets{};
    int scale = 100;
    AcquireSRWLockShared(&g_uiLock);
    sliderWidgets = g_activeResScaleSliderWidgets;
    scale = g_stagedDisplay.resolutionScale;
    ReleaseSRWLockShared(&g_uiLock);

    for (void* sliderWidget : sliderWidgets) {
        if (sliderWidget) {
            SyncResScaleSliderWidgetVisuals(sliderWidget, scale);
        }
    }
}

void SyncStagedStateFromLiveConfig() noexcept {
    const Config cfg = Config::Get();
    const double refreshHz = engine::GetPrimaryDisplayRefreshHz();
    const bool liveVsync = (cfg.vsync >= 0) ? (cfg.vsync != 0) : GetRenderProfileBoolSeh("VSyncEnabled", true);
    const int clampedScale = ClampResolutionScaleStep(cfg.resolutionScale);

    AcquireSRWLockExclusive(&g_uiLock);
    g_stagedDisplay.windowMode = cfg.windowMode;
    g_stagedDisplay.vsyncOn = liveVsync;
    g_stagedDisplay.configVsync = cfg.vsync;
    g_stagedDisplay.resolutionScale = clampedScale;
    g_stagedDisplay.hbaoFull = cfg.hbaoFull;
    RebuildDisplayChoiceTablesLocked(cfg.maxFps, cfg.antiAliasing, refreshHz);
    g_snapshotDisplay = g_stagedDisplay;
    ReleaseSRWLockExclusive(&g_uiLock);

    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(clampedScale));
    }
    SyncPhotoModeMenuTabAvailability(cfg.enablePhotoMode);
}

void CommitDisplayStateLive(const StagedDisplayState& state, bool forceWindowApply) noexcept {
    const Config prevCfg = Config::Get();
    const int targetVsync = state.configVsync;
    const bool windowOrVsyncChanged =
        (prevCfg.windowMode != state.windowMode) || (prevCfg.vsync != targetVsync);

    Config cfg = prevCfg;
    cfg.windowMode = state.windowMode;
    cfg.vsync = targetVsync;
    cfg.maxFps = state.maxFps;
    cfg.resolutionScale = ClampResolutionScaleStep(state.resolutionScale);
    cfg.antiAliasing = state.antiAliasing;
    cfg.hbaoFull = state.hbaoFull;
    Config::Update(cfg);

    SetRenderProfileBoolSeh("FullscreenEnabled", state.windowMode == WindowMode::Fullscreen);
    SetRenderProfileBoolSeh("VSyncEnabled", state.vsyncOn);

    engine::RequestImmediateSettingsSync();
    if (forceWindowApply || windowOrVsyncChanged) {
        display::ApplyWindowAndVSyncConfig();
    }
}

int GetCustomSelectorIndexAndCount(CustomSelectorKind kind, int& outCount) noexcept {
    if (kind == CustomSelectorKind::ImpulseTriggers) {
        outCount = 2;
        return Config::Get().enableImpulseTriggers ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
    }
    if (kind == CustomSelectorKind::SkipIntro) {
        outCount = 2;
        return Config::Get().skipIntro ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
    }
    if (kind == CustomSelectorKind::SinglePlayerPause) {
        outCount = 2;
        return Config::IsSinglePlayerPauseEnabled() ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
    }
    if (kind == CustomSelectorKind::PhotoModeEnable) {
        outCount = 2;
        return Config::Get().enablePhotoMode ? 0 : 1; // 0 = "On", 1 = "Off"
    }
    if (kind == CustomSelectorKind::PhotoModeButton) {
        outCount = 3; // 0 = L3, 1 = R3 (NFS 2015), 2 = Off
        return std::clamp(Config::Get().photoModeControllerButton, 0, 2);
    }
    if (kind == CustomSelectorKind::PhotoModeCaptureScale) {
        outCount = 3; // 0 = Render Scale, 1 = 150%, 2 = 200%
        return std::clamp(Config::Get().photoModeCaptureScale, 0, 2);
    }
    if (kind == CustomSelectorKind::PhotoModeCropToGuide) {
        outCount = 2;
        return Config::Get().photoModeCropToGuide ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
    }
    if (kind == CustomSelectorKind::GraphicsPreset) {
        outCount = 4; // 0..3 = Low..Ultra; 4 = Custom (CanPrev = true, CanNext = false)
        return DetectCurrentGraphicsPreset();
    }
    if (kind == CustomSelectorKind::AudioSpeakers) {
        outCount = 4; // 0 = Stereo, 1 = Headphones, 2 = 5.1 Surround, 3 = 7.1 Surround
        return std::clamp(static_cast<int>(Config::Get().speakers), 0, 3);
    }

    AcquireSRWLockShared(&g_uiLock);
    int curIdx = 0;
    switch (kind) {
    case CustomSelectorKind::WindowMode:
        outCount = 3;
        curIdx = std::clamp(static_cast<int>(g_stagedDisplay.windowMode), 0, 2);
        break;
    case CustomSelectorKind::VSync:
        outCount = 2;
        curIdx = g_stagedDisplay.vsyncOn ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
        break;
    case CustomSelectorKind::LimitFps:
        outCount = static_cast<int>(g_fpsChoiceCount);
        curIdx = (outCount > 0) ? std::clamp(g_stagedDisplay.fpsIndex, 0, outCount - 1) : 0;
        break;
    case CustomSelectorKind::AntiAliasing:
        outCount = static_cast<int>(g_aaChoiceCount);
        curIdx = (outCount > 0) ? std::clamp(g_stagedDisplay.aaIndex, 0, outCount - 1) : 0;
        break;
    default:
        outCount = 1;
        curIdx = 0;
        break;
    }
    ReleaseSRWLockShared(&g_uiLock);
    return curIdx;
}

void StepCustomSelectorOption(CustomSelectorKind kind, int delta) noexcept {
    if (kind == CustomSelectorKind::ImpulseTriggers) {
        Config cfg = Config::Get();
        const int curIdx = cfg.enableImpulseTriggers ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        const bool enabled = (nextIdx == 0);
        cfg.enableImpulseTriggers = enabled;
        Config::Update(cfg);
        input::SetImpulseTriggersEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::SkipIntro) {
        Config cfg = Config::Get();
        const int curIdx = cfg.skipIntro ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        const bool enabled = (nextIdx == 0);
        cfg.skipIntro = enabled;
        Config::Update(cfg);
        gameplay::SetSkipIntroEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::SinglePlayerPause) {
        const int curIdx = Config::IsSinglePlayerPauseEnabled() ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        const bool enabled = (nextIdx == 0);
        Config::SetSinglePlayerPauseEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::PhotoModeEnable) {
        Config cfg = Config::Get();
        const int curIdx = cfg.enablePhotoMode ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        cfg.enablePhotoMode = (nextIdx == 0);
        Config::Update(cfg);
        SyncPhotoModeMenuTabAvailability(cfg.enablePhotoMode);
        return;
    }
    if (kind == CustomSelectorKind::PhotoModeButton) {
        Config cfg = Config::Get();
        const int curIdx = std::clamp(cfg.photoModeControllerButton, 0, 2);
        cfg.photoModeControllerButton = std::clamp(curIdx + delta, 0, 2);
        Config::Update(cfg);
        return;
    }
    if (kind == CustomSelectorKind::PhotoModeCaptureScale) {
        Config cfg = Config::Get();
        const int curIdx = std::clamp(cfg.photoModeCaptureScale, 0, 2);
        cfg.photoModeCaptureScale = std::clamp(curIdx + delta, 0, 2);
        Config::Update(cfg);
        return;
    }
    if (kind == CustomSelectorKind::PhotoModeCropToGuide) {
        Config cfg = Config::Get();
        const int curIdx = cfg.photoModeCropToGuide ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        cfg.photoModeCropToGuide = (nextIdx == 0);
        Config::Update(cfg);
        return;
    }
    if (kind == CustomSelectorKind::GraphicsPreset) {
        const int cur = DetectCurrentGraphicsPreset();
        const int target = (delta < 0) ? std::clamp(cur - 1, 0, 3) : std::clamp(cur + 1, 0, 3);
        ApplyGraphicsPreset(target);
        return;
    }
    if (kind == CustomSelectorKind::AudioSpeakers) {
        Config cfg = Config::Get();
        const int curIdx = std::clamp(static_cast<int>(cfg.speakers), 0, 3);
        const int nextIdx = std::clamp(curIdx + delta, 0, 3);
        cfg.speakers = static_cast<AudioSpeakersMode>(nextIdx);
        Config::Update(cfg);
        ApplyAudioSpeakersLiveSeh(cfg.speakers);
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    switch (kind) {
    case CustomSelectorKind::WindowMode: {
        const int cur = std::clamp(static_cast<int>(g_stagedDisplay.windowMode), 0, 2);
        const int nxt = std::clamp(cur + delta, 0, 2);
        g_stagedDisplay.windowMode = static_cast<WindowMode>(nxt);
        break;
    }
    case CustomSelectorKind::VSync: {
        const int cur = g_stagedDisplay.vsyncOn ? 0 : 1;
        const int nxt = std::clamp(cur + delta, 0, 1);
        g_stagedDisplay.vsyncOn = (nxt == 0);
        g_stagedDisplay.configVsync = (nxt == 0) ? 1 : 0;
        break;
    }
    case CustomSelectorKind::LimitFps: {
        if (g_fpsChoiceCount > 0) {
            const int maxIdx = static_cast<int>(g_fpsChoiceCount) - 1;
            const int nxt = std::clamp(g_stagedDisplay.fpsIndex + delta, 0, maxIdx);
            g_stagedDisplay.fpsIndex = nxt;
            g_stagedDisplay.maxFps = g_fpsChoices[static_cast<size_t>(nxt)].storedMaxFps;
        }
        break;
    }
    case CustomSelectorKind::AntiAliasing: {
        if (g_aaChoiceCount > 0) {
            const int maxIdx = static_cast<int>(g_aaChoiceCount) - 1;
            const int nxt = std::clamp(g_stagedDisplay.aaIndex + delta, 0, maxIdx);
            g_stagedDisplay.aaIndex = nxt;
            g_stagedDisplay.antiAliasing = g_aaChoices[static_cast<size_t>(nxt)].mode;
        }
        break;
    }
    default:
        break;
    }
    ReleaseSRWLockExclusive(&g_uiLock);

    if (kind == CustomSelectorKind::AntiAliasing) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    }
}

const char* FormatCustomSelectorValue(CustomSelectorKind kind) noexcept {
    char* outBuf = g_selectorValueBufs[static_cast<size_t>(kind)].data();
    constexpr uint32_t kBufCap = 64U;

    int count = 0;
    const int idx = GetCustomSelectorIndexAndCount(kind, count);

    switch (kind) {
    case CustomSelectorKind::ImpulseTriggers:
    case CustomSelectorKind::SkipIntro:
    case CustomSelectorKind::SinglePlayerPause:
    case CustomSelectorKind::PhotoModeEnable:
    case CustomSelectorKind::PhotoModeCropToGuide:
    case CustomSelectorKind::VSync:
        LocalizeSidToBuffer(
            idx == 0 ? "ID_MENU_CONTENT_SETTINGS_ON" : "ID_MENU_CONTENT_SETTINGS_OFF",
            outBuf,
            kBufCap);
        return outBuf;

    case CustomSelectorKind::PhotoModeButton: {
        const char* sid = "ID_RU_PHOTO_MODE_BTN_L3";
        if (idx == 1) {
            sid = "ID_RU_PHOTO_MODE_BTN_R3";
        } else if (idx == 2) {
            sid = "ID_MENU_CONTENT_SETTINGS_OFF";
        }
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::PhotoModeCaptureScale: {
        const char* sid = "ID_RU_PHOTO_MODE_SCALE_CURRENT";
        if (idx == 1) {
            sid = "ID_RU_PHOTO_MODE_SCALE_150";
        } else if (idx == 2) {
            sid = "ID_RU_PHOTO_MODE_SCALE_200";
        }
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::WindowMode: {
        const char* sid = "ID_RU_WM_BORDERLESS";
        if (idx == 0) {
            sid = "ID_RU_WM_WINDOWED";
        } else if (idx == 2) {
            sid = "ID_RU_WM_FULLSCREEN";
        }
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::LimitFps: {
        FpsChoice choice{};
        AcquireSRWLockShared(&g_uiLock);
        if (g_fpsChoiceCount > 0) {
            choice = g_fpsChoices[static_cast<size_t>(std::clamp(idx, 0, static_cast<int>(g_fpsChoiceCount) - 1))];
        }
        ReleaseSRWLockShared(&g_uiLock);

        if (choice.displayHz <= 0) {
            LocalizeSidToBuffer("ID_RU_FPS_UNLIMITED", outBuf, kBufCap);
        } else {
            std::snprintf(outBuf, kBufCap, "%s", choice.label);
        }
        return outBuf;
    }

    case CustomSelectorKind::AntiAliasing: {
        const char* sid = "ID_RU_AA_SMAA";
        AcquireSRWLockShared(&g_uiLock);
        if (g_aaChoiceCount > 0) {
            sid = g_aaChoices[static_cast<size_t>(std::clamp(idx, 0, static_cast<int>(g_aaChoiceCount) - 1))].stringId;
        }
        ReleaseSRWLockShared(&g_uiLock);
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::GraphicsPreset: {
        const char* sid = "ID_RU_PRESET_CUSTOM";
        switch (idx) {
        case 0: sid = "ID_MENU_CONTENT_SETTINGS_LOW";    break;
        case 1: sid = "ID_MENU_CONTENT_SETTINGS_MEDIUM"; break;
        case 2: sid = "ID_MENU_CONTENT_SETTINGS_HIGH";   break;
        case 3: sid = "ID_MENU_CONTENT_SETTINGS_ULTRA";  break;
        default: break;
        }
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::AudioSpeakers: {
        const char* sid = "ID_RU_AUDIO_STEREO";
        switch (idx) {
        case 0: sid = "ID_RU_AUDIO_STEREO";                break;
        case 1: sid = "ID_MENU_AUDIO_SPEAKERS_HEADPHONES"; break;
        case 2: sid = "ID_RU_AUDIO_SURROUND_51";           break;
        case 3: sid = "ID_RU_AUDIO_SURROUND_71";           break;
        default: break;
        }
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    default:
        outBuf[0] = '\0';
        return outBuf;
    }
}

// ============================================================================
// Hook Detours
// ============================================================================

void __fastcall Hooked_GetStringById(const char* sid, char* outBuf, uint32_t bufSize) {
    if (SafeCopyCustomStringSeh(sid, outBuf, bufSize)) {
        return;
    }
    g_getStringByIdHook->call<void>(sid, outBuf, bufSize);
}

void __fastcall Hooked_LocMgrGetStringVt17(void* self, const char* sid, char* outBuf, uint32_t bufSize) {
    if (SafeCopyCustomStringSeh(sid, outBuf, bufSize)) {
        return;
    }
    g_locMgrVt17Hook->call<void>(self, sid, outBuf, bufSize);
}

void PatchAmbientOcclusionFourthTier(void* aoOptionEnumAsset) noexcept;

void SyncAmbientOcclusionProfileFromConfig() noexcept {
    if (g_aoPromotedToProfile.load(std::memory_order_acquire)) {
        return;
    }
    const int32_t curAo = GetProfileEnumIndexSeh(1, "AmbientOcclusion", -1);
    if (curAo < 0) {
        return;
    }
    if (g_aoPromotedToProfile.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    Config cfg = Config::Get();
    if (curAo == 3) {
        // Legacy PROFILEOPTIONS_profile already saved index 3: adopt into INI config.
        if (!cfg.hbaoFull) {
            cfg.hbaoFull = true;
            Config::Update(cfg);
        }
    } else if (curAo == 2 && cfg.hbaoFull) {
        // Promote stock-safe saved HBAO (2) back to HBAO Full (3) in memory.
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", 3);
    } else if ((curAo == 0 || curAo == 1) && cfg.hbaoFull) {
        // User lowered AO to Off/SSAO in stock; respect it and clear stale HbaoFull flag.
        cfg.hbaoFull = false;
        Config::Update(cfg);
    }
}

bool __fastcall Hooked_ProfileOptionsSaveSettings(void* mgr) {
    const int32_t curAo = GetProfileEnumIndexSeh(1, "AmbientOcclusion", -1);
    const bool wasHbaoFull = (curAo == 3);
    if (wasHbaoFull) {
        Config cfg = Config::Get();
        if (!cfg.hbaoFull) {
            cfg.hbaoFull = true;
            Config::Update(cfg);
        }
        // Clamp to stock-valid HBAO (2) while Frostbite synchronously serializes
        // PROFILEOPTIONS_profile so disabling the mod never crashes stock NFS14.exe.
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", 2);
    } else if (curAo == 0 || curAo == 1 ||
               (curAo == 2 && g_aoPromotedToProfile.load(std::memory_order_acquire))) {
        Config cfg = Config::Get();
        if (cfg.hbaoFull) {
            cfg.hbaoFull = false;
            Config::Update(cfg);
        }
    }

    const bool ok = g_saveSettingsHook->call<bool>(mgr);

    if (wasHbaoFull) {
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", 3);
    }
    (void)Config::Save();
    return ok;
}

void __fastcall Hooked_UpdateMasterPatchParams(float paramXmm0) {
    g_updateMasterPatchHook->call<void>(paramXmm0);
    ApplyAudioSettingsLive();
}

const char* __fastcall Hooked_SelectorListGetValue(void* self) {
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        return FormatCustomSelectorValue(kind);
    }
    return g_selectorGetValueHook->call<const char*>(self);
}

bool __fastcall Hooked_SelectorListCanPrev(void* self) {
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        int count = 0;
        const int idx = GetCustomSelectorIndexAndCount(kind, count);
        return idx > 0;
    }
    bool canPrev = true;
    bool canNext = true;
    if (TryEvalProfileEnumBoundsSeh(self, canPrev, canNext)) {
        return canPrev;
    }
    if (TryEvalResolutionBoundsSeh(self, canPrev, canNext)) {
        return canPrev;
    }
    return g_selectorCanPrevHook->call<bool>(self);
}

bool __fastcall Hooked_SelectorListCanNext(void* self) {
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        int count = 0;
        const int idx = GetCustomSelectorIndexAndCount(kind, count);
        return (count > 1) && (idx + 1 < count);
    }
    bool canPrev = true;
    bool canNext = true;
    if (TryEvalProfileEnumBoundsSeh(self, canPrev, canNext)) {
        return canNext;
    }
    if (TryEvalResolutionBoundsSeh(self, canPrev, canNext)) {
        return canNext;
    }
    return g_selectorCanNextHook->call<bool>(self);
}

bool __fastcall Hooked_SelectorListSelPrev(void* self) {
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        // Original selPrev checks vt[24] (canSelectPrevious) and fires SelectPrevious (0xD15A9D7C),
        // which triggers Obj[15:BoolEntityData].SetTrue (MenuModified = true) in PC SETTINGS.
        const bool moved = g_selectorSelPrevHook->call<bool>(self);
        if (moved) {
            StepCustomSelectorOption(kind, -1);
        }
        return moved;
    }
    return g_selectorSelPrevHook->call<bool>(self);
}

bool __fastcall Hooked_SelectorListSelNext(void* self) {
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        const bool moved = g_selectorSelNextHook->call<bool>(self);
        if (moved) {
            StepCustomSelectorOption(kind, +1);
        }
        return moved;
    }
    return g_selectorSelNextHook->call<bool>(self);
}

void __fastcall Hooked_SelectorIfaceOnPropChanged(void* self, const uint32_t* propIdPtr) {
    uint32_t propId = 0;
    if (propIdPtr) {
        (void)SafeReadU32(reinterpret_cast<uintptr_t>(propIdPtr), propId);
    }

    g_selectorIfaceOnPropChangedHook->call<void>(self, propIdPtr);

    // Vanilla ClientUIMenuSelectorInterfaceEntity::onPropertyChanged updates value text (0x1409F39D0)
    // on Value (0x0D6EF36E) changes without refreshing < > arrow opacity (0x1409F2110).
    if (!self || static_cast<fb::s32>(propId) != kProp_Value) {
        return;
    }
    uintptr_t weakToken = 0;
    uintptr_t rawTarget = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x80, weakToken) || !IsPlausibleAddr(weakToken) ||
        !SafeReadPtr(weakToken, rawTarget) || rawTarget <= 8ULL) {
        return;
    }
    const uintptr_t widgetAddr = rawTarget - 8ULL;
    uintptr_t widgetVft = 0;
    if (SafeReadPtr(widgetAddr, widgetVft) && widgetVft == kVtableSelectorWidget) {
        InvokeSelectorArrowsRefreshSeh(reinterpret_cast<void*>(widgetAddr));
    }
}

void __fastcall Hooked_ProfileOptionBoolSyncOutput(void* self) {
    g_profileOptionBoolSyncOutHook->call<void>(self);

    if (!self) {
        return;
    }
    uintptr_t selfData = 0;
    uintptr_t optPtr = 0;
    int32_t cat = -1;
    const char* uid = nullptr;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleAddr(selfData) &&
        SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleAddr(optPtr) &&
        SafeReadI32(optPtr + 0x20, cat) && cat == 1 &&
        SafeReadCStr(optPtr + 0x18, uid) && uid &&
        (std::strcmp(uid, "HeadlightShadowsEnabled") == 0 || std::strcmp(uid, "MotionBlurEnabled") == 0)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeRenderBoolEntities, self, kVtableProfileOptionEntityBool);
        ReleaseSRWLockExclusive(&g_uiLock);
    }
}

void* __fastcall Hooked_ProfileOptionResCtor(void* self, void* params, const void* data) {
    void* constructed = g_profileOptionResCtorHook->call<void*>(self, params, data);
    if (constructed) {
        g_activeResolutionEntity.store(constructed, std::memory_order_release);
        RefreshTrackedScreenResArrowsSeh();
    }
    return constructed;
}

void __fastcall Hooked_ProfileOptionResOnEvent(void* self, const void* entityEvent) {
    if (self) {
        g_activeResolutionEntity.store(self, std::memory_order_release);
    }
    g_profileOptionResOnEventHook->call<void>(self, entityEvent);
    RefreshTrackedScreenResArrowsSeh();
}

void __fastcall Hooked_ProfileOptionEnumSyncOutput(void* self) {
    if (self) {
        uintptr_t selfData = 0;
        uintptr_t optPtr = 0;
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleAddr(selfData) &&
            SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleAddr(optPtr) &&
            SafeReadI32(optPtr + 0x20, cat) &&
            SafeReadCStr(optPtr + 0x18, uid) && uid) {
            if (cat == 1 && std::strcmp(uid, "AmbientOcclusion") == 0) {
                PatchAmbientOcclusionFourthTier(reinterpret_cast<void*>(optPtr));
            }
            const ProfileOptionDataEnumItem* items = nullptr;
            const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optPtr + 0x28, items);
            if (count > 0) {
                const int32_t curIdx = GetProfileEnumIndexSeh(cat, uid, 0);
                if (curIdx < 0 || static_cast<size_t>(curIdx) >= count) {
                    SetProfileEnumIndexSeh(
                        cat, uid, std::clamp(curIdx, 0, static_cast<int32_t>(count - 1)));
                }
            }
        }
    }

    g_profileOptionEnumSyncOutHook->call<void>(self);

    if (!self) {
        return;
    }
    uintptr_t selfData = 0;
    uintptr_t optPtr = 0;
    int32_t cat = -1;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleAddr(selfData) &&
        SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleAddr(optPtr) &&
        SafeReadI32(optPtr + 0x20, cat) && cat == 1) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeRenderEnumEntities, self, kVtableProfileOptionEntityEnum);
        ReleaseSRWLockExclusive(&g_uiLock);

        if (!g_applyingGraphicsPreset.load(std::memory_order_acquire)) {
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
        }
    }
}

void __fastcall Hooked_SelectorWidgetOnInit(void* widget) {
    g_selectorWidgetOnInitHook->call<void>(widget);
    if (!widget) {
        return;
    }
    uintptr_t ifaceAddr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(widget) + 0x1C8, ifaceAddr) || !IsPlausibleAddr(ifaceAddr)) {
        return;
    }
    if (IsScreenResSelectorIfaceSeh(reinterpret_cast<const void*>(ifaceAddr))) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterWidgetSlotLocked(g_activeScreenResWidgets, widget, kVtableSelectorWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        InvokeSelectorArrowsRefreshSeh(widget);
        return;
    }
    CustomSelectorKind kind{};
    if (!TryFindCustomSelectorKindSeh(reinterpret_cast<const void*>(ifaceAddr), kind)) {
        return;
    }
    AcquireSRWLockExclusive(&g_uiLock);
    RegisterWidgetSlotLocked(
        g_activeSelectorWidgets[static_cast<size_t>(kind)], widget, kVtableSelectorWidget);
    ReleaseSRWLockExclusive(&g_uiLock);

    RefreshTrackedSelectorWidgetSeh(kind);
}

void __fastcall Hooked_SliderWidgetOnInit(void* widget) {
    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        int scale = 100;
        AcquireSRWLockShared(&g_uiLock);
        scale = g_stagedDisplay.resolutionScale;
        ReleaseSRWLockShared(&g_uiLock);
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(scale));
    }
    if (void* masterIface = g_masterVolIfaceData.load(std::memory_order_acquire); masterIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(masterIface) + 0x30,
            MasterVolumeToSliderNorm(Config::Get().masterVolume));
    }

    g_sliderWidgetOnInitHook->call<void>(widget);

    if (IsCustomMasterVolSliderWidgetSeh(widget)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterWidgetSlotLocked(g_activeMasterVolSliderWidgets, widget, kVtableSliderWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncMasterVolSliderWidgetVisuals(widget, Config::Get().masterVolume);
        return;
    }

    if (!IsCustomResScaleSliderWidgetSeh(widget)) {
        return;
    }

    int scale = 100;
    AcquireSRWLockExclusive(&g_uiLock);
    RegisterWidgetSlotLocked(g_activeResScaleSliderWidgets, widget, kVtableSliderWidget);
    scale = g_stagedDisplay.resolutionScale;
    ReleaseSRWLockExclusive(&g_uiLock);

    SyncResScaleSliderWidgetVisuals(widget, scale);
}

bool __fastcall Hooked_SliderWidgetOnInput(void* widget, int action) {
    const bool isMasterVol = IsCustomMasterVolSliderWidgetSeh(widget);
    const bool isResScale  = !isMasterVol && IsCustomResScaleSliderWidgetSeh(widget);
    if (!isMasterVol && !isResScale) {
        return g_sliderWidgetOnInputHook->call<bool>(widget, action);
    }

    uintptr_t widgetData = 0;
    uintptr_t ifaceAddr  = 0;
    int32_t incAction    = 3;
    int32_t decAction    = 2;
    const auto wAddr = reinterpret_cast<uintptr_t>(widget);
    if (SafeReadPtr(wAddr + 0x28, widgetData) && IsPlausibleAddr(widgetData)) {
        (void)SafeReadI32(widgetData + 0xC0, incAction);
        (void)SafeReadI32(widgetData + 0xC4, decAction);
    }
    (void)SafeReadPtr(wAddr + 0x1D8, ifaceAddr);

    if (action != decAction && action != incAction) {
        return false;
    }

    if (isMasterVol) {
        Config cfg = Config::Get();
        const int curVol = std::clamp(cfg.masterVolume, 0, 100);
        int newVol = curVol;
        if (action == decAction) {
            if (curVol > 0) {
                newVol = std::max(0, ((curVol - 1) / 5) * 5);
            }
        } else if (action == incAction) {
            if (curVol < 100) {
                newVol = std::min(100, ((curVol + 5) / 5) * 5);
            }
        }
        if (newVol != curVol) {
            cfg.masterVolume = newVol;
            Config::Update(cfg);
            ApplyMasterVolumeLiveSeh(newVol);
            SyncMasterVolSliderWidgetVisuals(widget, newVol);
        }
        return true;
    }

    int curScale = 100;
    AcquireSRWLockShared(&g_uiLock);
    curScale = g_stagedDisplay.resolutionScale;
    ReleaseSRWLockShared(&g_uiLock);

    int newScale = curScale;
    uint32_t firedEventId = 0;
    if (action == decAction) {
        if (curScale > 50) {
            newScale = std::max(50, ((curScale - 1) / 5) * 5);
            firedEventId = static_cast<uint32_t>(kEvent_SliderDecrease);
        }
    } else if (action == incAction) {
        if (curScale < 150) {
            newScale = std::min(150, ((curScale + 5) / 5) * 5);
            firedEventId = static_cast<uint32_t>(kEvent_SliderIncrease);
        }
    }

    if (newScale != curScale) {
        AcquireSRWLockExclusive(&g_uiLock);
        g_stagedDisplay.resolutionScale = newScale;
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncResScaleSliderWidgetVisuals(widget, newScale);
        if (IsPlausibleAddr(ifaceAddr) && firedEventId != 0) {
            FireEntityEventOnSelfSeh(reinterpret_cast<void*>(ifaceAddr), firedEventId);
        }
    }
    return true;
}

void __fastcall Hooked_ProfileOptionBoolOnEvent(void* self, const void* entityEvent) {
    uintptr_t selfData = 0;
    uint32_t rawEventId = 0;
    if (self && entityEvent) {
        (void)SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData);
        (void)SafeReadU32(reinterpret_cast<uintptr_t>(entityEvent) + 0x08, rawEventId);
    }

    g_profileOptionBoolOnEventHook->call<void>(self, entityEvent);

    if (selfData == 0 || rawEventId == 0) {
        return;
    }
    const auto evId = static_cast<fb::s32>(rawEventId);
    uintptr_t optPtr = 0;
    (void)SafeReadPtr(selfData + 0x18, optPtr);

    // 1. GAME Settings Reset to Default (anchored on Gameplay Bool option across all compartments)
    const void* gpAnchorData = g_gameplayAnchorBoolData.load(std::memory_order_acquire);
    const void* gpAnchorOpt  = g_gameplayAnchorOptionAsset.load(std::memory_order_acquire);
    const bool isGameplayAnchor =
        (gpAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == gpAnchorData) ||
        (gpAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == gpAnchorOpt);
    if (isGameplayAnchor) {
        if (evId == kEvent_RestoreDefault) {
            const Config shipped = Config::GetShippedDefaults();
            Config cfg = Config::Get();
            cfg.enableImpulseTriggers = shipped.enableImpulseTriggers;
            cfg.skipIntro = shipped.skipIntro;
            cfg.singlePlayerPause = shipped.singlePlayerPause;
            cfg.enablePhotoMode = shipped.enablePhotoMode;
            cfg.photoModeControllerButton = shipped.photoModeControllerButton;
            cfg.photoModeCaptureScale = shipped.photoModeCaptureScale;
            cfg.photoModeCropToGuide = shipped.photoModeCropToGuide;
            Config::Update(cfg);

            input::SetImpulseTriggersEnabled(shipped.enableImpulseTriggers);
            gameplay::SetSkipIntroEnabled(shipped.skipIntro);

            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::ImpulseTriggers);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SkipIntro);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SinglePlayerPause);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::PhotoModeEnable);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::PhotoModeButton);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::PhotoModeCaptureScale);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::PhotoModeCropToGuide);
        }
        return;
    }

    // 1b. AUDIO Settings Reset to Default (anchored on Obj[56] VoipEnabled across all compartments)
    const void* auAnchorData = g_audioAnchorBoolData.load(std::memory_order_acquire);
    const void* auAnchorOpt  = g_audioAnchorOptionAsset.load(std::memory_order_acquire);
    bool isAudioAnchor =
        (auAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == auAnchorData) ||
        (auAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == auAnchorOpt);
    if (!isAudioAnchor && IsPlausibleAddr(optPtr)) {
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadI32(optPtr + 0x20, cat) && cat == 0 &&
            SafeReadCStr(optPtr + 0x18, uid) && uid && std::strcmp(uid, "VoipEnabled") == 0) {
            isAudioAnchor = true;
        }
    }
    if (isAudioAnchor) {
        if (evId == kEvent_RestoreDefault) {
            const Config shipped = Config::GetShippedDefaults();
            Config cfg = Config::Get();
            cfg.masterVolume = shipped.masterVolume;
            cfg.speakers = shipped.speakers;
            Config::Update(cfg);

            ApplyMasterVolumeLiveSeh(shipped.masterVolume);
            ApplyAudioSpeakersLiveSeh(shipped.speakers);

            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AudioSpeakers);

            std::array<void*, kMaxTrackedWidgetSlots> masterSliders{};
            AcquireSRWLockShared(&g_uiLock);
            masterSliders = g_activeMasterVolSliderWidgets;
            ReleaseSRWLockShared(&g_uiLock);
            for (void* sliderWidget : masterSliders) {
                if (sliderWidget) {
                    SyncMasterVolSliderWidgetVisuals(sliderWidget, shipped.masterVolume);
                }
            }
        }
        return;
    }

    // Track HeadlightShadowsEnabled & MotionBlurEnabled bool changes so Graphics Preset stays live-synced
    bool isRenderPresetBool = false;
    if (IsPlausibleAddr(optPtr)) {
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadI32(optPtr + 0x20, cat) && cat == 1 &&
            SafeReadCStr(optPtr + 0x18, uid) && uid &&
            (std::strcmp(uid, "HeadlightShadowsEnabled") == 0 || std::strcmp(uid, "MotionBlurEnabled") == 0)) {
            isRenderPresetBool = true;
            AcquireSRWLockExclusive(&g_uiLock);
            RegisterEntitySlotLocked(g_activeRenderBoolEntities, self, kVtableProfileOptionEntityBool);
            ReleaseSRWLockExclusive(&g_uiLock);
        }
    }

    // 2. PC SETTINGS Lifecycle (anchored on Obj[79] MotionBlurEnabled across all compartments)
    const void* dispAnchorData = g_displayAnchorBoolData.load(std::memory_order_acquire);
    const void* dispAnchorOpt  = g_displayAnchorOptionAsset.load(std::memory_order_acquire);
    bool isDisplayAnchor =
        (dispAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == dispAnchorData) ||
        (dispAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == dispAnchorOpt);
    if (!isDisplayAnchor && IsPlausibleAddr(optPtr)) {
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadI32(optPtr + 0x20, cat) && cat == 1 &&
            SafeReadCStr(optPtr + 0x18, uid) && uid && std::strcmp(uid, "MotionBlurEnabled") == 0) {
            isDisplayAnchor = true;
        }
    }

    if (isDisplayAnchor) {
        if (evId == kEvent_Snapshot) {
            SyncStagedStateFromLiveConfig();
            RefreshAllDisplayCustomWidgets();
        } else if (evId == kEvent_Apply) {
            const int32_t curAo = GetProfileEnumIndexSeh(1, "AmbientOcclusion", 2);
            const bool wantHbaoFull = (curAo == 3);
            StagedDisplayState toApply{};
            AcquireSRWLockExclusive(&g_uiLock);
            g_stagedDisplay.hbaoFull = wantHbaoFull;
            toApply = g_stagedDisplay;
            ReleaseSRWLockExclusive(&g_uiLock);

            CommitDisplayStateLive(toApply, true);
        } else if (evId == kEvent_Revert) {
            StagedDisplayState restored{};
            AcquireSRWLockExclusive(&g_uiLock);
            g_stagedDisplay = g_snapshotDisplay;
            restored = g_stagedDisplay;
            ReleaseSRWLockExclusive(&g_uiLock);

            CommitDisplayStateLive(restored, false);
            RefreshAllDisplayCustomWidgets();
        } else if (evId == kEvent_RestoreDefault) {
            const Config shipped = Config::GetShippedDefaults();
            const double refreshHz = engine::GetPrimaryDisplayRefreshHz();
            const bool defaultVsync = (shipped.vsync != 0); // Shipped default: VSync = On
            const int defaultScale = ClampResolutionScaleStep(shipped.resolutionScale);

            AcquireSRWLockExclusive(&g_uiLock);
            g_stagedDisplay.windowMode = shipped.windowMode; // Borderless
            g_stagedDisplay.vsyncOn = defaultVsync;
            g_stagedDisplay.configVsync = shipped.vsync;
            g_stagedDisplay.resolutionScale = defaultScale;
            g_stagedDisplay.hbaoFull = shipped.hbaoFull;
            RebuildDisplayChoiceTablesLocked(shipped.maxFps, shipped.antiAliasing, refreshHz);
            ReleaseSRWLockExclusive(&g_uiLock);

            // Override vanilla's FullscreenEnabled = 1 default with shipped Borderless (0) & VSync = On (1)
            SetRenderProfileBoolSeh("FullscreenEnabled", shipped.windowMode == WindowMode::Fullscreen);
            SetRenderProfileBoolSeh("VSyncEnabled", defaultVsync);

            RefreshAllDisplayCustomWidgets();
        }
    }

    if (isRenderPresetBool && !g_applyingGraphicsPreset.load(std::memory_order_acquire) &&
        (evId == kEvent_SetTrue || evId == kEvent_SetFalse || evId == kEvent_Toggle ||
         evId == kEvent_Revert || evId == kEvent_RestoreDefault)) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    }
}

bool IsPhotoModeMenuTabSelectionSeh(const void* menuRoot, const void* subMenu) noexcept {
    if (!menuRoot || !subMenu) {
        return false;
    }
    // Only intercept in Driving Pause Menu (IsInGarage == 0)
    uintptr_t rootData = 0;
    uint8_t isInGarage = 1;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(menuRoot) + 0x28, rootData) || !IsPlausibleAddr(rootData) ||
        !SafeReadU8(rootData + 0xC0, isInGarage) || isInGarage != 0) {
        return false;
    }

    uintptr_t subData = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(subMenu) + 0x28, subData) || !IsPlausibleAddr(subData)) {
        return false;
    }

    const void* expectedData = g_photoModeSubMenuData.load(std::memory_order_acquire);
    if (expectedData != nullptr && reinterpret_cast<const void*>(subData) == expectedData) {
        return true;
    }

    const char* headingSid = nullptr;
    if (SafeReadCStr(subData + 0xB8, headingSid) && headingSid != nullptr &&
        std::strcmp(headingSid, "ID_RU_PHOTO_MODE") == 0) {
        return true;
    }
    return false;
}

void InvokeLaunchPhotoModeCallbackSeh(LaunchPhotoModeCallback cb) noexcept {
    if (!cb) {
        return;
    }
    __try {
        cb();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_MenuRootSetActiveSubMenu(void* self, void* subMenu, int r8d, int r9d) {
    if (IsPhotoModeMenuTabSelectionSeh(self, subMenu)) {
        if (Config::Get().enablePhotoMode) {
            FireEntityEventOnSelfSeh(self, kEvent_CloseMenu);
            InvokeLaunchPhotoModeCallbackSeh(g_launchPhotoModeCallback.load(std::memory_order_acquire));
        }
        return;
    }
    g_menuRootSetActiveSubMenuHook->call<void>(self, subMenu, r8d, r9d);
}

// ============================================================================
// In-Memory UIWidgetBlueprint Patching Helpers
// ============================================================================

void* CreateSelectorListInterfaceData(
    const void* templateListIface,
    uint32_t fallbackFlags,
    const char* labelSid,
    const char* helpSid) noexcept {
    void* data = nullptr;
    if (templateListIface) {
        data = CloneDataContainer(templateListIface, 0x38);
    } else {
        data = AllocPermanentAligned(0x38, 16);
        if (data) {
            uintptr_t vft = fb_patch::FindVtableForClass("UIMenuSelectorListInterfaceEntityData");
            if (vft == 0) {
                vft = kVtableSelectorListIfaceData;
            }
            *reinterpret_cast<uintptr_t*>(data) = vft;
            PinDataContainerRefCount(data);
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(data) + 0x10) =
                (fallbackFlags != 0) ? fallbackFlags : 0x0A000000U;
        }
    }
    if (!data) {
        return nullptr;
    }
    const auto addr = reinterpret_cast<uintptr_t>(data);
    *reinterpret_cast<const char**>(addr + 0x18) = labelSid;
    *reinterpret_cast<const char**>(addr + 0x20) = helpSid;
    *reinterpret_cast<const char**>(addr + 0x28) = GetEmptyFbCString();
    *reinterpret_cast<uint8_t*>(addr + 0x30) = 1; // CanSelectPrevious
    *reinterpret_cast<uint8_t*>(addr + 0x31) = 1; // CanSelectNext
    return data;
}

void* CloneWidgetRef(const void* templateWidgetRef, const char* instanceName, void* overrideBp = nullptr) noexcept {
    void* refObj = CloneDataContainer(templateWidgetRef, 0x170);
    if (!refObj) {
        return nullptr;
    }
    const auto addr = reinterpret_cast<uintptr_t>(refObj);
    if (overrideBp) {
        *reinterpret_cast<void**>(addr + 0x18) = overrideBp;
    }
    *reinterpret_cast<uint8_t*>(addr + 0x74) = 0; // Excluded = false
    *reinterpret_cast<const char**>(addr + 0x100) = instanceName;
    *reinterpret_cast<uint32_t*>(addr + 0x108) = Fnv1Hash32(instanceName);
    *reinterpret_cast<void**>(addr + 0x110) = GetEmptyFbArray(); // CustomInclusionCritera = empty fb::Array (NEVER nullptr)
    *reinterpret_cast<uint8_t*>(addr + 0x118) = 1; // IsSingleplayerLayer = true
    *reinterpret_cast<uint8_t*>(addr + 0x119) = 1; // IsMultiplayerLayer = true
    *reinterpret_cast<uint8_t*>(addr + 0x11A) = 1; // IsWin32Layer = true
    *reinterpret_cast<uint8_t*>(addr + 0x11F) = 1; // IsSDLayer = true
    *reinterpret_cast<uint8_t*>(addr + 0x120) = 1; // IsHDLayer = true
    return refObj;
}

void* CreateProfileOptionEnumEntityData(const void* templateEnumEntityData, void* profileOptionAsset) noexcept {
    if (!profileOptionAsset) {
        return nullptr;
    }
    void* obj = nullptr;
    if (templateEnumEntityData) {
        obj = CloneDataContainer(templateEnumEntityData, 0x20);
    } else {
        obj = AllocPermanentAligned(0x20, 16);
        if (obj) {
            uintptr_t vft = fb_patch::FindVtableForClass("UIProfileOptionEntityEnumData");
            if (vft == 0) {
                vft = kVtableProfileOptionEnumData;
            }
            *reinterpret_cast<uintptr_t*>(obj) = vft;
            PinDataContainerRefCount(obj);
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(obj) + 0x10) = 0x02000000U;
        }
    }
    if (!obj) {
        return nullptr;
    }
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + 0x18) = profileOptionAsset;
    return obj;
}

void PatchRenderEnumItemsDefaultUltra(void* profileOptionEnumAsset) noexcept {
    if (!profileOptionEnumAsset) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(profileOptionEnumAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    if (count < 4 || !oldItems) {
        return;
    }
    bool alreadyUltraOnly = oldItems[3].isDefault;
    for (size_t i = 0; i < count && alreadyUltraOnly; ++i) {
        if (i != 3 && oldItems[i].isDefault) {
            alreadyUltraOnly = false;
        }
    }
    if (alreadyUltraOnly) {
        return;
    }
    std::vector<ProfileOptionDataEnumItem> items(oldItems, oldItems + count);
    for (size_t i = 0; i < items.size(); ++i) {
        items[i].isDefault = (i == 3); // Index 3 = Ultra
    }
    if (auto* newArr = AllocFbArray(items.data(), items.size())) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
    }
}

void PatchAmbientOcclusionFourthTier(void* aoOptionEnumAsset) noexcept {
    if (!aoOptionEnumAsset) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(aoOptionEnumAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    if (count == 4) {
        SyncAmbientOcclusionProfileFromConfig();
        return;
    }
    if (count != 3 || !oldItems) {
        return;
    }
    ProfileOptionDataEnumItem items[4]{};
    items[0] = oldItems[0]; // Off
    items[1] = oldItems[1]; // SSAO
    items[2] = oldItems[2]; // HBAO (Default = true)
    items[3].displayName = "ID_RU_HBAO_FULL";
    items[3].isDefault = false;
    if (auto* newArr = AllocFbArray(items, 4)) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
        SyncAmbientOcclusionProfileFromConfig();
    }
}

// Clones UI/Menu/UIMenuSliderButton so unfocused Obj[9] displays "50%".."150%" (BarValue + 0.5 -> Percent)
// while both unfocused Obj[8] and focused Obj[10] natively display localized "Resolution Scale".
void* BuildResolutionScaleSliderBlueprint(const void* origSliderBp) noexcept {
    const auto bpAddr = reinterpret_cast<uintptr_t>(origSliderBp);
    uintptr_t origSliderObj = 0;
    if (!IsPlausibleAddr(bpAddr) || !SafeReadPtr(bpAddr + 0x40, origSliderObj) || !IsPlausibleAddr(origSliderObj)) {
        return nullptr;
    }

    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, origProps);
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, origEvents);
    void* const* origComps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(origSliderObj + 0x30, origComps);

    if (propCount == 0 || !origProps || compCount == 0 || !origComps) {
        return nullptr;
    }

    // Identify Obj[16:FloatEntityData], Obj[19:MathOpEntityData], and Obj[25:UIUnitLocalizationEntityData]
    // via exact PropertyConnections in UIMenuSliderButton.
    const void* origMathOp  = nullptr;
    const void* origFloat   = nullptr;
    const void* origUnitLoc = nullptr;
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.sourceFieldId == static_cast<fb::s32>(0xBC98A45Fu) &&
            pc.targetFieldId == static_cast<fb::s32>(0x0B87D372u)) {
            origMathOp = pc.target;
        } else if (pc.sourceFieldId == kProp_Value &&
                   pc.targetFieldId == static_cast<fb::s32>(0x0B87D373u)) {
            origFloat = pc.source;
        }
    }
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.source == origMathOp &&
            pc.sourceFieldId == static_cast<fb::s32>(0x0B87DF4Bu) &&
            pc.targetFieldId == kProp_Value) {
            origUnitLoc = pc.target;
            break;
        }
    }
    if (!origMathOp || !origFloat || !origUnitLoc) {
        return nullptr;
    }

    void* clonedBp = CloneDataContainer(origSliderBp, 0x48);
    void* clonedSliderObj = CloneDataContainer(reinterpret_cast<const void*>(origSliderObj), 0xD0);
    void* clonedFloat = CloneDataContainer(origFloat, 0x28);
    void* clonedMathOp = CloneDataContainer(origMathOp, 0x28);
    void* clonedUnitLoc = CloneDataContainer(origUnitLoc, 0x30);
    if (!clonedBp || !clonedSliderObj || !clonedFloat || !clonedMathOp || !clonedUnitLoc) {
        return nullptr;
    }

    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x10) =
        "UI/Menu/UIMenuResolutionScaleSliderButton";
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x40) = clonedSliderObj;

    // BarValue (0.0 .. 1.0) + 0.5005f -> LocalizationUnits_Percent (11) => "50%" .. "150%"
    // (+0.0005f = +0.05% bias prevents cvttsd2si truncation at 0.55f + 0.5f = 104.999992% -> "105%")
    *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(clonedFloat) + 0x1C) = 0.5005f;
    const int32_t addOp = 0; // MathOp_Add
    *reinterpret_cast<int32_t**>(reinterpret_cast<uintptr_t>(clonedMathOp) + 0x20) = AllocFbArray(&addOp, 1);
    *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(clonedUnitLoc) + 0x20) = 11; // LocalizationUnits_Percent
    *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(clonedUnitLoc) + 0x24) = 0;  // Precision = 0

    std::vector<void*> newComps(origComps, origComps + compCount);
    for (void*& comp : newComps) {
        if (comp == origFloat) {
            comp = clonedFloat;
        } else if (comp == origMathOp) {
            comp = clonedMathOp;
        } else if (comp == origUnitLoc) {
            comp = clonedUnitLoc;
        }
    }
    *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(clonedSliderObj) + 0x30) =
        AllocFbArray(newComps.data(), newComps.size());

    auto remapObj = [&](fb::DataContainer* p) -> fb::DataContainer* {
        const void* raw = p;
        if (raw == reinterpret_cast<const void*>(origSliderObj)) {
            return static_cast<fb::DataContainer*>(clonedSliderObj);
        }
        if (raw == origFloat) {
            return static_cast<fb::DataContainer*>(clonedFloat);
        }
        if (raw == origMathOp) {
            return static_cast<fb::DataContainer*>(clonedMathOp);
        }
        if (raw == origUnitLoc) {
            return static_cast<fb::DataContainer*>(clonedUnitLoc);
        }
        return p;
    };

    std::vector<fb::PropertyConnection> newProps;
    newProps.reserve(propCount);
    for (size_t i = 0; i < propCount; ++i) {
        fb::PropertyConnection copy = origProps[i];
        copy.source = remapObj(copy.source);
        copy.target = remapObj(copy.target);
        newProps.push_back(copy);
    }
    *reinterpret_cast<fb::PropertyConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x18) =
        AllocFbArray(newProps.data(), newProps.size());

    if (eventCount > 0 && origEvents) {
        std::vector<EventConnection> newEvents(origEvents, origEvents + eventCount);
        for (auto& ec : newEvents) {
            ec.source = remapObj(ec.source);
            ec.target = remapObj(ec.target);
        }
        *reinterpret_cast<EventConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x38) =
            AllocFbArray(newEvents.data(), newEvents.size());
    }

    return clonedBp;
}

// ============================================================================
// 1. Patch Main Settings Hub (UI/Menu/Settings/SubMenuSettingsWidget)
// ============================================================================

void PatchSubMenuSettingsWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleAddr(subMenuObj)) {
        return;
    }

    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    if (linkCount == 0 || !origLinks) {
        return;
    }

    std::vector<fb::LinkConnection> nonButtonLinks;
    std::vector<fb::LinkConnection> buttonLinks;
    for (size_t i = 0; i < linkCount; ++i) {
        if (origLinks[i].source == reinterpret_cast<const void*>(subMenuObj) &&
            origLinks[i].sourceFieldId == kLink_ButtonInterfaces) {
            buttonLinks.push_back(origLinks[i]);
        } else {
            nonButtonLinks.push_back(origLinks[i]);
        }
    }
    if (buttonLinks.empty()) {
        return;
    }

    // Desired hub order: GAME, PC SETTINGS, AUDIO, CONTROLS, KEYBOARD, EXTRAS, EXIT GAME (+ hidden console slots)
    constexpr const char* kDesiredOrder[] = {
        "ID_MENU_BUTTON_GAME",
        "ID_MENU_BUTTON_DISPLAY",
        "ID_MENU_BUTTON_AUDIO",
        "ID_MENU_BUTTON_CONTROLS",
        "ID_MENU_BUTTON_KEYBOARD",
        "ID_MENU_BUTTON_MISC",
        "ID_EXIT",
    };

    std::vector<bool> used(buttonLinks.size(), false);
    std::vector<fb::LinkConnection> orderedButtons;
    orderedButtons.reserve(buttonLinks.size());

    for (const char* desiredSid : kDesiredOrder) {
        for (size_t i = 0; i < buttonLinks.size(); ++i) {
            if (used[i] || !buttonLinks[i].target) {
                continue;
            }
            const char* labelSid = nullptr;
            if (SafeReadCStr(reinterpret_cast<uintptr_t>(buttonLinks[i].target) + 0x18, labelSid) &&
                labelSid != nullptr && std::strcmp(labelSid, desiredSid) == 0) {
                orderedButtons.push_back(buttonLinks[i]);
                used[i] = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < buttonLinks.size(); ++i) {
        if (!used[i]) {
            orderedButtons.push_back(buttonLinks[i]);
        }
    }

    std::vector<fb::LinkConnection> finalLinks;
    finalLinks.reserve(nonButtonLinks.size() + orderedButtons.size());
    finalLinks.insert(finalLinks.end(), nonButtonLinks.begin(), nonButtonLinks.end());
    finalLinks.insert(finalLinks.end(), orderedButtons.begin(), orderedButtons.end());

    if (auto* newArr = AllocFbArray(finalLinks.data(), finalLinks.size())) {
        WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, newArr);
        log::Info("SettingsMenuMod: reordered SubMenuSettingsWidget (PC SETTINGS next to GAME).");
    }
}

// ============================================================================
// Staggered Menu Entrance Cascade Helpers (GAME & PC SETTINGS)
// ============================================================================

struct CascadeSlotSpec {
    fb::s32 flashFieldId;
    fb::s32 alphaFieldId;
    int32_t startMs;
    int32_t flashEndMs;
    bool hasTrailingHold;
};

// Exact 9 vanilla 100ms-staggered SequenceEntityData track pairs (0..800ms across VisibleButtonCount = 9)
constexpr CascadeSlotSpec kCascadeSlots[9] = {
    {static_cast<fb::s32>(0x00597255u), static_cast<fb::s32>(0x00597462u),   0,  200, true},
    {static_cast<fb::s32>(0x00597256u), static_cast<fb::s32>(0x00597461u), 100,  300, true},
    {static_cast<fb::s32>(0x00597257u), static_cast<fb::s32>(0x00597460u), 200,  400, true},
    {static_cast<fb::s32>(0x00597250u), static_cast<fb::s32>(0x00597467u), 300,  501, true},
    {static_cast<fb::s32>(0x00597251u), static_cast<fb::s32>(0x00597466u), 400,  600, true},
    {static_cast<fb::s32>(0x00597252u), static_cast<fb::s32>(0x00597465u), 500,  699, true},
    {static_cast<fb::s32>(0x00597253u), static_cast<fb::s32>(0x00597464u), 600,  800, true},
    {static_cast<fb::s32>(0x0059725Cu), static_cast<fb::s32>(0x0059746Bu), 700,  900, true},
    {static_cast<fb::s32>(0x0059725Du), static_cast<fb::s32>(0x0059746Au), 800, 1000, false},
};

// Constant 0.0f FloatPropertyTrackData Id for offscreen rows (i >= 9):
// Drives InterfaceDescriptorData.Flash (0x0C579195) -> NineSlice("Flash").Alpha = 0.0f
// without entering FE_TextFlashSmall_Prefab CompareFloatRange [0.8, 0.99] (zero audio ticks).
constexpr fb::s32 kTrack_OffscreenFlashZero = static_cast<fb::s32>(Fnv1Hash32("RuFlashZero"));

bool IsSliderWidgetRowRef(const fb::DataContainer* rowRef) noexcept {
    if (!rowRef) {
        return false;
    }
    uintptr_t childBp = 0;
    const char* bpName = nullptr;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(rowRef) + 0x18, childBp) && IsPlausibleAddr(childBp) &&
        SafeReadCStr(childBp + 0x10, bpName) && bpName) {
        return std::strstr(bpName, "SliderButton") != nullptr;
    }
    return false;
}

void EnsureCascadeTracksOnSequence(fb::DataContainer* seqEntityData, size_t totalRows) noexcept {
    if (!seqEntityData || totalRows == 0) {
        return;
    }
    const auto seqAddr = reinterpret_cast<uintptr_t>(seqEntityData);
    void* const* origTracks = nullptr;
    const size_t trackCount = ReadFbArraySpan<void*>(seqAddr + 0x30, origTracks);
    if (trackCount == 0 || !origTracks || !origTracks[0]) {
        return;
    }

    const void* templateFloatTrack = origTracks[0];
    std::vector<void*> tracks(origTracks, origTracks + trackCount);

    auto hasTrackId = [&](fb::s32 id) -> bool {
        for (const void* tr : tracks) {
            int32_t existingId = 0;
            if (tr && SafeReadI32(reinterpret_cast<uintptr_t>(tr) + 0x10, existingId) &&
                existingId == static_cast<int32_t>(id)) {
                return true;
            }
        }
        return false;
    };

    auto appendFloatTrack = [&](fb::s32 id,
                                int32_t interpType,
                                const int32_t* times,
                                const float* values,
                                size_t keyCount) {
        void* cloned = CloneDataContainer(templateFloatTrack, 0x30);
        int32_t* timesArr = AllocFbArray(times, keyCount);
        float* valuesArr = AllocFbArray(values, keyCount);
        if (!cloned || !timesArr || !valuesArr) {
            return;
        }
        const auto trAddr = reinterpret_cast<uintptr_t>(cloned);
        *reinterpret_cast<int32_t*>(trAddr + 0x10) = static_cast<int32_t>(id);
        *reinterpret_cast<int32_t**>(trAddr + 0x18) = timesArr;
        *reinterpret_cast<int32_t*>(trAddr + 0x20) = interpType;
        *reinterpret_cast<float**>(trAddr + 0x28) = valuesArr;
        tracks.push_back(cloned);
    };

    const size_t slotLimit = std::min<size_t>(totalRows, std::size(kCascadeSlots));
    const size_t initialCount = tracks.size();
    for (size_t s = 0; s < slotLimit; ++s) {
        const auto& spec = kCascadeSlots[s];
        if (!hasTrackId(spec.flashFieldId)) {
            if (spec.hasTrailingHold) {
                const int32_t times[3]{spec.startMs, spec.flashEndMs, 1000};
                const float vals[3]{1.0f, 0.0f, 0.0f};
                appendFloatTrack(spec.flashFieldId, 1, times, vals, 3);
            } else {
                const int32_t times[2]{spec.startMs, spec.flashEndMs};
                const float vals[2]{1.0f, 0.0f};
                appendFloatTrack(spec.flashFieldId, 1, times, vals, 2);
            }
        }
        if (!hasTrackId(spec.alphaFieldId)) {
            if (spec.startMs <= 0) {
                const int32_t times[1]{0};
                const float vals[1]{1.0f};
                appendFloatTrack(spec.alphaFieldId, 0, times, vals, 1);
            } else {
                const int32_t times[2]{0, spec.startMs};
                const float vals[2]{0.0f, 1.0f};
                appendFloatTrack(spec.alphaFieldId, 0, times, vals, 2);
            }
        }
    }

    if (totalRows > std::size(kCascadeSlots) && !hasTrackId(kTrack_OffscreenFlashZero)) {
        const int32_t times[1]{0};
        const float vals[1]{0.0f};
        appendFloatTrack(kTrack_OffscreenFlashZero, 0, times, vals, 1);
    }

    if (tracks.size() != initialCount) {
        if (void** newArr = AllocFbArray(tracks.data(), tracks.size())) {
            WriteFieldSafe<void**>(seqAddr + 0x30, newArr);
        }
    }
}

void AppendCascadeSequenceConnections(
    fb::DataContainer* seqEntityData,
    const std::vector<fb::DataContainer*>& orderedRows,
    std::vector<fb::PropertyConnection>& outProps) {
    if (!seqEntityData || orderedRows.empty()) {
        return;
    }
    EnsureCascadeTracksOnSequence(seqEntityData, orderedRows.size());

    for (size_t i = 0; i < orderedRows.size(); ++i) {
        fb::DataContainer* row = orderedRows[i];
        if (!row) {
            continue;
        }
        const fb::s32 alphaTargetField = IsSliderWidgetRowRef(row) ? kProp_WidgetAlpha : kProp_Alpha;
        if (i < std::size(kCascadeSlots)) {
            outProps.push_back(fb::PropertyConnection{
                seqEntityData,
                row,
                kCascadeSlots[i].flashFieldId,
                kProp_Flash,
                false,
            });
            outProps.push_back(fb::PropertyConnection{
                seqEntityData,
                row,
                kCascadeSlots[i].alphaFieldId,
                alphaTargetField,
                false,
            });
        } else {
            // Rows >= 9 sit below the 648px 9-row viewport clip during initial menu open:
            // bind Flash = 0.0f (hides the default Alpha=1.0 white NineSlice Flash gradient with zero sound)
            // and Alpha = 1.0f (slot 0) so rows are cleanly readable when scrolled into view.
            outProps.push_back(fb::PropertyConnection{
                seqEntityData,
                row,
                kTrack_OffscreenFlashZero,
                kProp_Flash,
                false,
            });
            outProps.push_back(fb::PropertyConnection{
                seqEntityData,
                row,
                kCascadeSlots[0].alphaFieldId,
                alphaTargetField,
                false,
            });
        }
    }
}

// ============================================================================
// 2. Patch GAME Settings (UI/Menu/Settings/SubMenuSettingsGameplayWidget)
// ============================================================================

void CaptureDisplayScrollTemplate(
    uintptr_t subMenuObj,
    const fb::DataContainer* seqEntityData,
    const fb::PropertyConnection* origProps,
    size_t propCount,
    const fb::LinkConnection* origLinks,
    size_t linkCount,
    const EventConnection* origEvents,
    size_t eventCount) noexcept {
    constexpr fb::s32 kField_MathOut      = static_cast<fb::s32>(0x0B87DF4Bu);
    constexpr fb::s32 kField_VecY         = static_cast<fb::s32>(0x0002B5FCu);
    constexpr fb::s32 kField_MathIn1      = static_cast<fb::s32>(0x0B87D371u);
    constexpr fb::s32 kField_MathIn2      = static_cast<fb::s32>(0x0B87D372u);
    constexpr fb::s32 kField_MathIn3      = static_cast<fb::s32>(0x0B87D373u);
    constexpr fb::s32 kField_TopArrowSrc  = static_cast<fb::s32>(0x4797DF91u);
    constexpr fb::s32 kField_BotArrowSrc  = static_cast<fb::s32>(0x87C46161u);
    constexpr fb::s32 kField_NotIn        = static_cast<fb::s32>(0x00597302u);
    constexpr fb::s32 kField_ElemVisible  = static_cast<fb::s32>(0x35BC69ABu);

    const auto* subDc = reinterpret_cast<const fb::DataContainer*>(subMenuObj);
    const fb::DataContainer* vecBuilder = nullptr;
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.sourceFieldId == kProp_Vec3 && pc.targetFieldId == kProp_PositionOffset && pc.source) {
            vecBuilder = pc.source;
            break;
        }
    }
    if (!vecBuilder) {
        return;
    }

    const fb::DataContainer* mathOp      = nullptr;
    const fb::DataContainer* propCast    = nullptr;
    const fb::DataContainer* logicRef    = nullptr;
    const fb::DataContainer* floatA      = nullptr;
    const fb::DataContainer* floatB      = nullptr;
    const fb::DataContainer* notTop      = nullptr;
    const fb::DataContainer* notBot      = nullptr;
    const fb::DataContainer* topArrow    = nullptr;
    const fb::DataContainer* bottomArrow = nullptr;

    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.target == vecBuilder && pc.targetFieldId == kField_VecY && pc.sourceFieldId == kField_MathOut && pc.source) {
            mathOp = pc.source;
        } else if (pc.source == subDc && pc.sourceFieldId == kField_TopArrowSrc && pc.targetFieldId == kField_NotIn && pc.target) {
            notTop = pc.target;
        } else if (pc.source == subDc && pc.sourceFieldId == kField_BotArrowSrc && pc.targetFieldId == kField_NotIn && pc.target) {
            notBot = pc.target;
        }
    }
    if (!mathOp) {
        return;
    }

    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.target == mathOp && pc.source) {
            if (pc.targetFieldId == kField_MathIn2) {
                propCast = pc.source;
            } else if (pc.targetFieldId == kField_MathIn1) {
                logicRef = pc.source;
            } else if (pc.targetFieldId == kField_MathIn3) {
                floatA = pc.source;
            } else if (pc.targetFieldId == static_cast<fb::s32>(0x0B87D370u)) {
                floatB = pc.source;
            }
        } else if (notTop && pc.source == notTop && pc.sourceFieldId == kField_MathOut && pc.targetFieldId == kField_ElemVisible && pc.target) {
            topArrow = pc.target;
        } else if (notBot && pc.source == notBot && pc.sourceFieldId == kField_MathOut && pc.targetFieldId == kField_ElemVisible && pc.target) {
            bottomArrow = pc.target;
        }
    }
    if (!propCast) {
        return;
    }

    auto isScrollNode = [&](const void* p) noexcept -> bool {
        return p != nullptr &&
               (p == vecBuilder || p == mathOp || p == propCast || p == logicRef ||
                p == floatA || p == floatB || p == notTop || p == notBot ||
                p == topArrow || p == bottomArrow);
    };
    auto isKnownEndpoint = [&](const void* p) noexcept -> bool {
        return isScrollNode(p) || p == subDc || (seqEntityData != nullptr && p == seqEntityData);
    };

    AcquireSRWLockExclusive(&g_scrollTemplateLock);
    DisplayScrollTemplate& tmpl = *g_displayScrollTemplate.get();
    tmpl.subMenuObj  = subDc;
    tmpl.seqEntity   = seqEntityData;
    tmpl.vecBuilder  = vecBuilder;
    tmpl.mathOp      = mathOp;
    tmpl.propCast    = propCast;
    tmpl.logicRef    = logicRef;
    tmpl.floatA      = floatA;
    tmpl.floatB      = floatB;
    tmpl.notTop      = notTop;
    tmpl.notBot      = notBot;
    tmpl.topArrow    = topArrow;
    tmpl.bottomArrow = bottomArrow;

    tmpl.textureMappings.clear();
    void* const* texMaps = nullptr;
    const size_t texMapCount = ReadFbArraySpan<void*>(subMenuObj + 0x28, texMaps);
    if (texMapCount > 0 && texMaps) {
        tmpl.textureMappings.assign(texMaps, texMaps + texMapCount);
    }

    tmpl.scrollProps.clear();
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.source == vecBuilder && pc.sourceFieldId == kProp_Vec3 && pc.targetFieldId == kProp_PositionOffset) {
            continue; // Synthesized dynamically for each target row
        }
        if ((isScrollNode(pc.source) || isScrollNode(pc.target)) &&
            isKnownEndpoint(pc.source) && isKnownEndpoint(pc.target)) {
            tmpl.scrollProps.push_back(pc);
        }
    }

    tmpl.scrollEvents.clear();
    for (size_t i = 0; i < eventCount; ++i) {
        const auto& ec = origEvents[i];
        if ((isScrollNode(ec.source) || isScrollNode(ec.target)) &&
            isKnownEndpoint(ec.source) && isKnownEndpoint(ec.target)) {
            tmpl.scrollEvents.push_back(ec);
        }
    }

    tmpl.scrollLinks.clear();
    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if ((isScrollNode(lc.source) || isScrollNode(lc.target)) &&
            isKnownEndpoint(lc.source) && isKnownEndpoint(lc.target)) {
            tmpl.scrollLinks.push_back(lc);
        }
    }
    ReleaseSRWLockExclusive(&g_scrollTemplateLock);

    g_hasScrollTemplate.store(true, std::memory_order_release);
}

void SynthesizeGameplayScrollSchematic(
    uintptr_t subMenuObj,
    const fb::DataContainer* seqEntityData,
    const std::vector<fb::DataContainer*>& orderedRows,
    std::vector<void*>& ioElems,
    std::vector<void*>& ioComps,
    std::vector<fb::LinkConnection>& ioLinks,
    std::vector<fb::PropertyConnection>& ioProps,
    std::vector<EventConnection>& ioEvents) noexcept {
    if (!g_hasScrollTemplate.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockShared(&g_scrollTemplateLock);
    const DisplayScrollTemplate& tmpl = *g_displayScrollTemplate.get();

    void* const gpVec    = CloneDataContainer(tmpl.vecBuilder, 0x30);
    void* const gpMath   = CloneDataContainer(tmpl.mathOp, 0x28);
    void* const gpCast   = CloneDataContainer(tmpl.propCast, 0x38);
    void* const gpLogic  = tmpl.logicRef    ? CloneDataContainer(tmpl.logicRef, 0x90)    : nullptr;
    void* const gpFloatA = tmpl.floatA      ? CloneDataContainer(tmpl.floatA, 0x28)      : nullptr;
    void* const gpFloatB = tmpl.floatB      ? CloneDataContainer(tmpl.floatB, 0x28)      : nullptr;
    void* const gpNotTop = tmpl.notTop      ? CloneDataContainer(tmpl.notTop, 0x20)      : nullptr;
    void* const gpNotBot = tmpl.notBot      ? CloneDataContainer(tmpl.notBot, 0x20)      : nullptr;
    void* const gpTopArr = tmpl.topArrow    ? CloneDataContainer(tmpl.topArrow, 0x110)   : nullptr;
    void* const gpBotArr = tmpl.bottomArrow ? CloneDataContainer(tmpl.bottomArrow, 0x110): nullptr;

    if (!gpVec || !gpMath || !gpCast) {
        ReleaseSRWLockShared(&g_scrollTemplateLock);
        return;
    }

    // Deep-copy MathOpEntityData::Operators (+0x20) so it never points into DisplayWidget's EBX array.
    if (tmpl.mathOp) {
        const int32_t* ops = nullptr;
        const size_t opCount = ReadFbArraySpan<int32_t>(reinterpret_cast<uintptr_t>(tmpl.mathOp) + 0x20, ops);
        if (opCount > 0 && ops) {
            WriteFieldSafe<int32_t*>(reinterpret_cast<uintptr_t>(gpMath) + 0x20, AllocFbArray(ops, opCount));
        } else {
            WriteFieldSafe<void*>(reinterpret_cast<uintptr_t>(gpMath) + 0x20, GetEmptyFbArray());
        }
    }

    auto* const gpSubMenu = reinterpret_cast<fb::DataContainer*>(subMenuObj);
    auto remapPtr = [&](fb::DataContainer* p) noexcept -> fb::DataContainer* {
        if (!p) {
            return nullptr;
        }
        if (p == tmpl.subMenuObj) return gpSubMenu;
        if (p == tmpl.seqEntity)  return const_cast<fb::DataContainer*>(seqEntityData);
        if (p == tmpl.vecBuilder) return static_cast<fb::DataContainer*>(gpVec);
        if (p == tmpl.mathOp)     return static_cast<fb::DataContainer*>(gpMath);
        if (p == tmpl.propCast)   return static_cast<fb::DataContainer*>(gpCast);
        if (p == tmpl.logicRef)   return static_cast<fb::DataContainer*>(gpLogic);
        if (p == tmpl.floatA)     return static_cast<fb::DataContainer*>(gpFloatA);
        if (p == tmpl.floatB)     return static_cast<fb::DataContainer*>(gpFloatB);
        if (p == tmpl.notTop)     return static_cast<fb::DataContainer*>(gpNotTop);
        if (p == tmpl.notBot)     return static_cast<fb::DataContainer*>(gpNotBot);
        if (p == tmpl.topArrow)   return static_cast<fb::DataContainer*>(gpTopArr);
        if (p == tmpl.bottomArrow)return static_cast<fb::DataContainer*>(gpBotArr);
        return p;
    };

    for (void* c : {gpLogic, gpFloatA, gpFloatB, gpMath, gpCast, gpNotTop, gpNotBot, gpVec}) {
        if (c) {
            ioComps.push_back(c);
        }
    }
    if (gpTopArr) {
        ioElems.push_back(gpTopArr);
    }
    if (gpBotArr) {
        ioElems.push_back(gpBotArr);
    }

    // Merge DisplayWidget TextureMappings (SharedEasyDriveTextureMap) so TopArrow/BottomArrow draw cleanly.
    if (!tmpl.textureMappings.empty()) {
        void* const* existingTex = nullptr;
        const size_t existingCount = ReadFbArraySpan<void*>(subMenuObj + 0x28, existingTex);
        std::vector<void*> mergedTex;
        if (existingCount > 0 && existingTex) {
            mergedTex.assign(existingTex, existingTex + existingCount);
        }
        for (void* tm : tmpl.textureMappings) {
            if (tm && std::find(mergedTex.begin(), mergedTex.end(), tm) == mergedTex.end()) {
                mergedTex.push_back(tm);
            }
        }
        if (!mergedTex.empty()) {
            WriteFieldSafe<void**>(subMenuObj + 0x28, AllocFbArray(mergedTex.data(), mergedTex.size()));
        }
    }

    for (const auto& pc : tmpl.scrollProps) {
        fb::PropertyConnection mapped = pc;
        mapped.source = remapPtr(pc.source);
        mapped.target = remapPtr(pc.target);
        if (mapped.source && mapped.target) {
            ioProps.push_back(mapped);
        }
    }
    for (fb::DataContainer* row : orderedRows) {
        if (row) {
            ioProps.push_back(fb::PropertyConnection{
                static_cast<fb::DataContainer*>(gpVec),
                row,
                kProp_Vec3,
                kProp_PositionOffset,
                false,
            });
        }
    }
    for (const auto& ec : tmpl.scrollEvents) {
        EventConnection mapped = ec;
        mapped.source = remapPtr(ec.source);
        mapped.target = remapPtr(ec.target);
        if (mapped.source && mapped.target) {
            ioEvents.push_back(mapped);
        }
    }
    for (const auto& lc : tmpl.scrollLinks) {
        fb::LinkConnection mapped = lc;
        mapped.source = remapPtr(lc.source);
        mapped.target = remapPtr(lc.target);
        if (mapped.source && mapped.target) {
            ioLinks.push_back(mapped);
        }
    }

    ReleaseSRWLockShared(&g_scrollTemplateLock);
}

void PatchSubMenuSettingsGameplayWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleAddr(subMenuObj)) {
        return;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(subMenuObj + 0x20, layers);
    void* const* comps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(subMenuObj + 0x30, comps);
    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, origProps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, origEvents);

    if (layerCount == 0 || !layers || !layers[0] || compCount == 0 || !comps || linkCount == 0 || !origLinks) {
        return;
    }

    const auto buttonsLayerAddr = reinterpret_cast<uintptr_t>(layers[0]);
    void* const* layerElems = nullptr;
    const size_t elemCount = ReadFbArraySpan<void*>(buttonsLayerAddr + 0x20, layerElems);
    if (elemCount == 0 || !layerElems) {
        return;
    }

    // Find selector row template ("units"), reset_to_default row, SequenceEntityData, and RestoreDefault anchor bool
    const void* templateSelectorRef = nullptr;
    const void* resetRowRef = nullptr;
    uint32_t fallbackIfaceFlags = 0x0A000000U;

    std::vector<fb::LinkConnection> menuItemLinks;
    std::vector<fb::LinkConnection> otherLinks;
    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if (lc.source == reinterpret_cast<const void*>(subMenuObj) && lc.sourceFieldId == kLink_MenuItems) {
            menuItemLinks.push_back(lc);
            const char* instName = nullptr;
            if (lc.target && SafeReadCStr(reinterpret_cast<uintptr_t>(lc.target) + 0x100, instName) && instName) {
                if (std::strcmp(instName, "units") == 0) {
                    templateSelectorRef = lc.target;
                } else if (std::strcmp(instName, "reset_to_default") == 0) {
                    resetRowRef = lc.target;
                }
            }
        } else {
            otherLinks.push_back(lc);
            if (lc.sourceFieldId == kLink_Interface && lc.target) {
                (void)SafeReadU32(reinterpret_cast<uintptr_t>(lc.target) + 0x10, fallbackIfaceFlags);
            }
        }
    }

    if (!templateSelectorRef && !menuItemLinks.empty()) {
        templateSelectorRef = menuItemLinks[0].target;
    }
    if (!templateSelectorRef) {
        return;
    }

    fb::DataContainer* seqEntityData = nullptr;
    for (size_t i = 0; i < propCount; ++i) {
        if (origProps[i].targetFieldId == kProp_Flash && origProps[i].source != nullptr) {
            seqEntityData = origProps[i].source;
            break;
        }
    }

    // Record anchor UIProfileOptionEntityBoolData receiving RestoreDefault (0x4B4ED1A6)
    for (size_t i = 0; i < eventCount; ++i) {
        if (origEvents[i].sourceEvent.id == kEvent_SplitterOut &&
            origEvents[i].targetEvent.id == kEvent_RestoreDefault &&
            origEvents[i].target != nullptr) {
            // Verify target's ProfileOptionData has Category == 4 (GstGameplay)
            uintptr_t optPtr = 0;
            int32_t cat = -1;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(origEvents[i].target) + 0x18, optPtr) &&
                IsPlausibleAddr(optPtr) && SafeReadI32(optPtr + 0x20, cat) && cat == 4) {
                g_gameplayAnchorBoolData.store(origEvents[i].target, std::memory_order_release);
                g_gameplayAnchorOptionAsset.store(reinterpret_cast<const void*>(optPtr), std::memory_order_release);
                break;
            }
        }
    }

    const void* tmplListIface = g_hasTemplateListIfaceSnapshot.load(std::memory_order_acquire)
                                    ? static_cast<const void*>(g_templateListIfaceBytes)
                                    : nullptr;

    void* impulseRef = CloneWidgetRef(templateSelectorRef, "ru_impulse_triggers");
    void* impulseIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_IMPULSE_TRIGGERS",
        "ID_RU_IMPULSE_TRIGGERS_HELP");

    void* skipIntroRef = CloneWidgetRef(templateSelectorRef, "ru_skip_intro");
    void* skipIntroIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_SKIP_INTRO",
        "ID_RU_SKIP_INTRO_HELP");

    void* spPauseRef = CloneWidgetRef(templateSelectorRef, "ru_single_player_pause");
    void* spPauseIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_SP_PAUSE",
        "ID_RU_SP_PAUSE_HELP");

    void* pmEnableRef = CloneWidgetRef(templateSelectorRef, "ru_photo_mode_enable");
    void* pmEnableIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_PHOTO_MODE_ENABLE",
        "ID_RU_PHOTO_MODE_ENABLE_HELP");

    void* pmButtonRef = CloneWidgetRef(templateSelectorRef, "ru_photo_mode_button");
    void* pmButtonIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_PHOTO_MODE_BUTTON",
        "ID_RU_PHOTO_MODE_BUTTON_HELP");

    void* pmScaleRef = CloneWidgetRef(templateSelectorRef, "ru_photo_mode_capture_res");
    void* pmScaleIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_PHOTO_MODE_CAPTURE_RES",
        "ID_RU_PHOTO_MODE_CAPTURE_RES_HELP");

    void* pmCropRef = CloneWidgetRef(templateSelectorRef, "ru_photo_mode_crop_guide");
    void* pmCropIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_PHOTO_MODE_CROP_GUIDE",
        "ID_RU_PHOTO_MODE_CROP_GUIDE_HELP");

    if (!impulseRef || !impulseIface || !skipIntroRef || !skipIntroIface || !spPauseRef || !spPauseIface ||
        !pmEnableRef || !pmEnableIface || !pmButtonRef || !pmButtonIface ||
        !pmScaleRef || !pmScaleIface || !pmCropRef || !pmCropIface) {
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::ImpulseTriggers)]       = impulseIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::SkipIntro)]             = skipIntroIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::SinglePlayerPause)]     = spPauseIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::PhotoModeEnable)]       = pmEnableIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::PhotoModeButton)]       = pmButtonIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::PhotoModeCaptureScale)] = pmScaleIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::PhotoModeCropToGuide)]  = pmCropIface;
    ReleaseSRWLockExclusive(&g_uiLock);

    // Insert custom rows immediately before reset_to_default
    auto insertPos = menuItemLinks.end();
    for (auto it = menuItemLinks.begin(); it != menuItemLinks.end(); ++it) {
        if (it->target == resetRowRef) {
            insertPos = it;
            break;
        }
    }
    const fb::LinkConnection customMenuLinks[] = {
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(impulseRef),   kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(skipIntroRef), kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(spPauseRef),   kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(pmEnableRef),  kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(pmButtonRef),  kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(pmScaleRef),   kLink_MenuItems, 0},
        {reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(pmCropRef),    kLink_MenuItems, 0},
    };
    menuItemLinks.insert(insertPos, std::begin(customMenuLinks), std::end(customMenuLinks));

    // Repack OffsetY = 4.0f + 72.0f * i across all Gameplay rows (scrollable > 9 rows)
    for (size_t i = 0; i < menuItemLinks.size(); ++i) {
        if (menuItemLinks[i].target) {
            const float offsetY = 4.0f + 72.0f * static_cast<float>(i);
            WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(menuItemLinks[i].target) + 0x138, offsetY);
        }
    }

    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(impulseRef),
        static_cast<fb::DataContainer*>(impulseIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(skipIntroRef),
        static_cast<fb::DataContainer*>(skipIntroIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(spPauseRef),
        static_cast<fb::DataContainer*>(spPauseIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(pmEnableRef),
        static_cast<fb::DataContainer*>(pmEnableIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(pmButtonRef),
        static_cast<fb::DataContainer*>(pmButtonIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(pmScaleRef),
        static_cast<fb::DataContainer*>(pmScaleIface),
        kLink_Interface,
        0,
    });
    otherLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(pmCropRef),
        static_cast<fb::DataContainer*>(pmCropIface),
        kLink_Interface,
        0,
    });

    std::vector<fb::LinkConnection> newLinks;
    newLinks.reserve(menuItemLinks.size() + otherLinks.size());
    newLinks.insert(newLinks.end(), menuItemLinks.begin(), menuItemLinks.end());
    newLinks.insert(newLinks.end(), otherLinks.begin(), otherLinks.end());

    std::vector<void*> newElems(layerElems, layerElems + elemCount);
    newElems.push_back(impulseRef);
    newElems.push_back(skipIntroRef);
    newElems.push_back(spPauseRef);
    newElems.push_back(pmEnableRef);
    newElems.push_back(pmButtonRef);
    newElems.push_back(pmScaleRef);
    newElems.push_back(pmCropRef);

    std::vector<void*> newComps(comps, comps + compCount);
    newComps.push_back(impulseIface);
    newComps.push_back(skipIntroIface);
    newComps.push_back(spPauseIface);
    newComps.push_back(pmEnableIface);
    newComps.push_back(pmButtonIface);
    newComps.push_back(pmScaleIface);
    newComps.push_back(pmCropIface);

    std::vector<fb::PropertyConnection> newProps;
    newProps.reserve(propCount + menuItemLinks.size() * 2);
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (seqEntityData && pc.source == seqEntityData &&
            (pc.targetFieldId == kProp_Flash || pc.targetFieldId == kProp_Alpha || pc.targetFieldId == kProp_WidgetAlpha)) {
            continue;
        }
        newProps.push_back(pc);
    }

    std::vector<fb::DataContainer*> orderedGameplayRows;
    orderedGameplayRows.reserve(menuItemLinks.size());
    for (const auto& lc : menuItemLinks) {
        if (lc.target) {
            orderedGameplayRows.push_back(lc.target);
        }
    }
    AppendCascadeSequenceConnections(seqEntityData, orderedGameplayRows, newProps);

    std::vector<EventConnection> newEvents;
    if (eventCount > 0 && origEvents) {
        newEvents.assign(origEvents, origEvents + eventCount);
    }
    SynthesizeGameplayScrollSchematic(
        subMenuObj,
        seqEntityData,
        orderedGameplayRows,
        newElems,
        newComps,
        newLinks,
        newProps,
        newEvents);

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, AllocFbArray(newElems.data(), newElems.size()));
    WriteFieldSafe<void**>(subMenuObj + 0x30, AllocFbArray(newComps.data(), newComps.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(newLinks.data(), newLinks.size()));
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, AllocFbArray(newProps.data(), newProps.size()));
    if (!newEvents.empty()) {
        WriteFieldSafe<EventConnection*>(bpAddr + 0x38, AllocFbArray(newEvents.data(), newEvents.size()));
    }

    log::Info("SettingsMenuMod: added RU Gameplay & Photo Mode rows to GAME settings (%zu rows).", menuItemLinks.size());
}

// ============================================================================
// 3. Patch PC SETTINGS (UI/Menu/Settings/SubMenuSettingsDisplayWidget)
// ============================================================================

void PatchSubMenuSettingsDisplayWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleAddr(subMenuObj)) {
        return;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(subMenuObj + 0x20, layers);
    void* const* comps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(subMenuObj + 0x30, comps);
    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, origProps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, origEvents);

    if (layerCount == 0 || !layers || !layers[0] || compCount == 0 || !comps ||
        propCount == 0 || !origProps || linkCount == 0 || !origLinks || eventCount == 0 || !origEvents) {
        return;
    }

    const auto buttonsLayerAddr = reinterpret_cast<uintptr_t>(layers[0]);
    void* const* layerElems = nullptr;
    const size_t elemCount = ReadFbArraySpan<void*>(buttonsLayerAddr + 0x20, layerElems);
    if (elemCount < 2 || !layerElems) {
        return;
    }

    // Locate vanilla row references by InstanceName
    auto findVanillaRow = [&](const char* name) -> fb::DataContainer* {
        for (size_t i = 0; i < linkCount; ++i) {
            if (origLinks[i].source == reinterpret_cast<const void*>(subMenuObj) &&
                origLinks[i].sourceFieldId == kLink_MenuItems && origLinks[i].target) {
                const char* instName = nullptr;
                if (SafeReadCStr(reinterpret_cast<uintptr_t>(origLinks[i].target) + 0x100, instName) &&
                    instName && std::strcmp(instName, name) == 0) {
                    return origLinks[i].target;
                }
            }
        }
        return nullptr;
    };

    fb::DataContainer* rowScreenRes   = findVanillaRow("screen_resolution");
    fb::DataContainer* rowFullScreen  = findVanillaRow("full_screen");
    fb::DataContainer* rowGamma       = findVanillaRow("gamma_correction");
    fb::DataContainer* rowShadowLevel = findVanillaRow("shadow_level");
    fb::DataContainer* rowHeadlights  = findVanillaRow("headlight_shadows");
    fb::DataContainer* rowReflection  = findVanillaRow("reflection_quality");
    fb::DataContainer* rowEffects     = findVanillaRow("effects_quality");
    fb::DataContainer* rowAmbientOcc  = findVanillaRow("ambient_occlusion");
    fb::DataContainer* rowMotionBlur  = findVanillaRow("motion_blur");
    fb::DataContainer* rowReset       = findVanillaRow("reset_to_default");

    if (!rowScreenRes || !rowFullScreen || !rowGamma || !rowShadowLevel || !rowReset) {
        return;
    }

    // Locate interface templates, VecBuilder, Sequence, MenuModified Bool, FullScreen OnOff/Bool, and 5 EventSplitters
    const void* templateListIface   = nullptr;
    const void* templateSliderIface = nullptr;
    const void* fullScreenOldIface  = nullptr;
    const void* motionBlurIface     = nullptr;

    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if (lc.sourceFieldId != kLink_Interface || !lc.target) {
            continue;
        }
        if (lc.source == rowShadowLevel) {
            templateListIface = lc.target;
        } else if (lc.source == rowGamma) {
            templateSliderIface = lc.target;
        } else if (lc.source == rowFullScreen) {
            fullScreenOldIface = lc.target;
        } else if (lc.source == rowMotionBlur) {
            motionBlurIface = lc.target;
        } else if (lc.source == rowScreenRes) {
            g_screenResIfaceData.store(lc.target, std::memory_order_release);
        }
    }
    if (!templateListIface || !templateSliderIface) {
        return;
    }
    if (mem::IsMemoryReadable(reinterpret_cast<uintptr_t>(templateListIface), sizeof(g_templateListIfaceBytes))) {
        std::memcpy(g_templateListIfaceBytes, templateListIface, sizeof(g_templateListIfaceBytes));
        g_hasTemplateListIfaceSnapshot.store(true, std::memory_order_release);
    }

    fb::DataContainer* vecBuilderData = nullptr;
    fb::DataContainer* seqEntityData  = nullptr;
    fb::DataContainer* menuModBool    = nullptr;
    const void* templateEnumEntity    = nullptr;
    const void* fullScreenOldBoolEnt  = nullptr;

    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.sourceFieldId == kProp_Vec3 && pc.targetFieldId == kProp_PositionOffset) {
            vecBuilderData = pc.source;
        } else if (pc.targetFieldId == kProp_Flash && pc.source != nullptr) {
            seqEntityData = pc.source;
        } else if (pc.target == reinterpret_cast<const void*>(subMenuObj) && pc.targetFieldId == kProp_MenuModified) {
            menuModBool = pc.source;
        } else if (pc.sourceFieldId == kProp_EnumDisplayString && pc.targetFieldId == kProp_Value &&
                   pc.source != nullptr && pc.target != nullptr) {
            if (pc.target == templateListIface) {
                templateEnumEntity = pc.source;
            }
            uintptr_t enumOptPtr = 0;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(pc.source) + 0x18, enumOptPtr) && IsPlausibleAddr(enumOptPtr)) {
                RegisterEnumSelectorBinding(pc.target, reinterpret_cast<const void*>(enumOptPtr));
            }
        } else if (fullScreenOldIface && pc.target == fullScreenOldIface && pc.sourceFieldId == kProp_Value) {
            fullScreenOldBoolEnt = pc.source;
        } else if (motionBlurIface && pc.target == motionBlurIface && pc.sourceFieldId == kProp_Value && pc.source != nullptr) {
            g_displayAnchorBoolData.store(pc.source, std::memory_order_release);
            uintptr_t mbOptPtr = 0;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(pc.source) + 0x18, mbOptPtr) && IsPlausibleAddr(mbOptPtr)) {
                g_displayAnchorOptionAsset.store(reinterpret_cast<const void*>(mbOptPtr), std::memory_order_release);
            }
        }
    }
    if (!vecBuilderData || !seqEntityData || !menuModBool) {
        return;
    }

    CaptureDisplayScrollTemplate(
        subMenuObj,
        seqEntityData,
        origProps,
        propCount,
        origLinks,
        linkCount,
        origEvents,
        eventCount);

    // Locate the 5 EventSplitters (Snapshot, Apply x2 [Obj31 & Obj32], Revert, RestoreDefault)
    std::vector<fb::DataContainer*> snapshotSplitters;
    std::vector<fb::DataContainer*> applySplitters;
    std::vector<fb::DataContainer*> revertSplitters;
    std::vector<fb::DataContainer*> restoreSplitters;
    if (templateEnumEntity) {
        for (size_t i = 0; i < eventCount; ++i) {
            const auto& ec = origEvents[i];
            if (ec.target != templateEnumEntity || ec.sourceEvent.id != kEvent_SplitterOut || !ec.source) {
                continue;
            }
            if (ec.targetEvent.id == kEvent_Snapshot) {
                snapshotSplitters.push_back(ec.source);
            } else if (ec.targetEvent.id == kEvent_Apply) {
                applySplitters.push_back(ec.source);
            } else if (ec.targetEvent.id == kEvent_Revert) {
                revertSplitters.push_back(ec.source);
            } else if (ec.targetEvent.id == kEvent_RestoreDefault) {
                restoreSplitters.push_back(ec.source);
            }
        }
    }

    // Resolve & patch hidden Frostbite ProfileOptionDataEnum assets + AmbientOcclusion 4th tier
    void* texQualityOpt   = FindRenderProfileOptionDataSeh("TextureQuality");
    void* meshQualityOpt  = FindRenderProfileOptionDataSeh("MeshQuality");
    void* terrainQualOpt  = FindRenderProfileOptionDataSeh("TerrainQuality");
    void* undergrowthOpt  = FindRenderProfileOptionDataSeh("UndergrowthQuality");
    void* ambientOccOpt   = FindRenderProfileOptionDataSeh("AmbientOcclusion");

    PatchRenderEnumItemsDefaultUltra(meshQualityOpt);
    PatchRenderEnumItemsDefaultUltra(undergrowthOpt);
    PatchAmbientOcclusionFourthTier(ambientOccOpt);

    // Build custom row widgets & interface DataContainers
    void* windowModeIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_WINDOW_MODE", "ID_RU_WINDOW_MODE_HELP");

    void* vsyncRef   = CloneWidgetRef(rowShadowLevel, "ru_vsync");
    void* vsyncIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_VSYNC", "ID_RU_VSYNC_HELP");

    void* fpsRef   = CloneWidgetRef(rowShadowLevel, "ru_limit_fps");
    void* fpsIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_LIMIT_FPS", "ID_RU_LIMIT_FPS_HELP");

    uintptr_t origSliderBp = 0;
    (void)SafeReadPtr(reinterpret_cast<uintptr_t>(rowGamma) + 0x18, origSliderBp);
    void* clonedSliderBp = BuildResolutionScaleSliderBlueprint(reinterpret_cast<const void*>(origSliderBp));
    void* resScaleRef = CloneWidgetRef(rowGamma, "ru_resolution_scale", clonedSliderBp);
    void* resScaleIface = CloneDataContainer(templateSliderIface, 0x38);
    if (resScaleIface) {
        const auto rsiAddr = reinterpret_cast<uintptr_t>(resScaleIface);
        *reinterpret_cast<const char**>(rsiAddr + 0x18) = "ID_RU_RESOLUTION_SCALE";
        *reinterpret_cast<const char**>(rsiAddr + 0x20) = "ID_RU_RESOLUTION_SCALE_HELP";
        *reinterpret_cast<float*>(rsiAddr + 0x28) = 0.0f; // Min (Quirk #1: must be 0.0..1.0)
        *reinterpret_cast<float*>(rsiAddr + 0x2C) = 1.0f; // Max
        *reinterpret_cast<float*>(rsiAddr + 0x30) = ScalePercentToNormalized(Config::Get().resolutionScale);
    }

    void* presetRef   = CloneWidgetRef(rowShadowLevel, "ru_graphics_preset");
    void* presetIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_GRAPHICS_PRESET", "ID_RU_GRAPHICS_PRESET_HELP");

    void* aaRef   = CloneWidgetRef(rowShadowLevel, "ru_antialiasing");
    void* aaIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_ANTIALIASING", "ID_RU_ANTIALIASING_HELP");

    if (!windowModeIface || !vsyncRef || !vsyncIface || !fpsRef || !fpsIface ||
        !resScaleRef || !resScaleIface || !presetRef || !presetIface || !aaRef || !aaIface) {
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::WindowMode)]     = windowModeIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::VSync)]          = vsyncIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::LimitFps)]       = fpsIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::GraphicsPreset)] = presetIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AntiAliasing)]   = aaIface;
    ReleaseSRWLockExclusive(&g_uiLock);
    g_resScaleIfaceData.store(resScaleIface, std::memory_order_release);

    SyncStagedStateFromLiveConfig();

    std::vector<void*> addedElemRefs{vsyncRef, fpsRef, resScaleRef, presetRef, aaRef};
    std::vector<void*> addedComps{windowModeIface, vsyncIface, fpsIface, resScaleIface, presetIface, aaIface};

    std::vector<fb::PropertyConnection> newProps;
    newProps.reserve(propCount + 56);
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (fullScreenOldIface &&
            (pc.source == fullScreenOldIface || pc.target == fullScreenOldIface)) {
            continue;
        }
        if (seqEntityData && pc.source == seqEntityData &&
            (pc.targetFieldId == kProp_Flash || pc.targetFieldId == kProp_Alpha || pc.targetFieldId == kProp_WidgetAlpha)) {
            continue;
        }
        newProps.push_back(pc);
    }

    std::vector<EventConnection> newEvents;
    newEvents.reserve(eventCount + 64);
    for (size_t i = 0; i < eventCount; ++i) {
        // Disconnect vanilla full_screen OnOff & FullscreenEnabled ProfileOptionEntityBool so
        // vanilla Revert / RestoreDefault never forces FullscreenEnabled = 1 over Borderless!
        if ((fullScreenOldIface &&
             (origEvents[i].source == fullScreenOldIface || origEvents[i].target == fullScreenOldIface)) ||
            (fullScreenOldBoolEnt &&
             (origEvents[i].source == fullScreenOldBoolEnt || origEvents[i].target == fullScreenOldBoolEnt))) {
            continue;
        }
        newEvents.push_back(origEvents[i]);
    }

    std::vector<fb::LinkConnection> nonMenuLinks;
    nonMenuLinks.reserve(linkCount + 16);
    for (size_t i = 0; i < linkCount; ++i) {
        if (origLinks[i].source == reinterpret_cast<const void*>(subMenuObj) &&
            origLinks[i].sourceFieldId == kLink_MenuItems) {
            continue;
        }
        if (origLinks[i].source == rowFullScreen && origLinks[i].sourceFieldId == kLink_Interface) {
            nonMenuLinks.push_back(fb::LinkConnection{
                rowFullScreen,
                static_cast<fb::DataContainer*>(windowModeIface),
                kLink_Interface,
                0,
            });
            continue;
        }
        nonMenuLinks.push_back(origLinks[i]);
    }

    auto wireNewRowScrollOffset = [&](void* rowRef) {
        newProps.push_back(fb::PropertyConnection{
            vecBuilderData,
            static_cast<fb::DataContainer*>(rowRef),
            kProp_Vec3,
            kProp_PositionOffset,
            false,
        });
    };

    auto wireSelectorModifiedEvents = [&](void* listIface) {
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(listIface),
            menuModBool,
            EventSpec{kEvent_SelectNext},
            EventSpec{kEvent_SetTrue},
            kEventTargetClient,
        });
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(listIface),
            menuModBool,
            EventSpec{kEvent_SelectPrevious},
            EventSpec{kEvent_SetTrue},
            kEventTargetClient,
        });
    };

    // Wire custom rows
    wireSelectorModifiedEvents(windowModeIface);

    for (auto [rowRef, listIface] : {
             std::pair{vsyncRef, vsyncIface},
             std::pair{fpsRef, fpsIface},
             std::pair{presetRef, presetIface},
             std::pair{aaRef, aaIface},
         }) {
        wireNewRowScrollOffset(rowRef);
        wireSelectorModifiedEvents(listIface);
        nonMenuLinks.push_back(fb::LinkConnection{
            static_cast<fb::DataContainer*>(rowRef),
            static_cast<fb::DataContainer*>(listIface),
            kLink_Interface,
            0,
        });
    }

    // Wire Resolution Scale slider
    wireNewRowScrollOffset(resScaleRef);
    nonMenuLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(resScaleRef),
        static_cast<fb::DataContainer*>(resScaleIface),
        kLink_Interface,
        0,
    });
    newEvents.push_back(EventConnection{
        static_cast<fb::DataContainer*>(resScaleIface),
        menuModBool,
        EventSpec{kEvent_SliderIncrease},
        EventSpec{kEvent_SetTrue},
        kEventTargetClient,
    });
    newEvents.push_back(EventConnection{
        static_cast<fb::DataContainer*>(resScaleIface),
        menuModBool,
        EventSpec{kEvent_SliderDecrease},
        EventSpec{kEvent_SetTrue},
        kEventTargetClient,
    });

    // Helper to build & wire unlocked Frostbite ProfileOptionDataEnum rows
    auto buildUnlockedQualityRow = [&](const char* instName,
                                       const char* labelSid,
                                       const char* helpSid,
                                       void* optAsset) -> fb::DataContainer* {
        if (!optAsset) {
            return nullptr;
        }
        void* rowRef = CloneWidgetRef(rowShadowLevel, instName);
        void* listIface = CreateSelectorListInterfaceData(templateListIface, 0x0A000000U, labelSid, helpSid);
        void* enumEnt = CreateProfileOptionEnumEntityData(templateEnumEntity, optAsset);
        if (!rowRef || !listIface || !enumEnt) {
            return nullptr;
        }

        RegisterEnumSelectorBinding(listIface, optAsset);

        addedElemRefs.push_back(rowRef);
        addedComps.push_back(listIface);
        addedComps.push_back(enumEnt);

        wireNewRowScrollOffset(rowRef);
        wireSelectorModifiedEvents(listIface);

        nonMenuLinks.push_back(fb::LinkConnection{
            static_cast<fb::DataContainer*>(rowRef),
            static_cast<fb::DataContainer*>(listIface),
            kLink_Interface,
            0,
        });
        newProps.push_back(fb::PropertyConnection{
            static_cast<fb::DataContainer*>(enumEnt),
            static_cast<fb::DataContainer*>(listIface),
            kProp_EnumDisplayString,
            kProp_Value,
            false,
        });
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(listIface),
            static_cast<fb::DataContainer*>(enumEnt),
            EventSpec{kEvent_SelectNext},
            EventSpec{kEvent_EnumNext},
            kEventTargetClient,
        });
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(listIface),
            static_cast<fb::DataContainer*>(enumEnt),
            EventSpec{kEvent_SelectPrevious},
            EventSpec{kEvent_EnumPrevious},
            kEventTargetClient,
        });

        for (fb::DataContainer* sp : snapshotSplitters) {
            newEvents.push_back(EventConnection{
                sp, static_cast<fb::DataContainer*>(enumEnt),
                EventSpec{kEvent_SplitterOut}, EventSpec{kEvent_Snapshot}, kEventTargetClient});
        }
        for (fb::DataContainer* sp : applySplitters) {
            newEvents.push_back(EventConnection{
                sp, static_cast<fb::DataContainer*>(enumEnt),
                EventSpec{kEvent_SplitterOut}, EventSpec{kEvent_Apply}, kEventTargetClient});
        }
        for (fb::DataContainer* sp : revertSplitters) {
            newEvents.push_back(EventConnection{
                sp, static_cast<fb::DataContainer*>(enumEnt),
                EventSpec{kEvent_SplitterOut}, EventSpec{kEvent_Revert}, kEventTargetClient});
        }
        for (fb::DataContainer* sp : restoreSplitters) {
            newEvents.push_back(EventConnection{
                sp, static_cast<fb::DataContainer*>(enumEnt),
                EventSpec{kEvent_SplitterOut}, EventSpec{kEvent_RestoreDefault}, kEventTargetClient});
        }

        return static_cast<fb::DataContainer*>(rowRef);
    };

    fb::DataContainer* rowTexQuality = buildUnlockedQualityRow(
        "ru_texture_quality", "ID_RU_TEXTURE_QUALITY", "ID_RU_TEXTURE_QUALITY_HELP", texQualityOpt);
    fb::DataContainer* rowMeshQuality = buildUnlockedQualityRow(
        "ru_mesh_quality", "ID_RU_MESH_QUALITY", "ID_RU_MESH_QUALITY_HELP", meshQualityOpt);
    fb::DataContainer* rowTerrainQuality = buildUnlockedQualityRow(
        "ru_terrain_quality", "ID_RU_TERRAIN_QUALITY", "ID_RU_TERRAIN_QUALITY_HELP", terrainQualOpt);
    fb::DataContainer* rowUndergrowthQuality = buildUnlockedQualityRow(
        "ru_undergrowth_quality", "ID_RU_UNDERGROWTH_QUALITY", "ID_RU_UNDERGROWTH_QUALITY_HELP", undergrowthOpt);

    // Exact 19-row PC-first layout (with Graphics Preset at top of the Graphics Quality block)
    fb::DataContainer* const desiredRows[] = {
        rowScreenRes,                                        // 1. Screen Resolution
        rowFullScreen,                                       // 2. Window Mode
        static_cast<fb::DataContainer*>(vsyncRef),           // 3. VSync
        static_cast<fb::DataContainer*>(fpsRef),             // 4. Limit FPS
        static_cast<fb::DataContainer*>(resScaleRef),        // 5. Resolution Scale
        rowGamma,                                            // 6. Gamma Correction
        static_cast<fb::DataContainer*>(presetRef),          // 7. Graphics Preset
        static_cast<fb::DataContainer*>(aaRef),              // 8. Anti-Aliasing
        rowTexQuality,                                       // 9. Texture Quality
        rowMeshQuality,                                      // 10. Mesh Quality
        rowShadowLevel,                                      // 11. Lighting Quality
        rowHeadlights,                                       // 12. Headlight Shadows
        rowReflection,                                       // 13. Reflection Quality
        rowEffects,                                          // 14. Effects Quality
        rowTerrainQuality,                                   // 15. Terrain Quality
        rowUndergrowthQuality,                               // 16. Undergrowth Quality
        rowAmbientOcc,                                       // 17. Ambient Occlusion
        rowMotionBlur,                                       // 18. Motion Blur
        rowReset,                                            // 19. Reset to Default
    };

    std::vector<fb::LinkConnection> finalLinks;
    finalLinks.reserve(std::size(desiredRows) + nonMenuLinks.size());
    std::vector<fb::DataContainer*> orderedDisplayRows;
    orderedDisplayRows.reserve(std::size(desiredRows));
    size_t visibleIdx = 0;
    for (fb::DataContainer* row : desiredRows) {
        if (!row) {
            continue;
        }
        const float offsetY = 4.0f + 72.0f * static_cast<float>(visibleIdx++);
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(row) + 0x138, offsetY);
        orderedDisplayRows.push_back(row);
        finalLinks.push_back(fb::LinkConnection{
            reinterpret_cast<fb::DataContainer*>(subMenuObj),
            row,
            kLink_MenuItems,
            0,
        });
    }
    finalLinks.insert(finalLinks.end(), nonMenuLinks.begin(), nonMenuLinks.end());

    AppendCascadeSequenceConnections(seqEntityData, orderedDisplayRows, newProps);

    // Keep TopArrow & BottomArrow (the last 2 bitmap elements in Buttons.Elements) on top at the end
    std::vector<void*> newElems;
    newElems.reserve(elemCount + addedElemRefs.size());
    const size_t insertBeforeArrows = (elemCount >= 2) ? (elemCount - 2) : elemCount;
    for (size_t i = 0; i < insertBeforeArrows; ++i) {
        newElems.push_back(layerElems[i]);
    }
    newElems.insert(newElems.end(), addedElemRefs.begin(), addedElemRefs.end());
    for (size_t i = insertBeforeArrows; i < elemCount; ++i) {
        newElems.push_back(layerElems[i]);
    }

    std::vector<void*> newComps(comps, comps + compCount);
    newComps.insert(newComps.end(), addedComps.begin(), addedComps.end());

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, AllocFbArray(newElems.data(), newElems.size()));
    WriteFieldSafe<void**>(subMenuObj + 0x30, AllocFbArray(newComps.data(), newComps.size()));
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, AllocFbArray(newProps.data(), newProps.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(finalLinks.data(), finalLinks.size()));
    WriteFieldSafe<EventConnection*>(bpAddr + 0x38, AllocFbArray(newEvents.data(), newEvents.size()));

    log::Info("SettingsMenuMod: rebuilt PC SETTINGS with %zu ordered rows.", visibleIdx);
}

// ============================================================================
// 3b. Patch AUDIO Settings (UI/Menu/Settings/SubMenuSettingsAudioWidget)
// ============================================================================

void PatchSubMenuSettingsAudioWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleAddr(subMenuObj)) {
        return;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(subMenuObj + 0x20, layers);
    void* const* comps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(subMenuObj + 0x30, comps);
    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, origProps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, origEvents);

    if (layerCount == 0 || !layers || !layers[0] || compCount == 0 || !comps || linkCount == 0 || !origLinks) {
        return;
    }

    const auto buttonsLayerAddr = reinterpret_cast<uintptr_t>(layers[0]);
    void* const* layerElems = nullptr;
    const size_t elemCount = ReadFbArraySpan<void*>(buttonsLayerAddr + 0x20, layerElems);
    if (elemCount == 0 || !layerElems) {
        return;
    }

    fb::DataContainer* rowMusicVol    = nullptr;
    fb::DataContainer* rowFxVol       = nullptr;
    fb::DataContainer* rowDynamics    = nullptr;
    fb::DataContainer* rowShuffle     = nullptr;
    fb::DataContainer* rowVoiceEnable = nullptr;
    fb::DataContainer* rowVoiceIn     = nullptr;
    fb::DataContainer* rowVoiceOut    = nullptr;
    fb::DataContainer* rowReset       = nullptr;

    std::vector<fb::DataContainer*> origMenuRows;
    std::vector<fb::LinkConnection> nonMenuLinks;
    nonMenuLinks.reserve(linkCount + 4);

    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if (lc.source == reinterpret_cast<const void*>(subMenuObj) && lc.sourceFieldId == kLink_MenuItems) {
            if (lc.target) {
                origMenuRows.push_back(lc.target);
                const char* instName = nullptr;
                if (SafeReadCStr(reinterpret_cast<uintptr_t>(lc.target) + 0x100, instName) && instName) {
                    if (std::strcmp(instName, "music_volume") == 0) {
                        rowMusicVol = lc.target;
                    } else if (std::strcmp(instName, "fx_volume") == 0) {
                        rowFxVol = lc.target;
                    } else if (std::strcmp(instName, "dynamics") == 0) {
                        rowDynamics = lc.target;
                    } else if (std::strcmp(instName, "shuffle_music") == 0) {
                        rowShuffle = lc.target;
                    } else if (std::strcmp(instName, "voice_enable") == 0) {
                        rowVoiceEnable = lc.target;
                    } else if (std::strcmp(instName, "voice_input_device") == 0) {
                        rowVoiceIn = lc.target;
                    } else if (std::strcmp(instName, "voice_output_device") == 0) {
                        rowVoiceOut = lc.target;
                    } else if (std::strcmp(instName, "reset_to_default") == 0) {
                        rowReset = lc.target;
                    }
                }
            }
        } else {
            nonMenuLinks.push_back(lc);
        }
    }

    const fb::DataContainer* selectorTemplateRef = rowVoiceEnable ? rowVoiceEnable : rowShuffle;
    if (!rowMusicVol || !rowFxVol || !rowDynamics || !selectorTemplateRef || !rowReset) {
        return;
    }

    const void* musicSliderIface = nullptr;
    const void* templateAudioListIface = nullptr;
    uint32_t fallbackIfaceFlags = 0x0A000000U;
    for (const auto& lc : nonMenuLinks) {
        if (lc.sourceFieldId != kLink_Interface || !lc.target) {
            continue;
        }
        if (lc.source == rowMusicVol) {
            musicSliderIface = lc.target;
        } else if ((lc.source == rowVoiceIn || lc.source == rowVoiceOut) && !templateAudioListIface) {
            templateAudioListIface = lc.target;
            (void)SafeReadU32(reinterpret_cast<uintptr_t>(lc.target) + 0x10, fallbackIfaceFlags);
        }
    }
    if (!musicSliderIface) {
        return;
    }
    if (!templateAudioListIface && g_hasTemplateListIfaceSnapshot.load(std::memory_order_acquire)) {
        templateAudioListIface = static_cast<const void*>(g_templateListIfaceBytes);
    }

    fb::DataContainer* seqEntityData = nullptr;
    fb::DataContainer* vecBuilderData = nullptr;
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.targetFieldId == kProp_Flash && pc.source != nullptr && !seqEntityData) {
            seqEntityData = pc.source;
        } else if (pc.sourceFieldId == kProp_Vec3 && pc.targetFieldId == kProp_PositionOffset && !vecBuilderData) {
            vecBuilderData = pc.source;
        }
    }

    // Record Obj[56] VoipEnabled (Category == 0 GstAudio) receiving RestoreDefault (0x4B4ED1A6)
    for (size_t i = 0; i < eventCount; ++i) {
        if (origEvents[i].sourceEvent.id == kEvent_SplitterOut &&
            origEvents[i].targetEvent.id == kEvent_RestoreDefault &&
            origEvents[i].target != nullptr) {
            uintptr_t optPtr = 0;
            int32_t cat = -1;
            const char* uid = nullptr;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(origEvents[i].target) + 0x18, optPtr) &&
                IsPlausibleAddr(optPtr) && SafeReadI32(optPtr + 0x20, cat) && cat == 0 &&
                SafeReadCStr(optPtr + 0x18, uid) && uid && std::strcmp(uid, "VoipEnabled") == 0) {
                g_audioAnchorBoolData.store(origEvents[i].target, std::memory_order_release);
                g_audioAnchorOptionAsset.store(reinterpret_cast<const void*>(optPtr), std::memory_order_release);
                break;
            }
        }
    }

    const Config liveCfg = Config::Get();

    void* masterVolRef = CloneWidgetRef(rowMusicVol, "ru_master_volume");
    void* masterVolIface = CloneDataContainer(musicSliderIface, 0x38);
    if (masterVolIface) {
        const auto mviAddr = reinterpret_cast<uintptr_t>(masterVolIface);
        *reinterpret_cast<const char**>(mviAddr + 0x18) = "ID_MENU_CONTENT_AUDIO_MASTERVOL";
        *reinterpret_cast<const char**>(mviAddr + 0x20) = "ID_MENU_CONTENT_AUDIO_MASTERVOL_HELPTEXT";
        *reinterpret_cast<float*>(mviAddr + 0x28) = 0.0f;
        *reinterpret_cast<float*>(mviAddr + 0x2C) = 1.0f;
        *reinterpret_cast<float*>(mviAddr + 0x30) = MasterVolumeToSliderNorm(liveCfg.masterVolume);
    }

    void* speakersRef = CloneWidgetRef(selectorTemplateRef, "ru_speakers");
    void* speakersIface = CreateSelectorListInterfaceData(
        templateAudioListIface,
        fallbackIfaceFlags,
        "ID_MENU_CONTENT_AUDIO_SPEAKERS",
        "ID_RU_AUDIO_SPEAKERS_HELP");

    if (!masterVolRef || !masterVolIface || !speakersRef || !speakersIface) {
        return;
    }

    // Copy exact Win32/SP/MP InclusionSettings from music_volume so Speakers is visible offline & online
    std::memcpy(
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(speakersRef) + 0x110),
        reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(rowMusicVol) + 0x110),
        0x18);
    *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(speakersRef) + 0x118) = 1;
    *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(speakersRef) + 0x119) = 1;
    *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(speakersRef) + 0x11A) = 1;

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AudioSpeakers)] = speakersIface;
    ReleaseSRWLockExclusive(&g_uiLock);
    g_masterVolIfaceData.store(masterVolIface, std::memory_order_release);

    ApplyAudioSettingsLive();

    // 8 Win32 rows (<= VisibleButtonCount = 9), keeping hidden console-only rows untouched at tail
    fb::DataContainer* const desiredWin32Rows[] = {
        static_cast<fb::DataContainer*>(masterVolRef), // 1. Master Volume
        rowMusicVol,                                   // 2. Music Volume
        rowFxVol,                                      // 3. SFX Volume
        static_cast<fb::DataContainer*>(speakersRef),  // 4. Speakers
        rowDynamics,                                   // 5. Dynamics
        rowVoiceIn,                                    // 6. Voice Chat Input Device
        rowVoiceOut,                                   // 7. Voice Chat Output Device
        rowReset,                                      // 8. Reset to Default
    };

    std::vector<fb::DataContainer*> orderedWin32Rows;
    orderedWin32Rows.reserve(std::size(desiredWin32Rows));
    std::vector<fb::LinkConnection> finalLinks;
    finalLinks.reserve(origMenuRows.size() + 2 + nonMenuLinks.size() + 2);

    size_t visibleIdx = 0;
    for (fb::DataContainer* row : desiredWin32Rows) {
        if (!row) {
            continue;
        }
        const float offsetY = 4.0f + 72.0f * static_cast<float>(visibleIdx++);
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(row) + 0x138, offsetY);
        orderedWin32Rows.push_back(row);
        finalLinks.push_back(fb::LinkConnection{
            reinterpret_cast<fb::DataContainer*>(subMenuObj),
            row,
            kLink_MenuItems,
            0,
        });
    }

    // Preserve any hidden console-only rows (soundtrack, shuffle_music, voice_enable) at tail
    for (fb::DataContainer* origRow : origMenuRows) {
        bool alreadyPlaced = false;
        for (fb::DataContainer* placed : orderedWin32Rows) {
            if (placed == origRow) {
                alreadyPlaced = true;
                break;
            }
        }
        if (!alreadyPlaced) {
            finalLinks.push_back(fb::LinkConnection{
                reinterpret_cast<fb::DataContainer*>(subMenuObj),
                origRow,
                kLink_MenuItems,
                0,
            });
        }
    }

    nonMenuLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(masterVolRef),
        static_cast<fb::DataContainer*>(masterVolIface),
        kLink_Interface,
        0,
    });
    nonMenuLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(speakersRef),
        static_cast<fb::DataContainer*>(speakersIface),
        kLink_Interface,
        0,
    });
    finalLinks.insert(finalLinks.end(), nonMenuLinks.begin(), nonMenuLinks.end());

    std::vector<fb::PropertyConnection> newProps;
    newProps.reserve(propCount + orderedWin32Rows.size() * 2 + 2);
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (seqEntityData && pc.source == seqEntityData &&
            (pc.targetFieldId == kProp_Flash || pc.targetFieldId == kProp_Alpha || pc.targetFieldId == kProp_WidgetAlpha)) {
            continue;
        }
        newProps.push_back(pc);
    }
    if (vecBuilderData) {
        for (void* rowRef : {masterVolRef, speakersRef}) {
            newProps.push_back(fb::PropertyConnection{
                vecBuilderData,
                static_cast<fb::DataContainer*>(rowRef),
                kProp_Vec3,
                kProp_PositionOffset,
                false,
            });
        }
    }
    AppendCascadeSequenceConnections(seqEntityData, orderedWin32Rows, newProps);

    std::vector<void*> newElems(layerElems, layerElems + elemCount);
    newElems.push_back(masterVolRef);
    newElems.push_back(speakersRef);

    std::vector<void*> newComps(comps, comps + compCount);
    newComps.push_back(masterVolIface);
    newComps.push_back(speakersIface);

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, AllocFbArray(newElems.data(), newElems.size()));
    WriteFieldSafe<void**>(subMenuObj + 0x30, AllocFbArray(newComps.data(), newComps.size()));
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, AllocFbArray(newProps.data(), newProps.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(finalLinks.data(), finalLinks.size()));

    log::Info("SettingsMenuMod: rebuilt AUDIO settings with Master Volume & Speakers (%zu Win32 rows).", visibleIdx);
}

// ============================================================================
// 4. Patch EXTRAS Easter Egg (SubMenuExtraWidget + SubMenuExtraContainerWidget)
// ============================================================================

void PatchSubMenuExtraWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    uintptr_t ifaceDesc  = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleAddr(subMenuObj) ||
        !SafeReadPtr(bpAddr + 0x28, ifaceDesc) || !IsPlausibleAddr(ifaceDesc)) {
        return;
    }

    void* const* comps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(subMenuObj + 0x30, comps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    if (compCount == 0 || !comps || linkCount == 0 || !origLinks) {
        return;
    }

    // Find CREDITS button (Obj[4], UIMenuButtonInterfaceWithInfoEntityData)
    const void* creditsBtn = nullptr;
    for (size_t i = 0; i < linkCount; ++i) {
        if (origLinks[i].source == reinterpret_cast<const void*>(subMenuObj) &&
            origLinks[i].sourceFieldId == kLink_ButtonInterfaces && origLinks[i].target) {
            const char* labelSid = nullptr;
            if (SafeReadCStr(reinterpret_cast<uintptr_t>(origLinks[i].target) + 0x18, labelSid) &&
                labelSid && std::strcmp(labelSid, "ID_MENU_BUTTON_CREDITS") == 0) {
                creditsBtn = origLinks[i].target;
                break;
            }
        }
    }
    if (!creditsBtn) {
        return;
    }

    void* unleashedBtn = CloneDataContainer(creditsBtn, 0x50);
    if (!unleashedBtn) {
        return;
    }
    const auto btnAddr = reinterpret_cast<uintptr_t>(unleashedBtn);
    *reinterpret_cast<const char**>(btnAddr + 0x18) = "ID_RU_EXTRAS_BTN";
    *reinterpret_cast<uint8_t*>(btnAddr + 0x38) = 1; // Included
    *reinterpret_cast<uint8_t*>(btnAddr + 0x39) = 1; // Visible (always visible offline & online)
    *reinterpret_cast<uint8_t*>(btnAddr + 0x3A) = 1; // Selectable
    *reinterpret_cast<uint8_t*>(btnAddr + 0x3B) = 0; // Locked
    *reinterpret_cast<uint8_t*>(btnAddr + 0x3C) = 0; // New
    *reinterpret_cast<const char**>(btnAddr + 0x40) = "ID_RU_EXTRAS_BTN_HELP";

    // Add kLink_RivalsUnleashed to InterfaceDescriptorData::OutputLinks (+0x30)
    const DynamicLink* origOutLinks = nullptr;
    const size_t outLinkCount = ReadFbArraySpan<DynamicLink>(ifaceDesc + 0x30, origOutLinks);
    std::vector<DynamicLink> newOutLinks;
    if (outLinkCount > 0 && origOutLinks) {
        newOutLinks.assign(origOutLinks, origOutLinks + outLinkCount);
    }
    newOutLinks.push_back(DynamicLink{kLink_RivalsUnleashed});
    WriteFieldSafe<DynamicLink*>(ifaceDesc + 0x30, AllocFbArray(newOutLinks.data(), newOutLinks.size()));

    // Insert ButtonInterfaces link right after CREDITS, plus SubMenu -> InterfaceDescriptorData
    std::vector<fb::LinkConnection> newLinks;
    newLinks.reserve(linkCount + 2);
    bool insertedAfterCredits = false;
    for (size_t i = 0; i < linkCount; ++i) {
        newLinks.push_back(origLinks[i]);
        if (!insertedAfterCredits &&
            origLinks[i].source == reinterpret_cast<const void*>(subMenuObj) &&
            origLinks[i].sourceFieldId == kLink_ButtonInterfaces &&
            origLinks[i].target == creditsBtn) {
            newLinks.push_back(fb::LinkConnection{
                reinterpret_cast<fb::DataContainer*>(subMenuObj),
                static_cast<fb::DataContainer*>(unleashedBtn),
                kLink_ButtonInterfaces,
                0,
            });
            insertedAfterCredits = true;
        }
    }
    if (!insertedAfterCredits) {
        newLinks.push_back(fb::LinkConnection{
            reinterpret_cast<fb::DataContainer*>(subMenuObj),
            static_cast<fb::DataContainer*>(unleashedBtn),
            kLink_ButtonInterfaces,
            0,
        });
    }
    newLinks.push_back(fb::LinkConnection{
        static_cast<fb::DataContainer*>(unleashedBtn),
        reinterpret_cast<fb::DataContainer*>(ifaceDesc),
        kLink_SubMenu,
        kLink_RivalsUnleashed,
    });

    std::vector<void*> newComps(comps, comps + compCount);
    newComps.push_back(unleashedBtn);

    WriteFieldSafe<void**>(subMenuObj + 0x30, AllocFbArray(newComps.data(), newComps.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(newLinks.data(), newLinks.size()));

    log::Info("SettingsMenuMod: added RIVALS UNLEASHED button to EXTRAS.");
}

void* FindGettingStartedBlueprintFromManualContainer(uintptr_t manualContainerBpAddr) noexcept {
    if (!IsPlausibleAddr(manualContainerBpAddr)) {
        return nullptr;
    }
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(manualContainerBpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return nullptr;
    }
    uintptr_t widgetRefVft = fb_patch::FindVtableForClass("UIElementWidgetReferenceEntityData");
    if (widgetRefVft == 0) {
        widgetRefVft = kVtableWidgetRefEntityData;
    }
    uintptr_t widgetBpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
    if (widgetBpVft == 0) {
        widgetBpVft = kVtableUIWidgetBlueprint;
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
            uintptr_t childBp = 0;
            uintptr_t childBpVft = 0;
            const char* bpName = nullptr;
            if (SafeReadPtr(elemAddr, elemVft) && elemVft == widgetRefVft &&
                SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleAddr(childBp) &&
                SafeReadPtr(childBp, childBpVft) && childBpVft == widgetBpVft &&
                SafeReadCStr(childBp + 0x10, bpName) && bpName) {
                if (std::strstr(bpName, "SubMenuManualGettingStartedWidget") != nullptr) {
                    return reinterpret_cast<void*>(childBp);
                }
            }
        }
    }
    return nullptr;
}

void* BuildRivalsUnleashedEasterEggBlueprint(const void* gettingStartedBp) noexcept {
    const auto srcBpAddr = reinterpret_cast<uintptr_t>(gettingStartedBp);
    uintptr_t srcSubMenu = 0;
    if (!IsPlausibleAddr(srcBpAddr) || !SafeReadPtr(srcBpAddr + 0x40, srcSubMenu) || !IsPlausibleAddr(srcSubMenu)) {
        return nullptr;
    }

    void* const* origLayers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(srcSubMenu + 0x20, origLayers);
    void* const* origComps = nullptr;
    const size_t compCount = ReadFbArraySpan<void*>(srcSubMenu + 0x30, origComps);
    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(srcBpAddr + 0x18, origProps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(srcBpAddr + 0x20, origLinks);
    const EventConnection* origEvents = nullptr;
    const size_t eventCount = ReadFbArraySpan<EventConnection>(srcBpAddr + 0x38, origEvents);

    if (layerCount == 0 || !origLayers || !origLayers[0] || compCount == 0 || !origComps ||
        linkCount == 0 || !origLinks) {
        return nullptr;
    }

    void* const* origElems = nullptr;
    const size_t elemCount = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(origLayers[0]) + 0x20, origElems);
    if (elemCount == 0 || !origElems || !origElems[0]) {
        return nullptr;
    }

    // Collect the 4 chapter button interfaces in link order
    std::vector<const void*> origBtns;
    for (size_t i = 0; i < linkCount; ++i) {
        if (origLinks[i].source == reinterpret_cast<const void*>(srcSubMenu) &&
            origLinks[i].sourceFieldId == kLink_ButtonInterfaces && origLinks[i].target) {
            origBtns.push_back(origLinks[i].target);
        }
    }
    if (origBtns.size() < 4) {
        return nullptr;
    }

    void* clonedBp = CloneDataContainer(gettingStartedBp, 0x48);
    void* clonedSubMenu = CloneDataContainer(reinterpret_cast<const void*>(srcSubMenu), 0xE0);
    void* clonedLayer = CloneDataContainer(origLayers[0], 0x68);
    void* clonedBtnListRef = CloneDataContainer(origElems[0], 0x170);
    if (!clonedBp || !clonedSubMenu || !clonedLayer || !clonedBtnListRef) {
        return nullptr;
    }

    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x10) =
        "UI/Menu/Settings/Manual/SubMenuRivalsUnleashedWidget";
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x40) = clonedSubMenu;

    const auto subAddr = reinterpret_cast<uintptr_t>(clonedSubMenu);
    *reinterpret_cast<const char**>(subAddr + 0xB8) = "ID_RU_EXTRAS_TITLE"; // HeadingStringId
    *reinterpret_cast<uint8_t*>(subAddr + 0xD0) = 1; // UseInstantReturnToParent = true

    constexpr struct ChapterDef {
        const char* titleSid;
        const char* bodySid;
    } kChapters[4] = {
        {"ID_RU_CH1_TITLE", "ID_RU_CH1_BODY"},
        {"ID_RU_CH2_TITLE", "ID_RU_CH2_BODY"},
        {"ID_RU_CH3_TITLE", "ID_RU_CH3_BODY"},
        {"ID_RU_CH4_TITLE", "ID_RU_CH4_BODY"},
    };

    void* clonedBtns[4]{};
    for (size_t i = 0; i < 4; ++i) {
        clonedBtns[i] = CloneDataContainer(origBtns[i], 0x50);
        if (!clonedBtns[i]) {
            return nullptr;
        }
        const auto bAddr = reinterpret_cast<uintptr_t>(clonedBtns[i]);
        *reinterpret_cast<const char**>(bAddr + 0x18) = kChapters[i].titleSid;
        *reinterpret_cast<uint8_t*>(bAddr + 0x38) = 1; // Included
        *reinterpret_cast<uint8_t*>(bAddr + 0x39) = 1; // Visible
        *reinterpret_cast<uint8_t*>(bAddr + 0x3A) = 1; // Selectable
        *reinterpret_cast<uint8_t*>(bAddr + 0x3B) = 0; // Locked
        *reinterpret_cast<uint8_t*>(bAddr + 0x3C) = 0; // New
        *reinterpret_cast<const char**>(bAddr + 0x40) = kChapters[i].bodySid;
    }

    auto remapPtr = [&](fb::DataContainer* p) -> fb::DataContainer* {
        const void* raw = p;
        if (raw == reinterpret_cast<const void*>(srcSubMenu)) {
            return static_cast<fb::DataContainer*>(clonedSubMenu);
        }
        if (raw == origLayers[0]) {
            return static_cast<fb::DataContainer*>(clonedLayer);
        }
        if (raw == origElems[0]) {
            return static_cast<fb::DataContainer*>(clonedBtnListRef);
        }
        for (size_t i = 0; i < 4; ++i) {
            if (raw == origBtns[i]) {
                return static_cast<fb::DataContainer*>(clonedBtns[i]);
            }
        }
        return p;
    };

    void* singleElem[1]{clonedBtnListRef};
    void* singleLayer[1]{clonedLayer};
    *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(clonedLayer) + 0x20) = AllocFbArray(singleElem, 1);
    *reinterpret_cast<void***>(subAddr + 0x20) = AllocFbArray(singleLayer, 1);

    std::vector<void*> newComps(origComps, origComps + compCount);
    for (void*& c : newComps) {
        c = remapPtr(static_cast<fb::DataContainer*>(c));
    }
    *reinterpret_cast<void***>(subAddr + 0x30) = AllocFbArray(newComps.data(), newComps.size());

    if (propCount > 0 && origProps) {
        std::vector<fb::PropertyConnection> newProps(origProps, origProps + propCount);
        for (auto& pc : newProps) {
            pc.source = remapPtr(pc.source);
            pc.target = remapPtr(pc.target);
        }
        *reinterpret_cast<fb::PropertyConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x18) =
            AllocFbArray(newProps.data(), newProps.size());
    }

    std::vector<fb::LinkConnection> newLinks;
    newLinks.reserve(linkCount);
    for (size_t i = 0; i < linkCount; ++i) {
        fb::LinkConnection lc = origLinks[i];
        // Skip any extra ButtonInterfaces beyond our 4 chapters
        if (lc.source == reinterpret_cast<const void*>(srcSubMenu) && lc.sourceFieldId == kLink_ButtonInterfaces) {
            bool isOneOfFour = false;
            for (size_t k = 0; k < 4; ++k) {
                if (lc.target == origBtns[k]) {
                    isOneOfFour = true;
                    break;
                }
            }
            if (!isOneOfFour) {
                continue;
            }
        }
        lc.source = remapPtr(lc.source);
        lc.target = remapPtr(lc.target);
        newLinks.push_back(lc);
    }
    *reinterpret_cast<fb::LinkConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x20) =
        AllocFbArray(newLinks.data(), newLinks.size());

    if (eventCount > 0 && origEvents) {
        std::vector<EventConnection> newEvents(origEvents, origEvents + eventCount);
        for (auto& ec : newEvents) {
            ec.source = remapPtr(ec.source);
            ec.target = remapPtr(ec.target);
        }
        *reinterpret_cast<EventConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x38) =
            AllocFbArray(newEvents.data(), newEvents.size());
    }

    return clonedBp;
}

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept;
void EnsureBlueprintPatchedOnce(uintptr_t bpAddr);

void PatchSubMenuExtraContainerWidget(uintptr_t bpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    const fb::PropertyConnection* origProps = nullptr;
    const size_t propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, origProps);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);

    if (layerCount == 0 || !layers || !layers[0] || propCount == 0 || !origProps || linkCount == 0 || !origLinks) {
        return;
    }

    const auto menusLayerAddr = reinterpret_cast<uintptr_t>(layers[0]);
    void* const* elems = nullptr;
    const size_t elemCount = ReadFbArraySpan<void*>(menusLayerAddr + 0x20, elems);
    if (elemCount == 0 || !elems) {
        return;
    }

    fb::DataContainer* extrasRef = nullptr;
    fb::DataContainer* manualRef = nullptr;
    for (size_t i = 0; i < linkCount; ++i) {
        if (origLinks[i].sourceFieldId == kLink_Manual && origLinks[i].source && origLinks[i].target) {
            extrasRef = origLinks[i].source;
            manualRef = origLinks[i].target;
            break;
        }
    }
    if (!extrasRef || !manualRef) {
        return;
    }

    // Ensure child SubMenuExtraWidget is patched first so its OutputLinks has kLink_RivalsUnleashed!
    uintptr_t extrasChildBp = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(extrasRef) + 0x18, extrasChildBp) && IsPlausibleAddr(extrasChildBp)) {
        EnsureBlueprintPatchedOnce(extrasChildBp);
    }

    // Always resolve SubMenuManualGettingStartedWidget fresh from manualRef inside the active compartment first!
    void* gettingStartedBp = nullptr;
    uintptr_t manualContainerBp = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(manualRef) + 0x18, manualContainerBp) &&
        IsPlausibleAddr(manualContainerBp)) {
        gettingStartedBp = FindGettingStartedBlueprintFromManualContainer(manualContainerBp);
        if (gettingStartedBp) {
            g_cachedGettingStartedBp.store(gettingStartedBp, std::memory_order_release);
        }
    }
    if (!gettingStartedBp) {
        void* cached = g_cachedGettingStartedBp.load(std::memory_order_acquire);
        const auto cachedAddr = reinterpret_cast<uintptr_t>(cached);
        uintptr_t widgetBpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
        if (widgetBpVft == 0) {
            widgetBpVft = kVtableUIWidgetBlueprint;
        }
        uintptr_t cachedVft = 0;
        const char* cachedName = nullptr;
        if (IsPlausibleAddr(cachedAddr) &&
            SafeReadPtr(cachedAddr, cachedVft) && cachedVft == widgetBpVft &&
            SafeReadCStr(cachedAddr + 0x10, cachedName) &&
            MatchSuffixIgnoreCase(cachedName, "UI/Menu/Settings/Manual/SubMenuManualGettingStartedWidget")) {
            gettingStartedBp = cached;
        }
    }
    if (!gettingStartedBp) {
        log::Warn("SettingsMenuMod: SubMenuManualGettingStartedWidget not found for EXTRAS page.");
        return;
    }

    // Locate Obj[13:SwitchPropertyStringEntityData]
    fb::DataContainer* switchPropObj = nullptr;
    for (size_t i = 0; i < propCount; ++i) {
        if (origProps[i].source == manualRef && origProps[i].sourceFieldId == kProp_InfoText) {
            switchPropObj = origProps[i].target;
            break;
        }
    }
    if (!switchPropObj) {
        return;
    }

    void* unleashedPageBp = BuildRivalsUnleashedEasterEggBlueprint(gettingStartedBp);
    void* unleashedRef = CloneWidgetRef(manualRef, "unleashed", unleashedPageBp);
    if (!unleashedPageBp || !unleashedRef) {
        return;
    }

    // Expand SwitchPropertyStringEntityData::StringProperties (+0x18) from 2 ("Extras", "Manual") to 3 (+"Unleashed")
    const auto switchAddr = reinterpret_cast<uintptr_t>(switchPropObj);
    const char* const* origStrProps = nullptr;
    const size_t strPropCount = ReadFbArraySpan<const char*>(switchAddr + 0x18, origStrProps);
    if (strPropCount == 2 && origStrProps) {
        const char* newStrProps[3]{origStrProps[0], origStrProps[1], "Unleashed"};
        WriteFieldSafe<const char**>(switchAddr + 0x18, AllocFbArray(newStrProps, 3));
    }

    std::vector<void*> newElems(elems, elems + elemCount);
    newElems.push_back(unleashedRef);

    std::vector<fb::PropertyConnection> newProps(origProps, origProps + propCount);
    newProps.push_back(fb::PropertyConnection{
        static_cast<fb::DataContainer*>(unleashedRef),
        switchPropObj,
        kProp_InfoText,
        kProp_SwitchIn2, // "In2" (0x2B534105)
        false,
    });

    std::vector<fb::LinkConnection> newLinks(origLinks, origLinks + linkCount);
    newLinks.push_back(fb::LinkConnection{
        extrasRef,
        static_cast<fb::DataContainer*>(unleashedRef),
        kLink_RivalsUnleashed,
        0,
    });

    WriteFieldSafe<void**>(menusLayerAddr + 0x20, AllocFbArray(newElems.data(), newElems.size()));
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, AllocFbArray(newProps.data(), newProps.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(newLinks.data(), newLinks.size()));

    log::Info("SettingsMenuMod: wired RIVALS UNLEASHED 4-chapter page into SubMenuExtraContainerWidget.");
}

// ============================================================================
// 5. Patch Driving Pause Menu (UI/Menu/MenuDrivingWidget) - PHOTO MODE Tab
// ============================================================================

void* BuildPhotoModeEmptySubMenuBlueprint(const void* templateBp) noexcept {
    void* clonedBp = nullptr;
    if (templateBp) {
        clonedBp = CloneDataContainer(templateBp, 0x48);
    } else {
        clonedBp = AllocPermanentAligned(0x48, 16);
        if (clonedBp) {
            uintptr_t bpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
            if (bpVft == 0) {
                bpVft = kVtableUIWidgetBlueprint;
            }
            *reinterpret_cast<uintptr_t*>(clonedBp) = bpVft;
            PinDataContainerRefCount(clonedBp);
        }
    }
    void* subMenuData = AllocPermanentAligned(0xF0, 16);
    if (!clonedBp || !subMenuData) {
        return nullptr;
    }

    uintptr_t emptyVft = fb_patch::FindVtableForClass("UISubMenuEmptyWidgetEntityData");
    if (emptyVft == 0) {
        emptyVft = kVtableSubMenuEmptyData;
    }
    const auto subAddr = reinterpret_cast<uintptr_t>(subMenuData);
    *reinterpret_cast<uintptr_t*>(subAddr + 0x00) = emptyVft;
    PinDataContainerRefCount(subMenuData);
    *reinterpret_cast<uint32_t*>(subAddr + 0x10) = 0x02000000U; // Flags
    // UIWidgetEntityData (all fb::Array fields MUST use valid empty sentinel, NEVER nullptr)
    void* const emptyArr = GetEmptyFbArray();
    const char* const emptyStr = GetEmptyFbCString();
    *reinterpret_cast<float*>(subAddr + 0x18) = 1920.0f;
    *reinterpret_cast<float*>(subAddr + 0x1C) = 1080.0f;
    *reinterpret_cast<void**>(subAddr + 0x20) = emptyArr; // Layers
    *reinterpret_cast<void**>(subAddr + 0x28) = emptyArr; // TextureMappings
    *reinterpret_cast<void**>(subAddr + 0x30) = emptyArr; // Components
    *reinterpret_cast<const char**>(subAddr + 0x48) = emptyStr;
    *reinterpret_cast<const char**>(subAddr + 0x50) = emptyStr;
    *reinterpret_cast<void**>(subAddr + 0x58) = emptyArr; // InputEvents
    *reinterpret_cast<uint8_t*>(subAddr + 0x60) = 0; // Visible = false (launches Photo Mode immediately)
    // RaceUIWidgetEntityData
    *reinterpret_cast<float*>(subAddr + 0x68) = 1.0f; // WidgetAlpha
    *reinterpret_cast<float*>(subAddr + 0x70) = 1.0f; // WidgetTint.x
    *reinterpret_cast<float*>(subAddr + 0x74) = 1.0f; // WidgetTint.y
    *reinterpret_cast<float*>(subAddr + 0x78) = 1.0f; // WidgetTint.z
    *reinterpret_cast<float*>(subAddr + 0xA0) = 1.0f; // WidgetScale.x
    *reinterpret_cast<float*>(subAddr + 0xA4) = 1.0f; // WidgetScale.y
    *reinterpret_cast<float*>(subAddr + 0xA8) = 1.0f; // WidgetScale.z
    // UISubMenuWidgetEntityData
    *reinterpret_cast<int32_t*>(subAddr + 0xB0) = 1;                      // SelectNextAction
    *reinterpret_cast<int32_t*>(subAddr + 0xB4) = 0;                      // SelectPreviousAction
    *reinterpret_cast<const char**>(subAddr + 0xB8) = "ID_RU_PHOTO_MODE"; // HeadingStringId
    *reinterpret_cast<const char**>(subAddr + 0xC0) = emptyStr;           // InfoBubbleLine1Text
    *reinterpret_cast<const char**>(subAddr + 0xC8) = emptyStr;           // InfoBubbleLine2Text
    *reinterpret_cast<uint8_t*>(subAddr + 0xD0) = 1;                      // UseInstantReturnToParent
    *reinterpret_cast<uint8_t*>(subAddr + 0xD1) = 0;                      // InfoBubbleVisible
    *reinterpret_cast<uint8_t*>(subAddr + 0xD2) = 0;                      // InfoBubbleButtonsVisible
    *reinterpret_cast<uint8_t*>(subAddr + 0xD3) = Config::Get().enablePhotoMode ? 1 : 0; // Available
    // UISubMenuEmptyWidgetEntityData
    *reinterpret_cast<uint8_t*>(subAddr + 0xE0) = 0;                      // SucceedOnPrimaryInput

    const auto bpAddr = reinterpret_cast<uintptr_t>(clonedBp);
    *reinterpret_cast<const char**>(bpAddr + 0x10) = "UI/Menu/PhotoMode/SubMenuPhotoModeWidget";
    *reinterpret_cast<void**>(bpAddr + 0x18) = emptyArr; // PropertyConnections
    *reinterpret_cast<void**>(bpAddr + 0x20) = emptyArr; // LinkConnections
    *reinterpret_cast<void**>(bpAddr + 0x28) = nullptr;  // Interface
    *reinterpret_cast<void**>(bpAddr + 0x38) = emptyArr; // EventConnections
    *reinterpret_cast<void**>(bpAddr + 0x40) = subMenuData;

    g_photoModeSubMenuData.store(subMenuData, std::memory_order_release);
    return clonedBp;
}

void PatchMenuDrivingWidget(uintptr_t bpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }

    // Verify Driving Pause Menu (IsInGarage == 0)
    uint8_t isInGarage = 1;
    if (!SafeReadU8(rootObj + 0xC0, isInGarage) || isInGarage != 0) {
        return;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    const fb::LinkConnection* origLinks = nullptr;
    const size_t linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, origLinks);
    if (layerCount == 0 || !layers || linkCount == 0 || !origLinks) {
        return;
    }

    // Collect existing SubMenus links (must keep map at index 0, profile at 1, settings at 2)
    const void* templateSubMenuRef = nullptr;
    size_t lastSubMenuLinkIdx = 0;
    size_t subMenuCount = 0;
    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if (lc.source == reinterpret_cast<const void*>(rootObj) &&
            lc.sourceFieldId == kLink_SubMenus && lc.target != nullptr) {
            const char* instName = nullptr;
            if (SafeReadCStr(reinterpret_cast<uintptr_t>(lc.target) + 0x100, instName) &&
                instName && std::strcmp(instName, "photo_mode") == 0) {
                return; // Already patched
            }
            templateSubMenuRef = lc.target; // Ends up pointing to "settings" (index 2)
            lastSubMenuLinkIdx = i;
            ++subMenuCount;
        }
    }
    if (subMenuCount == 0 || !templateSubMenuRef) {
        return;
    }

    // Find the Layout layer containing templateSubMenuRef
    uintptr_t layoutLayerAddr = 0;
    void* const* layerElems = nullptr;
    size_t elemCount = 0;
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        void* const* elems = nullptr;
        const size_t cnt = ReadFbArraySpan<void*>(reinterpret_cast<uintptr_t>(layers[li]) + 0x20, elems);
        for (size_t ei = 0; ei < cnt; ++ei) {
            if (elems[ei] == templateSubMenuRef) {
                layoutLayerAddr = reinterpret_cast<uintptr_t>(layers[li]);
                layerElems = elems;
                elemCount = cnt;
                break;
            }
        }
        if (layoutLayerAddr != 0) {
            break;
        }
    }
    if (layoutLayerAddr == 0 || !layerElems || elemCount == 0) {
        return;
    }

    uintptr_t templateBp = 0;
    (void)SafeReadPtr(reinterpret_cast<uintptr_t>(templateSubMenuRef) + 0x18, templateBp);

    void* photoModeBp = BuildPhotoModeEmptySubMenuBlueprint(
        IsPlausibleAddr(templateBp) ? reinterpret_cast<const void*>(templateBp) : nullptr);
    void* photoModeRef = CloneWidgetRef(templateSubMenuRef, "photo_mode", photoModeBp);
    if (!photoModeBp || !photoModeRef) {
        return;
    }

    std::vector<void*> newElems(layerElems, layerElems + elemCount);
    newElems.push_back(photoModeRef);

    // Append photo_mode SubMenus link immediately after the last existing SubMenus link (index 3)
    std::vector<fb::LinkConnection> newLinks;
    newLinks.reserve(linkCount + 1);
    for (size_t i = 0; i < linkCount; ++i) {
        newLinks.push_back(origLinks[i]);
        if (i == lastSubMenuLinkIdx) {
            newLinks.push_back(fb::LinkConnection{
                reinterpret_cast<fb::DataContainer*>(rootObj),
                static_cast<fb::DataContainer*>(photoModeRef),
                kLink_SubMenus,
                0,
            });
        }
    }

    WriteFieldSafe<void**>(layoutLayerAddr + 0x20, AllocFbArray(newElems.data(), newElems.size()));
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, AllocFbArray(newLinks.data(), newLinks.size()));

    log::Info("SettingsMenuMod: added PHOTO MODE tab (index %zu) to MenuDrivingWidget.", subMenuCount);
}

// ============================================================================
// Blueprint Dispatch & Container Pre-Walk
// ============================================================================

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
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<unsigned char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<unsigned char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

void PatchSubMenuSettingsContainerChildren(uintptr_t containerBpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(containerBpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }
    uintptr_t widgetRefVft = fb_patch::FindVtableForClass("UIElementWidgetReferenceEntityData");
    if (widgetRefVft == 0) {
        widgetRefVft = kVtableWidgetRefEntityData;
    }
    uintptr_t widgetBpVft = fb_patch::FindVtableForClass("UIWidgetBlueprint");
    if (widgetBpVft == 0) {
        widgetBpVft = kVtableUIWidgetBlueprint;
    }

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);

    std::vector<uintptr_t> childBps;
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
            uintptr_t childBp = 0;
            uintptr_t childBpVft = 0;
            if (SafeReadPtr(elemAddr, elemVft) && elemVft == widgetRefVft &&
                SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleAddr(childBp) &&
                SafeReadPtr(childBp, childBpVft) && childBpVft == widgetBpVft) {
                childBps.push_back(childBp);
            }
        }
    }

    // Patch Display first so g_templateListIfaceBytes is populated before Gameplay!
    for (uintptr_t cbp : childBps) {
        const char* nm = nullptr;
        if (SafeReadCStr(cbp + 0x10, nm) && MatchSuffixIgnoreCase(nm, "UI/Menu/Settings/SubMenuSettingsDisplayWidget")) {
            EnsureBlueprintPatchedOnce(cbp);
        }
    }
    for (uintptr_t cbp : childBps) {
        EnsureBlueprintPatchedOnce(cbp);
    }
}

void EnsureBlueprintPatchedOnce(uintptr_t bpAddr) {
    if (!IsPlausibleAddr(bpAddr)) {
        return;
    }
    const char* name = nullptr;
    if (!SafeReadCStr(bpAddr + 0x10, name) || !name) {
        return;
    }

    if (MatchSuffixIgnoreCase(name, "UI/Menu/Settings/Manual/SubMenuManualGettingStartedWidget")) {
        g_cachedGettingStartedBp.store(reinterpret_cast<void*>(bpAddr), std::memory_order_release);
        return;
    }

    const bool isContainer    = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsContainerWidget");
    const bool isHub          = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsWidget");
    const bool isGameplay     = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsGameplayWidget");
    const bool isDisplay      = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsDisplayWidget");
    const bool isAudio        = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsAudioWidget");
    const bool isExtra        = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuExtraWidget");
    const bool isExtraCont    = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuExtraContainerWidget");
    const bool isMenuDriving  = MatchSuffixIgnoreCase(name, "UI/Menu/MenuDrivingWidget");

    if (!isContainer && !isHub && !isGameplay && !isDisplay && !isAudio && !isExtra && !isExtraCont && !isMenuDriving) {
        return;
    }

    // Verify vtable is a valid .rdata pointer before mutating
    uintptr_t vft = 0;
    if (!SafeReadPtr(bpAddr, vft) || !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return;
    }

    // Container blueprints do not replace their own LinkConnections; always walk children so
    // streamed compartment reloads (Hideout <-> Driving) verify each child's live LinkConnections.
    if (isContainer) {
        PatchSubMenuSettingsContainerChildren(bpAddr);
        return;
    }

    uintptr_t liveLinks = 0;
    (void)SafeReadPtr(bpAddr + 0x20, liveLinks);

    AcquireSRWLockExclusive(&g_patchLock);
    const auto it = g_patchedBlueprints->find(bpAddr);
    const bool alreadyPatched = (it != g_patchedBlueprints->end() && liveLinks != 0 && it->second == liveLinks);
    ReleaseSRWLockExclusive(&g_patchLock);
    if (alreadyPatched) {
        return;
    }

    if (isHub) {
        PatchSubMenuSettingsWidget(bpAddr);
    } else if (isDisplay) {
        PatchSubMenuSettingsDisplayWidget(bpAddr);
    } else if (isGameplay) {
        PatchSubMenuSettingsGameplayWidget(bpAddr);
    } else if (isAudio) {
        PatchSubMenuSettingsAudioWidget(bpAddr);
    } else if (isExtra) {
        PatchSubMenuExtraWidget(bpAddr);
    } else if (isExtraCont) {
        PatchSubMenuExtraContainerWidget(bpAddr);
    } else if (isMenuDriving) {
        PatchMenuDrivingWidget(bpAddr);
    }

    uintptr_t postLinks = 0;
    if (SafeReadPtr(bpAddr + 0x20, postLinks) && postLinks != 0) {
        AcquireSRWLockExclusive(&g_patchLock);
        (*g_patchedBlueprints)[bpAddr] = postLinks;
        ReleaseSRWLockExclusive(&g_patchLock);
    }
}

void OnPreInstantiateBlueprint(void* dataBusPtr, [[maybe_unused]] const char* rawAssetName) {
    EnsureBlueprintPatchedOnce(reinterpret_cast<uintptr_t>(dataBusPtr));
}

// ============================================================================
// Verified Inline Hook Installer (.pdata BeginAddress + 16B Prologue Check)
// ============================================================================

template <typename FnPtr>
bool TryInstallInlineHook(
    uintptr_t targetAddr,
    FnPtr detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    const uint8_t (&expectedProlog)[16]) {
    if (!mem::IsMemoryReadable(targetAddr, sizeof(expectedProlog))) {
        log::Warn("SettingsMenuMod: %s (0x%llX) not readable; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    DWORD64 imageBase = 0;
    RUNTIME_FUNCTION* rtFn = RtlLookupFunctionEntry(static_cast<DWORD64>(targetAddr), &imageBase, nullptr);
    if (!rtFn) {
        log::Warn("SettingsMenuMod: %s (0x%llX) missing .pdata entry; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    const uintptr_t beginAddr = static_cast<uintptr_t>(imageBase) + static_cast<uintptr_t>(rtFn->BeginAddress);
    if (beginAddr != targetAddr) {
        log::Warn(
            "SettingsMenuMod: %s (0x%llX) .pdata BeginAddress mismatch (0x%llX); skipping.",
            label,
            static_cast<unsigned long long>(targetAddr),
            static_cast<unsigned long long>(beginAddr));
        return false;
    }

    if (std::memcmp(reinterpret_cast<const void*>(targetAddr), expectedProlog, sizeof(expectedProlog)) != 0) {
        log::Warn("SettingsMenuMod: %s (0x%llX) prologue mismatch; skipping.", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    auto res = SafetyHookInline::create(reinterpret_cast<void*>(targetAddr), reinterpret_cast<void*>(detour));
    if (!res) {
        log::Warn("SettingsMenuMod: failed to hook %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    outHook = std::move(*res);
    return true;
}

std::atomic<bool> g_installed{false};

} // namespace

void InstallSettingsMenuMod() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    SyncStagedStateFromLiveConfig();
    (void)EnsureHeadphonesDacSlotPatchedSeh();
    ApplyAudioSettingsLive();

    size_t hooked = 0;
    hooked += TryInstallInlineHook(
        kAddrGetStringById, &Hooked_GetStringById, g_getStringByIdHook,
        "UILocalization_GetStringById", kPrologGetStringById) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrLocMgrGetStringVt17, &Hooked_LocMgrGetStringVt17, g_locMgrVt17Hook,
        "LocalizationManager::vt[17]", kPrologLocMgrVt17) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionsSaveSettings, &Hooked_ProfileOptionsSaveSettings, g_saveSettingsHook,
        "ProfileOptionsManager::saveSettings", kPrologSaveSettings) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorListGetValue, &Hooked_SelectorListGetValue, g_selectorGetValueHook,
        "SelectorListIface::getValue", kPrologSelectorGetValue) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorListCanPrev, &Hooked_SelectorListCanPrev, g_selectorCanPrevHook,
        "SelectorListIface::canPrev", kPrologSelectorCanPrev) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorListCanNext, &Hooked_SelectorListCanNext, g_selectorCanNextHook,
        "SelectorListIface::canNext", kPrologSelectorCanNext) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorListSelPrev, &Hooked_SelectorListSelPrev, g_selectorSelPrevHook,
        "SelectorListIface::selPrev", kPrologSelectorSelPrev) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorListSelNext, &Hooked_SelectorListSelNext, g_selectorSelNextHook,
        "SelectorListIface::selNext", kPrologSelectorSelNext) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorIfaceOnPropChanged, &Hooked_SelectorIfaceOnPropChanged, g_selectorIfaceOnPropChangedHook,
        "SelectorIface::onPropertyChanged", kPrologSelectorIfaceOnPropChanged) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSelectorWidgetOnInit, &Hooked_SelectorWidgetOnInit, g_selectorWidgetOnInitHook,
        "SelectorWidget::onInit", kPrologSelectorWidgetOnInit) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSliderWidgetOnInput, &Hooked_SliderWidgetOnInput, g_sliderWidgetOnInputHook,
        "SliderWidget::onInput", kPrologSliderWidgetOnInput) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrSliderWidgetOnInit, &Hooked_SliderWidgetOnInit, g_sliderWidgetOnInitHook,
        "SliderWidget::onInit", kPrologSliderWidgetOnInit) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionBoolOnEvent, &Hooked_ProfileOptionBoolOnEvent, g_profileOptionBoolOnEventHook,
        "ProfileOptionBool::onEvent", kPrologProfileOptionBoolOnEvent) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionBoolSyncOut, &Hooked_ProfileOptionBoolSyncOutput, g_profileOptionBoolSyncOutHook,
        "ProfileOptionBool::syncOutput", kPrologProfileOptionBoolSyncOut) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionResCtor, &Hooked_ProfileOptionResCtor, g_profileOptionResCtorHook,
        "ProfileOptionRes::ctor", kPrologProfileOptionResCtor) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionResOnEvent, &Hooked_ProfileOptionResOnEvent, g_profileOptionResOnEventHook,
        "ProfileOptionRes::onEvent", kPrologProfileOptionResOnEvent) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrProfileOptionEnumSyncOut, &Hooked_ProfileOptionEnumSyncOutput, g_profileOptionEnumSyncOutHook,
        "ProfileOptionEnum::syncOutput", kPrologProfileOptionEnumSyncOut) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrUpdateMasterPatchParams, &Hooked_UpdateMasterPatchParams, g_updateMasterPatchHook,
        "RaceAudio::updateMasterPatchParams", kPrologUpdateMasterPatchParams) ? 1 : 0;
    hooked += TryInstallInlineHook(
        kAddrMenuRootSetActiveSubMenu, &Hooked_MenuRootSetActiveSubMenu, g_menuRootSetActiveSubMenuHook,
        "MenuRootWidget::setActiveSubMenu", kPrologMenuRootSetActiveSubMenu) ? 1 : 0;

    fb_patch::RegisterPreInstantiateCallback(&OnPreInstantiateBlueprint);
    fb_patch::InstallBlueprintPatcher();

    log::Info("SettingsMenuMod active (%zu/19 inline UI/Audio hooks + pre-EntityBus blueprint patcher).", hooked);
}

void SetLaunchPhotoModeFromMenuCallback(LaunchPhotoModeCallback callback) noexcept {
    g_launchPhotoModeCallback.store(callback, std::memory_order_release);
}

} // namespace ru::ui
