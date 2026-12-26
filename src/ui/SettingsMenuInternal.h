// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"
#include "core/SehMemory.h"
#include "frostbite/EbxBuilder.h"
#include "frostbite/Singletons.h"
#include "frostbite/Types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <windows.h>

namespace ru::ui::detail {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Vtables & Field Hashes
// ============================================================================

using ru::frostbite::kRdataStart;
using ru::frostbite::kRdataEnd;

constexpr uintptr_t kAddrGetStringById              = 0x140661C90ULL; // .pdata 0x140661C90..0x140661D1E
constexpr uintptr_t kAddrLocMgrGetStringVt17        = 0x140666E50ULL; // .pdata 0x140666E50..0x140666ED4
constexpr uintptr_t kAddrProfileOptionsSaveSettings = 0x1402A7730ULL; // .pdata 0x1402A7730..0x1402A77D7
constexpr uintptr_t kAddrProfileOptionsMgrGlobal    = ru::frostbite::kGlobalProfileOptionsManager; // ProfileOptionsManager*

constexpr uintptr_t kAddrNotifyPropertyChanged      = 0x140150CB0ULL;
constexpr uintptr_t kAddrEntityFireEvent            = 0x140240550ULL;
constexpr uintptr_t kAddrCategoryGetBoolDefault     = 0x1402A1400ULL;
constexpr uintptr_t kAddrCategoryFindOptionData     = 0x1402A1420ULL;
constexpr uintptr_t kAddrCategoryGetEnumIndexDefault = 0x1402A1760ULL;
constexpr uintptr_t kAddrCategorySetBool            = 0x1402A7CB0ULL;
constexpr uintptr_t kAddrCategorySetFloat           = 0x1402A7DB0ULL;
constexpr uintptr_t kAddrCategorySetEnumIndex       = 0x1402A7F20ULL;
constexpr uintptr_t kAddrResolutionGetModes         = 0x14098A4F0ULL;
constexpr uintptr_t kAddrSelectorRefreshArrows      = 0x1409F2110ULL;
constexpr uintptr_t kAddrSelectorSyncValueText      = 0x1409F39D0ULL;

using ru::frostbite::kVtableUIWidgetBlueprint;
using ru::frostbite::kVtableWidgetRefEntityData;
constexpr uintptr_t kVtableRaceFillEntityData       = ru::frostbite::kVtableRaceUIFillEntityData;
constexpr uintptr_t kVtableRaceTextFieldEntityData  = ru::frostbite::kVtableRaceUITextFieldData;
constexpr uintptr_t kVtableSelectorListIfaceData    = 0x1415E3710ULL;
constexpr uintptr_t kVtableProfileOptionEnumData    = 0x1415DF628ULL;

constexpr fb::s32 kLink_MenuItems             = static_cast<fb::s32>(0x8CEFF3B0u);
constexpr fb::s32 kLink_Interface             = static_cast<fb::s32>(0xE2BAAAE0u);
constexpr fb::s32 kLink_ButtonInterfaces      = static_cast<fb::s32>(0xDA8D77C5u);
constexpr fb::s32 kLink_SubMenu               = static_cast<fb::s32>(0x7F422412u);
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

constexpr uint32_t kEventTargetClient         = 2U;

constexpr uint32_t Fnv1Hash32(const char* s) noexcept {
    return ru::frostbite::HashString32(s);
}

// ============================================================================
// Frostbite EBX Struct Views (NFS14.exe v1.4.0.0 x64)
// ============================================================================

using ru::frostbite::DynamicLink;
using ru::frostbite::EventSpec;
using ru::frostbite::EventConnection;

struct ProfileOptionDataEnumItem {
    const char* displayName;
    bool isDefault;
    uint8_t pad[7];
};
static_assert(sizeof(ProfileOptionDataEnumItem) == 0x10);

// ============================================================================
// Custom Selector Kinds & Shared State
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
    DiscordRichPresence   = 9,
    AntiLag2              = 10,
    NvidiaReflex          = 11,
    Tonemapper            = 12,
    UpscalerPreset        = 13,
    Count                 = 14,
};

constexpr size_t kSelectorKindCount = static_cast<size_t>(CustomSelectorKind::Count);

extern SRWLOCK g_uiLock; // Leaf lock ONLY - never held across engine or external calls.
extern ru::seh::FaultSite g_uiMemFault;
extern std::atomic<bool> g_installed;
extern std::atomic<uint32_t> g_activeHookCalls;
extern std::array<const void*, kSelectorKindCount> g_selectorIfaceDataPtrs;
extern std::atomic<void*> g_resScaleIfaceData;
extern std::atomic<void*> g_sharpnessIfaceData;
extern std::atomic<void*> g_masterVolIfaceData;
extern std::atomic<void*> g_stickDeadzoneIfaceData;
extern std::atomic<const void*> g_screenResIfaceData;

extern std::atomic<const void*> g_gameplayAnchorBoolData;
extern std::atomic<const void*> g_gameplayAnchorOptionAsset;
extern std::atomic<const void*> g_audioAnchorBoolData;
extern std::atomic<const void*> g_audioAnchorOptionAsset;
extern std::atomic<const void*> g_displayAnchorBoolData;
extern std::atomic<const void*> g_displayAnchorOptionAsset;

constexpr size_t kXbox360L3DotCount = 23;
constexpr size_t kMaxDisplayMenuRows = 32;

