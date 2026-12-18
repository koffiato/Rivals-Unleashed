// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"
#include "core/SehMemory.h"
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

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

constexpr uintptr_t kAddrGetStringById              = 0x140661C90ULL; // .pdata 0x140661C90..0x140661D1E
constexpr uintptr_t kAddrLocMgrGetStringVt17        = 0x140666E50ULL; // .pdata 0x140666E50..0x140666ED4
constexpr uintptr_t kAddrProfileOptionsSaveSettings = 0x1402A7730ULL; // .pdata 0x1402A7730..0x1402A77D7
constexpr uintptr_t kAddrProfileOptionsMgrGlobal    = 0x141D043A8ULL; // ProfileOptionsManager*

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

constexpr uintptr_t kVtableUIWidgetBlueprint        = 0x1414AB278ULL;
constexpr uintptr_t kVtableWidgetRefEntityData      = 0x1414AB7D8ULL;
constexpr uintptr_t kVtableRaceFillEntityData       = 0x1415C4A18ULL;
constexpr uintptr_t kVtableRaceTextFieldEntityData  = 0x1415C4FF8ULL;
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

// Frostbite 32-bit string hash (DJB2-XOR: h = 5381; h = h * 33 ^ byte).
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
    Count                 = 13,
};

constexpr size_t kSelectorKindCount = static_cast<size_t>(CustomSelectorKind::Count);

extern SRWLOCK g_uiLock; // Leaf lock ONLY - never held across engine or external calls!
extern std::atomic<bool> g_installed;
extern std::atomic<uint32_t> g_activeHookCalls;
extern std::array<const void*, kSelectorKindCount> g_selectorIfaceDataPtrs;
extern std::atomic<void*> g_resScaleIfaceData;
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

extern std::atomic<const void*> g_xbox360L3TextData;
extern std::array<std::atomic<void*>, kXbox360L3DotCount> g_xbox360L3DotDataPtrs;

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

void* AllocPermanentAligned(size_t size, size_t alignment = 16) noexcept;
void PinDataContainerRefCount(void* obj) noexcept;
const char* GetEmptyFbCString() noexcept;
void* CloneDataContainer(const void* src, size_t byteSize) noexcept;
void* GetEmptyFbArray() noexcept;

// Allocate with a 16-byte prefix so `m_firstElement` is 16-byte aligned and `[-1]` holds count.
// Returns GetEmptyFbArray() for intentional empty arrays (count == 0) and nullptr on OOM / invalid input.
template <typename T>
T* AllocFbArray(const T* items, size_t count) noexcept {
    if (count == 0) {
        return static_cast<T*>(GetEmptyFbArray());
    }
    if (items == nullptr || count > (SIZE_MAX - 16u) / sizeof(T)) {
        return nullptr;
    }
    const size_t totalBytes = 16u + count * sizeof(T);
    auto* raw = static_cast<uint8_t*>(AllocPermanentAligned(totalBytes, 16));
    if (!raw) {
        return nullptr;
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
    if (!SafeReadPtr(arrayFieldAddr, dataAddr) || !IsPlausibleUserPtr(dataAddr)) {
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
// Cross-TU Functions (SettingsMenuLoc, SettingsMenuBlueprints, SettingsMenuMod)
// ============================================================================

// SettingsMenuLoc.cpp
bool SafeCopyCustomStringSeh(const char* sid, char* outBuf, uint32_t bufSize) noexcept;
bool ResolveCustomStringOrFallbackSeh(const char*& ioSid, char* outBuf, uint32_t bufSize) noexcept;
void LocalizeSidToBuffer(const char* sid, char* outBuf, uint32_t bufSize) noexcept;

// SettingsMenuBlueprints.cpp
void PatchAmbientOcclusionTiers(void* aoOptionEnumAsset) noexcept;
void PatchShadowQualityTiers(void* shadowOptionEnumAsset) noexcept;
void PatchReflectionQualityTiers(void* reflOptionEnumAsset) noexcept;
void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName);

// SettingsMenuMod.cpp
void OnXbox360CalloutTextDataPatched(const void* l3TextData) noexcept;
void SyncXbox360L3VisualAlpha() noexcept;
void* FindRenderProfileOptionDataSeh(const char* uniqueId) noexcept;
void ApplyAudioSettingsLive() noexcept;
float ScalePercentToNormalized(int scalePercent) noexcept;
float MasterVolumeToSliderNorm(int volPercent) noexcept;
float StickDeadzoneToSliderNorm(int deadzonePercent) noexcept;
void RegisterEnumSelectorBinding(const void* listIfaceData, const void* optionAsset) noexcept;
void SyncStagedStateFromLiveConfig() noexcept;
void SyncAmbientOcclusionProfileFromConfig() noexcept;
void SyncShadowQualityProfileFromConfig() noexcept;
void SyncReflectionQualityProfileFromConfig() noexcept;

} // namespace ru::ui::detail