extern std::atomic<const void*> g_xbox360L3TextData;
extern std::array<std::atomic<void*>, kXbox360L3DotCount> g_xbox360L3DotDataPtrs;

extern std::atomic<const void*> g_displaySubMenuData;
extern std::atomic<void*> g_upscalerPresetRowRef;
extern std::atomic<void*> g_resScaleRowRef;
extern std::atomic<void*> g_sharpnessRowRef;
extern std::array<void*, kMaxDisplayMenuRows> g_displayOrderedRowRefs;
extern std::array<void*, kMaxDisplayMenuRows> g_displayCascadeFlashTracks;
extern std::array<void*, kMaxDisplayMenuRows> g_displayCascadeAlphaTracks;
extern size_t g_displayOrderedRowCount;

// ============================================================================
// Permanent Aligned EBX Allocator & Shared Low-Level SEH Helpers
// ============================================================================

using ru::seh::SafeReadPtr;
using ru::seh::SafeReadI32;
using ru::seh::SafeReadU32;
using ru::seh::SafeReadU8;
using ru::seh::SafeReadCStr;
using ru::seh::WriteFieldSafe;
using ru::seh::IsPlausibleUserPtr;

using ru::frostbite::MatchSuffixIgnoreCase;
using ru::frostbite::AllocPermanentAligned;
using ru::frostbite::PinDataContainerRefCount;
using ru::frostbite::GetEmptyFbCString;
using ru::frostbite::CloneDataContainer;
using ru::frostbite::GetEmptyFbArray;
using ru::frostbite::AllocFbArray;
using ru::frostbite::ReadFbArraySpan;

// ============================================================================
// Cross-TU Functions (Loc, Blueprints, Extras, Audio, Controls, Mod)
// ============================================================================

// SettingsMenuLoc.cpp
bool SafeCopyCustomStringSeh(const char* sid, char* outBuf, uint32_t bufSize) noexcept;
bool ResolveCustomStringOrFallbackSeh(const char*& ioSid, char* outBuf, uint32_t bufSize) noexcept;
void LocalizeSidToBuffer(const char* sid, char* outBuf, uint32_t bufSize) noexcept;

// SettingsMenuBlueprints.cpp
void EnterBlueprintCs() noexcept;
void LeaveBlueprintCs() noexcept;

class ScopedBlueprintCs {
public:
    ScopedBlueprintCs() noexcept { EnterBlueprintCs(); }
    ~ScopedBlueprintCs() noexcept { LeaveBlueprintCs(); }
    ScopedBlueprintCs(const ScopedBlueprintCs&) = delete;
    ScopedBlueprintCs& operator=(const ScopedBlueprintCs&) = delete;
};

void LogOnceOrDebug(std::atomic<bool>& flag, const char* fmt, ...) noexcept;
void* CloneWidgetRef(const void* templateWidgetRef, const char* instanceName, void* overrideBp = nullptr) noexcept;
void EnsureBlueprintPatchedOnce(uintptr_t bpAddr);
void PatchAmbientOcclusionTiers(void* aoOptionEnumAsset) noexcept;
void PatchShadowQualityTiers(void* shadowOptionEnumAsset) noexcept;
void PatchReflectionQualityTiers(void* reflOptionEnumAsset) noexcept;
void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName);
void ApplyDisplayRowCascadeSlotSeh(
    void* flashTrack,
    void* alphaTrack,
    bool isHiddenRow,
    size_t visibleIndex) noexcept;

// SettingsMenuExtras.cpp
void CacheGettingStartedBlueprint(void* bp) noexcept;
void PatchSubMenuExtraWidget(uintptr_t bpAddr);
void PatchSubMenuExtraContainerWidget(uintptr_t bpAddr);
void PatchSubMenuSettingsXBOX360Widget(uintptr_t bpAddr);

// SettingsMenuAudio.cpp
bool EnsureHeadphonesDacSlotPatchedSeh() noexcept;
void ApplyMasterVolumeLiveSeh(int volPercent) noexcept;
void ApplyAudioSpeakersLiveSeh(AudioSpeakersMode mode) noexcept;
void ApplyAudioSettingsLive() noexcept;
size_t InstallAudioSettingsHooks();

// SettingsMenuControls.cpp
void OnXbox360CalloutTextDataPatched(const void* l3TextData) noexcept;
void SyncXbox360L3VisualAlpha() noexcept;
size_t InstallControlsSettingsHooks();

// SettingsMenuMod.cpp
void SetProfileFloatSeh(int categoryIndex, const char* uniqueId, float value) noexcept;
void* FindRenderProfileOptionDataSeh(const char* uniqueId) noexcept;
float ScalePercentToNormalized(int scalePercent) noexcept;
float SharpnessToSliderNorm(float sharpness) noexcept;
float MasterVolumeToSliderNorm(int volPercent) noexcept;
float StickDeadzoneToSliderNorm(int deadzonePercent) noexcept;
void RegisterEnumSelectorBinding(const void* listIfaceData, const void* optionAsset) noexcept;
void SyncStagedStateFromLiveConfig() noexcept;
void SyncAmbientOcclusionProfileFromConfig() noexcept;
void SyncShadowQualityProfileFromConfig() noexcept;
void SyncReflectionQualityProfileFromConfig() noexcept;
void SyncDisplayConditionalRowsVisibilitySeh() noexcept;

} // namespace ru::ui::detail
