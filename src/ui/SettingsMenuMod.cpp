// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuMod.h"
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "frostbite/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "display/DisplayHub.h"
#include "display/FsrDx12Bridge.h"
#include "display/Tonemapper.h"
#include "display/UnleashedShadows.h"
#include "display/Vbao.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/IntroSkipFix.h"
#include "input/ImpulseTriggerFix.h"

#include <windows.h>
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
#include <type_traits>

namespace ru::ui::detail {

// Shared state externs declared in SettingsMenuInternal.h
SRWLOCK g_uiLock = SRWLOCK_INIT;
ru::seh::FaultSite g_uiMemFault{"SettingsMenuMod::UiMemory"};
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::array<const void*, kSelectorKindCount> g_selectorIfaceDataPtrs{};
std::atomic<void*> g_resScaleIfaceData{nullptr};
std::atomic<void*> g_sharpnessIfaceData{nullptr};
std::atomic<void*> g_masterVolIfaceData{nullptr};
std::atomic<void*> g_stickDeadzoneIfaceData{nullptr};
std::atomic<const void*> g_screenResIfaceData{nullptr};

std::atomic<const void*> g_gameplayAnchorBoolData{nullptr};
std::atomic<const void*> g_gameplayAnchorOptionAsset{nullptr};
std::atomic<const void*> g_audioAnchorBoolData{nullptr};
std::atomic<const void*> g_audioAnchorOptionAsset{nullptr};
std::atomic<const void*> g_displayAnchorBoolData{nullptr};
std::atomic<const void*> g_displayAnchorOptionAsset{nullptr};

std::atomic<const void*> g_xbox360L3TextData{nullptr};
std::array<std::atomic<void*>, kXbox360L3DotCount> g_xbox360L3DotDataPtrs{};

std::atomic<const void*> g_displaySubMenuData{nullptr};
std::atomic<void*> g_upscalerPresetRowRef{nullptr};
std::atomic<void*> g_resScaleRowRef{nullptr};
std::atomic<void*> g_sharpnessRowRef{nullptr};
std::array<void*, kMaxDisplayMenuRows> g_displayOrderedRowRefs{};
std::array<void*, kMaxDisplayMenuRows> g_displayCascadeFlashTracks{};
std::array<void*, kMaxDisplayMenuRows> g_displayCascadeAlphaTracks{};
size_t g_displayOrderedRowCount = 0;

float ScalePercentToNormalized(int scalePercent) noexcept {
    const int clamped = std::clamp(scalePercent, 50, 150);
    return static_cast<float>(clamped - 50) / 100.0f;
}

int SharpnessToPercent(float sharpness) noexcept {
    return std::clamp(static_cast<int>(std::lround(std::clamp(sharpness, 0.0f, 1.0f) * 100.0f)), 0, 100);
}

float SharpnessToSliderNorm(float sharpness) noexcept {
    return static_cast<float>(SharpnessToPercent(sharpness)) / 100.0f;
}

int StepSliderValue(int cur, int minVal, int maxVal, int step, bool decrease) noexcept {
    if (decrease) {
        return (cur > minVal) ? std::max(minVal, ((cur - 1) / step) * step) : cur;
    }
    return (cur < maxVal) ? std::min(maxVal, ((cur + step) / step) * step) : cur;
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

float StickDeadzoneToSliderNorm(int deadzonePercent) noexcept {
    const int clamped = std::clamp(deadzonePercent, 0, 30);
    return static_cast<float>(clamped) / 30.0f;
}

namespace {

// ============================================================================
// Hooked Targets, Vtable Verification & Prologues (SettingsMenuMod-only)
// ============================================================================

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
constexpr uintptr_t kAddrSubMenuStaticOnEnter       = 0x1409ADC80ULL; // vt[47] .pdata 0x1409ADC80..0x1409ADD24
constexpr uintptr_t kAddrSubMenuStaticOnEnterEnd    = 0x1409ADD24ULL;
constexpr uintptr_t kAddrSubMenuStaticSelectItem    = 0x1409B05C0ULL; // .pdata 0x1409B05C0..0x1409B072F
constexpr uintptr_t kAddrSubMenuStaticUpdateScroll  = 0x1409B1A30ULL; // .pdata 0x1409B1A30..0x1409B1B08
constexpr uintptr_t kAddrMenuItemSetSelected        = 0x1409F0CF0ULL;
constexpr uintptr_t kAddrProfileOptionResCtor       = 0x140984290ULL; // ctor   .pdata 0x140984290..0x14098463B
constexpr uintptr_t kAddrProfileOptionBoolOnEvent   = 0x140988E50ULL; // vt[5]  .pdata 0x140988E50..0x14098905D
constexpr uintptr_t kAddrProfileOptionResOnEvent    = 0x1409896A0ULL; // vt[5]  .pdata 0x1409896A0..0x140989B0E
constexpr uintptr_t kAddrProfileOptionBoolSyncOut   = 0x14098E0C0ULL; // vt[22] .pdata 0x14098E0C0..0x14098E137
constexpr uintptr_t kAddrProfileOptionEnumSyncOut   = 0x14098E760ULL; // helper .pdata 0x14098E760..0x14098E954

// Runtime Entity Vtables & EBX DataContainer Vtable Fallbacks
constexpr uintptr_t kVtableProfileOptionEntityBool  = 0x14159E2F0ULL;
constexpr uintptr_t kVtableProfileOptionEntityEnum  = 0x14159E3B0ULL;
constexpr uintptr_t kVtableProfileOptionEntityRes   = 0x14159E470ULL;
constexpr uintptr_t kVtableSelectorWidget           = 0x1415BEDD0ULL;
constexpr uintptr_t kVtableSliderWidget             = 0x1415BF0E0ULL;
constexpr uintptr_t kVtableSubMenuStaticWidget      = 0x1415A9840ULL;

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
constexpr uint8_t kPrologSubMenuStaticOnEnter[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41,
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
// ============================================================================
// Direct Engine Call Wrappers (SEH-Guarded)
// ============================================================================

using FnNotifyPropChanged           = void(__fastcall*)(void*, uint8_t);
using FnEntityFireEvent             = void(__fastcall*)(void*, void*, const void*, uint32_t);
using FnCategoryGetBoolDefault      = bool(__fastcall*)(void*, const char*, int32_t);
using FnCategoryFindOptionData      = void*(__fastcall*)(void*, const char*);
using FnCategoryGetEnumIndexDefault = int32_t(__fastcall*)(void*, const char*, int32_t);
using FnCategorySetBool             = void(__fastcall*)(void*, const char*, uint8_t);
using FnCategorySetFloat            = void(__fastcall*)(void*, const char*, float);
using FnCategorySetEnumIndex        = void(__fastcall*)(void*, const char*, int32_t);
using FnResolutionGetModes          = void(__fastcall*)(void**, uint32_t*);
using FnWidgetAction                = void(__fastcall*)(void*);
using FnSubMenuIndexAction          = void(__fastcall*)(void*, uint64_t);
using FnMenuItemSetSelected         = void(__fastcall*)(void*, int8_t);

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
ru::NoDestruct<SafetyHookInline> g_subMenuStaticOnEnterHook{};
ru::NoDestruct<SafetyHookInline> g_sliderWidgetOnInputHook{};
ru::NoDestruct<SafetyHookInline> g_sliderWidgetOnInitHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionBoolOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionBoolSyncOutHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionResCtorHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionResOnEventHook{};
ru::NoDestruct<SafetyHookInline> g_profileOptionEnumSyncOutHook{};

// Validates ProfileOptionsManager and the target ProfileOptionsCategory hash-table header
// BEFORE entering lock-taking Frostbite methods (NFS14.exe uses /EHs so SEH unwind skips
// RtlLeaveCriticalSection and would deadlock the category CS on any fault).
void* GetProfileOptionsCategoryPtr(int categoryIndex) noexcept {
    constexpr int kMaxProfileOptionCategories = 9;
    if (categoryIndex < 0 || categoryIndex >= kMaxProfileOptionCategories) {
        return nullptr;
    }
    uintptr_t mgr = 0;
    if (!SafeReadPtr(kAddrProfileOptionsMgrGlobal, mgr) ||
        !ru::seh::IsPlausibleAlignedPtr(mgr, 8u)) {
        return nullptr;
    }
    const uintptr_t catAddr = mgr + 0x10ULL + static_cast<uintptr_t>(categoryIndex) * 0x60ULL;
    uintptr_t bucketsPtr = 0;
    uint32_t bucketCount = 0;
    if (!SafeReadPtr(catAddr + 0x38ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !SafeReadU32(catAddr + 0x40ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return nullptr;
    }
    return reinterpret_cast<void*>(catAddr);
}

void* FindProfileOptionDataSeh(int categoryIndex, const char* uniqueId) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return nullptr;
    }
    const auto fn = reinterpret_cast<FnCategoryFindOptionData>(kAddrCategoryFindOptionData);
    return fn(cat, uniqueId);
}

int32_t GetProfileEnumIndexSeh(int categoryIndex, const char* uniqueId, int32_t fallback = 0) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return fallback;
    }
    const auto fn = reinterpret_cast<FnCategoryGetEnumIndexDefault>(kAddrCategoryGetEnumIndexDefault);
    return fn(cat, uniqueId, fallback);
}

void SetProfileEnumIndexSeh(int categoryIndex, const char* uniqueId, int32_t index) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return;
    }
    const auto fn = reinterpret_cast<FnCategorySetEnumIndex>(kAddrCategorySetEnumIndex);
    fn(cat, uniqueId, index);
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
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        outCount = 0;
        return false;
    }
}

bool GetRenderProfileBoolSeh(const char* uniqueId, bool fallback) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(1);
    if (!cat || !uniqueId) {
        return fallback;
    }
    const auto fn = reinterpret_cast<FnCategoryGetBoolDefault>(kAddrCategoryGetBoolDefault);
    return fn(cat, uniqueId, fallback ? 1 : 0);
}

void SetRenderProfileBoolSeh(const char* uniqueId, bool enabled) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(1);
    if (!cat || !uniqueId) {
        return;
    }
    const auto fn = reinterpret_cast<FnCategorySetBool>(kAddrCategorySetBool);
    fn(cat, uniqueId, enabled ? uint8_t{1} : uint8_t{0});
}

template <typename T>
void WritePropertyWriterSeh(uintptr_t propWriterFieldAddr, T value) noexcept {
    __try {
        const uintptr_t pw = *reinterpret_cast<const uintptr_t*>(propWriterFieldAddr);
        if (!IsPlausibleUserPtr(pw)) {
            return;
        }
        const uintptr_t hdr = *reinterpret_cast<const uintptr_t*>(pw);
        const uintptr_t storage = hdr & ~uintptr_t{3};
        if (!IsPlausibleUserPtr(storage)) {
            return;
        }
        *reinterpret_cast<uintptr_t*>(pw) = hdr | uintptr_t{3};
        *reinterpret_cast<T*>(storage) = value;
        const auto notifyFn = reinterpret_cast<FnNotifyPropChanged>(kAddrNotifyPropertyChanged);
        notifyFn(reinterpret_cast<void*>(pw), static_cast<uint8_t>((~hdr) & uintptr_t{1}));
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}

void SetWidgetSelectable(void* widget, bool selectable) noexcept {
    if (!widget) {
        return;
    }
    WritePropertyWriterSeh<uint8_t>(reinterpret_cast<uintptr_t>(widget) + 0x1B8, selectable ? uint8_t{1} : uint8_t{0});
}

int StepOnOffBool(bool current, int delta) noexcept {
    const int curIdx = current ? 0 : 1; // 0 = On (Left), 1 = Off (Right)
    return std::clamp(curIdx + delta, 0, 1);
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
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}

// ============================================================================
// Custom Settings State & Active Widget Registry
// ============================================================================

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
    AntiAliasingMode mode = AntiAliasingMode::Smaa;
    const char* stringId = "ID_RU_AA_SMAA";
};

struct StagedDisplayState {
    WindowMode windowMode = WindowMode::Borderless;
    bool vsyncOn = true;
    int maxFps = -1;
    int fpsIndex = 0;
    bool antiLag2 = true;
    ReflexMode nvidiaReflex = ReflexMode::On;
    UpscalerPreset upscalerPreset = UpscalerPreset::Quality;
    int resolutionScale = 100;
    AntiAliasingMode antiAliasing = AntiAliasingMode::Smaa;
    int aaIndex = 2;
    float upscalerSharpness = 0.50f;
    AmbientOcclusionMode ambientOcclusion = AmbientOcclusionMode::Default;
    LightingQualityMode lightingQuality = LightingQualityMode::Default;
    ReflectionQualityMode reflectionQuality = ReflectionQualityMode::Default;
    TonemapperMode tonemapper = TonemapperMode::Default;
};

constexpr size_t kMaxFpsChoices = 8;
constexpr size_t kMaxAaChoices  = 10;
constexpr size_t kMaxEnumSelectorBindings = 32;
constexpr size_t kMaxTrackedRenderEntities = 24;
constexpr size_t kMaxTrackedRenderBoolEntities = 8;

StagedDisplayState g_stagedDisplay{};
StagedDisplayState g_snapshotDisplay{};

std::array<FpsChoice, kMaxFpsChoices> g_fpsChoices{};
size_t g_fpsChoiceCount = 0;

std::array<AaChoice, kMaxAaChoices> g_aaChoices{};
size_t g_aaChoiceCount = 0;
bool g_aaBuiltFsr3 = false;
bool g_aaBuiltFsr4 = false;

std::array<EnumSelectorBinding, kMaxEnumSelectorBindings> g_enumSelectorBindings{};
size_t g_enumSelectorBindingCount = 0;

// Static buffers returned by SelectorListIface::vt[23] (read synchronously on UI main thread)
std::array<std::array<char, 64>, kSelectorKindCount> g_selectorValueBufs{};

constexpr size_t kMaxTrackedWidgetSlots = 4;

std::array<std::array<void*, kMaxTrackedWidgetSlots>, kSelectorKindCount> g_activeSelectorWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeResScaleSliderWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeSharpnessSliderWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeMasterVolSliderWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeStickDeadzoneSliderWidgets{};

std::atomic<void*> g_activeResolutionEntity{nullptr};
std::array<void*, kMaxTrackedWidgetSlots> g_activeScreenResWidgets{};
std::array<void*, kMaxTrackedRenderEntities> g_activeRenderEnumEntities{};
std::array<void*, kMaxTrackedRenderBoolEntities> g_activeRenderBoolEntities{};
void* g_activeDisplaySubMenu = nullptr;
uintptr_t g_displayMenuItemsBeginSnapshot = 0;
std::array<void*, kMaxDisplayMenuRows> g_displayAllMenuItems{};
size_t g_displayAllMenuItemCount = 0;
void* g_displayUpscalerMenuItem = nullptr;
void* g_displayResScaleMenuItem = nullptr;
void* g_displaySharpnessMenuItem = nullptr;
std::atomic<bool> g_applyingGraphicsPreset{false};
std::atomic<bool> g_aoPromotedToProfile{false};
std::atomic<bool> g_shadowPromotedToProfile{false};
std::atomic<bool> g_reflectionPromotedToProfile{false};


constexpr UpscalerPreset kUpscalerPresetUiOrder[5] = {
    UpscalerPreset::UltraPerformance, // 0
    UpscalerPreset::Performance,      // 1
    UpscalerPreset::Balanced,         // 2
    UpscalerPreset::Quality,          // 3
    UpscalerPreset::NativeAA,         // 4
};

int UpscalerPresetToUiIndex(UpscalerPreset preset) noexcept {
    const UpscalerPreset norm = NormalizeFidelityFxPreset(preset);
    for (int i = 0; i < 5; ++i) {
        if (kUpscalerPresetUiOrder[i] == norm) {
            return i;
        }
    }
    return 3; // Quality
}

UpscalerPreset UiIndexToUpscalerPreset(int uiIdx) noexcept {
    return kUpscalerPresetUiOrder[std::clamp(uiIdx, 0, 4)];
}

int ClampResolutionScaleStep(int rawScale, AntiAliasingMode mode) noexcept {
    return std::clamp(rawScale, GetMinManualResolutionScale(mode), 150);
}

bool IsUpscalerPresetLocked(const StagedDisplayState& s) noexcept {
    return !IsFidelityFxTemporalUpscaler(s.antiAliasing);
}

bool IsResolutionScaleLocked(const StagedDisplayState& s) noexcept {
    return IsFidelityFxTemporalUpscaler(s.antiAliasing);
}

int ResolveDisplayedResolutionScale(const StagedDisplayState& s) noexcept {
    if (IsResolutionScaleLocked(s)) {
        return GetUpscalerPresetScalePercent(NormalizeFidelityFxPreset(s.upscalerPreset));
    }
    return ClampResolutionScaleStep(s.resolutionScale, s.antiAliasing);
}

bool IsSharpnessLocked(const StagedDisplayState& s) noexcept {
    return !IsSharpnessApplicable(s.antiAliasing, s.resolutionScale);
}

bool IsSelectorKindLockedLocked(CustomSelectorKind kind) noexcept {
    switch (kind) {
    case CustomSelectorKind::UpscalerPreset: return IsUpscalerPresetLocked(g_stagedDisplay);
    default:                                 return false;
    }
}

void RebuildAaChoicesLocked(AntiAliasingMode currentAa) noexcept {
    const auto& fsrCap = display::GetCachedFsrDx12Capability();
    const bool fsr3Supported = fsrCap.fsr3.supported;
    const bool fsr4Supported = fsrCap.fsr4.supported;

    // Anti-Aliasing choices: < Off | FXAA | SMAA | SMAA T2x | [FSR 3.x] | [FSR 4.x] >
    // Preserve FxaaLow / FxaaMedium if configured in INI.
    g_aaChoiceCount = 0;
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::None, "ID_RU_AA_NONE"};
    if (currentAa == AntiAliasingMode::FxaaLow) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::FxaaLow, "ID_RU_AA_FXAA_LOW"};
    } else if (currentAa == AntiAliasingMode::FxaaMedium) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::FxaaMedium, "ID_RU_AA_FXAA_MED"};
    }
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::Fxaa, "ID_RU_AA_FXAA"};
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::Smaa, "ID_RU_AA_SMAA"};
    g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::SmaaT2x, "ID_RU_AA_SMAA_T2X"};
    if (fsr3Supported) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::Fsr3, "ID_RU_AA_FSR3"};
    }
    if (fsr4Supported) {
        g_aaChoices[g_aaChoiceCount++] = {AntiAliasingMode::Fsr4, "ID_RU_AA_FSR4"};
    }
    g_aaBuiltFsr3 = fsr3Supported;
    g_aaBuiltFsr4 = fsr4Supported;

    int resolvedAaIdx = -1;
    for (size_t i = 0; i < g_aaChoiceCount; ++i) {
        if (g_aaChoices[i].mode == currentAa) {
            resolvedAaIdx = static_cast<int>(i);
            break;
        }
    }
    if (resolvedAaIdx < 0) {
        AntiAliasingMode fallbackAa = AntiAliasingMode::SmaaT2x;
        for (size_t i = 0; i < g_aaChoiceCount; ++i) {
            if (g_aaChoices[i].mode == fallbackAa) {
                resolvedAaIdx = static_cast<int>(i);
                break;
            }
        }
        if (resolvedAaIdx < 0) {
            resolvedAaIdx = 0;
        }
    }
    g_stagedDisplay.aaIndex = resolvedAaIdx;
    g_stagedDisplay.antiAliasing = g_aaChoices[static_cast<size_t>(resolvedAaIdx)].mode;
}


void RebuildDisplayChoiceTablesLocked(int currentMaxFps, AntiAliasingMode currentAa, double primaryHz) noexcept {
    const double safeHz = (primaryHz >= 24.0 && primaryHz <= 1000.0) ? primaryHz : 60.0;
    const int nativeHz = std::max(30, static_cast<int>(std::lround(safeHz)));
    const int vrrCapHz = std::max(30, static_cast<int>(std::lround(safeHz - (safeHz * safeHz) / 3600.0)));

    struct CandidateFps {
        int hz;
        bool isNative;
    };
    CandidateFps candidates[6]{
        {30, false},
        {60, false},
        {120, false},
        {vrrCapHz, false},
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

    RebuildAaChoicesLocked(currentAa);
}

bool TryFindCustomSelectorKindSeh(const void* ifaceEntity, CustomSelectorKind& outKind) noexcept {
    if (!ifaceEntity) {
        return false;
    }
    uintptr_t dataPtr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, dataPtr) || !IsPlausibleUserPtr(dataPtr)) {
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
    struct SelectorSidEntry {
        const char* sid;
        CustomSelectorKind kind;
    };
    static constexpr SelectorSidEntry kSelectorSids[] = {
        {"ID_RU_IMPULSE_TRIGGERS",         CustomSelectorKind::ImpulseTriggers},
        {"ID_RU_SKIP_INTRO",               CustomSelectorKind::SkipIntro},
        {"ID_RU_SP_PAUSE",                 CustomSelectorKind::SinglePlayerPause},
        {"ID_RU_DISCORD_RP",               CustomSelectorKind::DiscordRichPresence},
        {"ID_RU_WINDOW_MODE",              CustomSelectorKind::WindowMode},
        {"ID_RU_VSYNC",                    CustomSelectorKind::VSync},
        {"ID_RU_LIMIT_FPS",                CustomSelectorKind::LimitFps},
        {"ID_RU_ANTILAG2",                 CustomSelectorKind::AntiLag2},
        {"ID_RU_NVIDIA_REFLEX",            CustomSelectorKind::NvidiaReflex},
        {"ID_RU_UPSCALER_PRESET",          CustomSelectorKind::UpscalerPreset},
        {"ID_RU_ANTIALIASING",             CustomSelectorKind::AntiAliasing},
        {"ID_RU_TONEMAPPER",               CustomSelectorKind::Tonemapper},
        {"ID_RU_GRAPHICS_PRESET",          CustomSelectorKind::GraphicsPreset},
        {"ID_MENU_CONTENT_AUDIO_SPEAKERS", CustomSelectorKind::AudioSpeakers},
    };
    for (const auto& entry : kSelectorSids) {
        if (std::strcmp(sid, entry.sid) == 0) {
            outKind = entry.kind;
            return true;
        }
    }
    return false;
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
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, ifaceData) || !IsPlausibleUserPtr(ifaceData)) {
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
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(ifaceEntity) + 0x28, ifaceData) || !IsPlausibleUserPtr(ifaceData)) {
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
    if (!IsPlausibleUserPtr(resAddr) ||
        !SafeReadPtr(resAddr, resVft) || resVft != kVtableProfileOptionEntityRes ||
        !SafeReadI32(resAddr + 0x44, curIdx) ||
        !GetResolutionModeCountSeh(modeCount)) {
        return false;
    }

    outCanPrev = (curIdx > 0);
    outCanNext = (modeCount > 0) && ((curIdx + 1) < static_cast<int32_t>(modeCount));
    return true;
}

bool IsCustomSliderWidgetSeh(
    const void* sliderWidget,
    const std::atomic<void*>& cachedIface,
    const char* expectedSid,
    uintptr_t* outIfaceData = nullptr) noexcept {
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
        !SafeReadPtr(wAddr + 0x1D8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr) ||
        !SafeReadPtr(ifaceAddr + 0x28, ifaceData) || !IsPlausibleUserPtr(ifaceData)) {
        return false;
    }
    const void* cachedIfaceData = cachedIface.load(std::memory_order_acquire);
    if (cachedIfaceData != nullptr && reinterpret_cast<const void*>(ifaceData) == cachedIfaceData) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    const char* sid = nullptr;
    if (SafeReadCStr(ifaceData + 0x18, sid) && sid && std::strcmp(sid, expectedSid) == 0) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    return false;
}

void SyncCustomSliderWidgetVisuals(
    void* sliderWidget,
    const std::atomic<void*>& cachedIface,
    const char* expectedSid,
    float norm,
    bool applySelectable,
    bool selectable) noexcept {
    uintptr_t liveIfaceData = 0;
    if (!IsCustomSliderWidgetSeh(sliderWidget, cachedIface, expectedSid, &liveIfaceData)) {
        return;
    }
    if (liveIfaceData != 0) {
        WriteFieldSafe<float>(liveIfaceData + 0x30, norm);
    }
    if (void* cached = cachedIface.load(std::memory_order_acquire);
        cached != nullptr && reinterpret_cast<uintptr_t>(cached) != liveIfaceData) {
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(cached) + 0x30, norm);
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(sliderWidget);
    WritePropertyWriterSeh<float>(wAddr + 0x1C8, norm);
    if (applySelectable) {
        SetWidgetSelectable(sliderWidget, selectable);
    }
}

bool IsCustomResScaleSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    return IsCustomSliderWidgetSeh(sliderWidget, g_resScaleIfaceData, "ID_RU_RESOLUTION_SCALE", outIfaceData);
}

void SyncResScaleSliderWidgetVisuals(void* sliderWidget, int scalePercent, bool locked) noexcept {
    SyncCustomSliderWidgetVisuals(
        sliderWidget, g_resScaleIfaceData, "ID_RU_RESOLUTION_SCALE",
        ScalePercentToNormalized(scalePercent), true, !locked);
}

void RefreshTrackedResScaleSlidersSeh() noexcept {
    std::array<void*, kMaxTrackedWidgetSlots> sliderWidgets{};
    int scale = 100;
    bool locked = false;
    AcquireSRWLockShared(&g_uiLock);
    sliderWidgets = g_activeResScaleSliderWidgets;
    scale = ResolveDisplayedResolutionScale(g_stagedDisplay);
    locked = IsResolutionScaleLocked(g_stagedDisplay);
    ReleaseSRWLockShared(&g_uiLock);

    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(scale));
    }
    for (void* sliderWidget : sliderWidgets) {
        if (sliderWidget) {
            SyncResScaleSliderWidgetVisuals(sliderWidget, scale, locked);
        }
    }
}

bool IsCustomSharpnessSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    return IsCustomSliderWidgetSeh(sliderWidget, g_sharpnessIfaceData, "ID_RU_SHARPNESS", outIfaceData);
}

void SyncSharpnessSliderWidgetVisuals(void* sliderWidget, float sharpness, bool locked) noexcept {
    SyncCustomSliderWidgetVisuals(
        sliderWidget, g_sharpnessIfaceData, "ID_RU_SHARPNESS",
        SharpnessToSliderNorm(sharpness), true, !locked);
}

void RefreshTrackedSharpnessSlidersSeh() noexcept {
    std::array<void*, kMaxTrackedWidgetSlots> sliderWidgets{};
    float sharpness = 0.50f;
    bool locked = false;
    AcquireSRWLockShared(&g_uiLock);
    sliderWidgets = g_activeSharpnessSliderWidgets;
    sharpness = g_stagedDisplay.upscalerSharpness;
    locked = IsSharpnessLocked(g_stagedDisplay);
    ReleaseSRWLockShared(&g_uiLock);

    if (void* sharpIface = g_sharpnessIfaceData.load(std::memory_order_acquire); sharpIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(sharpIface) + 0x30,
            SharpnessToSliderNorm(sharpness));
    }
    for (void* sliderWidget : sliderWidgets) {
        if (sliderWidget) {
            SyncSharpnessSliderWidgetVisuals(sliderWidget, sharpness, locked);
        }
    }
}

bool IsCustomMasterVolSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    return IsCustomSliderWidgetSeh(sliderWidget, g_masterVolIfaceData, "ID_MENU_CONTENT_AUDIO_MASTERVOL", outIfaceData);
}

void SyncMasterVolSliderWidgetVisuals(void* sliderWidget, int volPercent) noexcept {
    SyncCustomSliderWidgetVisuals(
        sliderWidget, g_masterVolIfaceData, "ID_MENU_CONTENT_AUDIO_MASTERVOL",
        MasterVolumeToSliderNorm(volPercent), false, true);
}

bool IsCustomStickDeadzoneSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
    return IsCustomSliderWidgetSeh(sliderWidget, g_stickDeadzoneIfaceData, "ID_RU_STICK_DEADZONE", outIfaceData);
}

void SyncStickDeadzoneSliderWidgetVisuals(void* sliderWidget, int deadzonePercent) noexcept {
    SyncCustomSliderWidgetVisuals(
        sliderWidget, g_stickDeadzoneIfaceData, "ID_RU_STICK_DEADZONE",
        StickDeadzoneToSliderNorm(deadzonePercent), false, true);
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
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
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
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}

void InvokeSelectorWidgetRefreshSeh(void* widget) noexcept {
    __try {
        const auto syncTextFn = reinterpret_cast<FnWidgetAction>(kAddrSelectorSyncValueText);
        const auto syncArrowsFn = reinterpret_cast<FnWidgetAction>(kAddrSelectorRefreshArrows);
        syncTextFn(widget);
        syncArrowsFn(widget);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}

void InvokeSubMenuUpdateScrollSeh(void* subMenu, uint64_t firstVisible) noexcept {
    __try {
        const auto fn = reinterpret_cast<FnSubMenuIndexAction>(kAddrSubMenuStaticUpdateScroll);
        fn(subMenu, firstVisible);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
    }
}

void InvokeSubMenuSelectItemSeh(void* subMenu, uint64_t index) noexcept {
    __try {
        const auto fn = reinterpret_cast<FnSubMenuIndexAction>(kAddrSubMenuStaticSelectItem);
        fn(subMenu, index);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
    }
}

void InvokeMenuItemSetSelectedSeh(void* item, int8_t selected) noexcept {
    __try {
        const auto fn = reinterpret_cast<FnMenuItemSetSelected>(kAddrMenuItemSetSelected);
        fn(item, selected);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
    }
}

void ApplyMenuItemVisibilitySeh(void* itemWidget, bool visible) noexcept {
    if (!itemWidget) {
        return;
    }
    const auto wAddr = reinterpret_cast<uintptr_t>(itemWidget);
    uintptr_t vft = 0;
    if (!SafeReadPtr(wAddr, vft) || (vft != kVtableSelectorWidget && vft != kVtableSliderWidget)) {
        return;
    }
    const uint8_t visByte = visible ? uint8_t{1} : uint8_t{0};
    WriteFieldSafe<uint8_t>(wAddr + 0x128ULL, visByte);
    uintptr_t refPtr = 0;
    if (SafeReadPtr(wAddr + 0x118ULL, refPtr) && IsPlausibleUserPtr(refPtr)) {
        WriteFieldSafe<uint8_t>(refPtr + 0x58ULL, visByte);
    }
}

void RefreshTrackedSelectorWidgetSeh(CustomSelectorKind kind) noexcept {
    const size_t idx = static_cast<size_t>(kind);
    std::array<void*, kMaxTrackedWidgetSlots> widgets{};
    bool selectable = true;
    AcquireSRWLockShared(&g_uiLock);
    widgets = g_activeSelectorWidgets[idx];
    selectable = !IsSelectorKindLockedLocked(kind);
    ReleaseSRWLockShared(&g_uiLock);

    for (void* widget : widgets) {
        if (!widget) {
            continue;
        }
        uintptr_t vft = 0;
        uintptr_t ifaceAddr = 0;
        const auto wAddr = reinterpret_cast<uintptr_t>(widget);
        if (!SafeReadPtr(wAddr, vft) || vft != kVtableSelectorWidget ||
            !SafeReadPtr(wAddr + 0x1C8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr)) {
            continue;
        }
        CustomSelectorKind liveKind{};
        if (!TryFindCustomSelectorKindSeh(reinterpret_cast<const void*>(ifaceAddr), liveKind) || liveKind != kind) {
            continue;
        }
        InvokeSelectorWidgetRefreshSeh(widget);
        SetWidgetSelectable(widget, selectable);
    }
}

// Returns 0 = Low, 1 = Medium, 2 = High, 3 = Ultra, 4 = Unleashed, 5 = Custom.
// Matches Frostbite DefaultValues.lua general quality tiers + Rivals Unleashed defaults & Unleashed preset.
int DetectCurrentGraphicsPreset() noexcept {
    AntiAliasingMode curAa = AntiAliasingMode::Smaa;
    TonemapperMode curTonemap = TonemapperMode::Default;
    AcquireSRWLockShared(&g_uiLock);
    curAa = g_stagedDisplay.antiAliasing;
    curTonemap = g_stagedDisplay.tonemapper;
    ReleaseSRWLockShared(&g_uiLock);

    if (IsFidelityFxTemporalUpscaler(curAa)) {
        return 5;
    }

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

    if (tex == 3 && mesh == 3 && fx == 3 && terr == 3 && under == 3 &&
        shadow == 4 && refl == 4 && ao == 4 && curAa == AntiAliasingMode::SmaaT2x &&
        curTonemap == TonemapperMode::GT7 && headlight && mblur) {
        return 4;
    }

    if (tex != mesh || tex != shadow || tex != refl || tex != fx || tex != terr || tex != under ||
        curTonemap != TonemapperMode::Default) {
        return 5;
    }

    switch (tex) {
    case 0: // Low
        if (curAa == AntiAliasingMode::None && ao == 0 && !headlight && !mblur) {
            return 0;
        }
        break;
    case 1: // Medium
        if ((curAa == AntiAliasingMode::Fxaa || curAa == AntiAliasingMode::FxaaMedium) &&
            ao == 1 && !headlight && !mblur) {
            return 1;
        }
        break;
    case 2: // High
        if (curAa == AntiAliasingMode::Fxaa && ao == 2 && headlight && mblur) {
            return 2;
        }
        break;
    case 3: // Ultra
        if (curAa == AntiAliasingMode::Smaa && ao == 2 && headlight && mblur) {
            return 3;
        }
        break;
    default:
        break;
    }
    return 5;
}

void ApplyGraphicsPreset(int presetIdx) noexcept {
    const int clampedPreset = std::clamp(presetIdx, 0, 4);
    const bool isUnleashed = (clampedPreset == 4);
    const AntiAliasingMode targetAa =
        isUnleashed            ? AntiAliasingMode::SmaaT2x
      : (clampedPreset == 0)   ? AntiAliasingMode::None
      : (clampedPreset == 3)   ? AntiAliasingMode::Smaa
                               : AntiAliasingMode::Fxaa;
    const int32_t targetQuality = isUnleashed ? 3 : static_cast<int32_t>(clampedPreset);
    const int32_t targetShadow  = isUnleashed ? 4 : static_cast<int32_t>(clampedPreset);
    const int32_t targetRefl    = isUnleashed ? 4 : static_cast<int32_t>(clampedPreset);
    const int32_t targetAo      = isUnleashed ? 4 : ((clampedPreset == 0) ? 0 : (clampedPreset == 1 ? 1 : 2));
    const TonemapperMode targetTonemap = isUnleashed ? TonemapperMode::GT7 : TonemapperMode::Default;
    const bool targetHeadlights = (clampedPreset >= 2);
    const bool targetMotionBlur = (clampedPreset >= 2);

    g_applyingGraphicsPreset.store(true, std::memory_order_release);

    std::array<void*, kMaxTrackedRenderEntities> enumEntities{};
    std::array<void*, kMaxTrackedRenderBoolEntities> boolEntities{};
    AcquireSRWLockExclusive(&g_uiLock);
    g_stagedDisplay.antiAliasing = targetAa;
    g_stagedDisplay.resolutionScale = ClampResolutionScaleStep(g_stagedDisplay.resolutionScale, targetAa);
    for (size_t i = 0; i < g_aaChoiceCount; ++i) {
        if (g_aaChoices[i].mode == targetAa) {
            g_stagedDisplay.aaIndex = static_cast<int>(i);
            break;
        }
    }
    g_stagedDisplay.ambientOcclusion  = isUnleashed ? AmbientOcclusionMode::Vbao : AmbientOcclusionMode::Default;
    g_stagedDisplay.lightingQuality   = isUnleashed ? LightingQualityMode::Unleashed : LightingQualityMode::Default;
    g_stagedDisplay.reflectionQuality = isUnleashed ? ReflectionQualityMode::Unleashed : ReflectionQualityMode::Default;
    g_stagedDisplay.tonemapper        = targetTonemap;
    enumEntities = g_activeRenderEnumEntities;
    boolEntities = g_activeRenderBoolEntities;
    ReleaseSRWLockExclusive(&g_uiLock);

    constexpr const char* kQualityEnumIds[] = {
        "TextureQuality",
        "MeshQuality",
        "EffectsQuality",
        "TerrainQuality",
        "UndergrowthQuality",
    };
    for (const char* uid : kQualityEnumIds) {
        SetProfileEnumIndexSeh(1, uid, targetQuality);
    }
    SetProfileEnumIndexSeh(1, "ShadowQuality", targetShadow);
    SetProfileEnumIndexSeh(1, "ReflectionQuality", targetRefl);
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
        if (IsPlausibleUserPtr(entAddr) &&
            SafeReadPtr(entAddr, vft) && vft == kVtableProfileOptionEntityEnum &&
            SafeReadPtr(entAddr + 0x28, entData) && IsPlausibleUserPtr(entData) &&
            SafeReadPtr(entData + 0x18, optAddr) && IsPlausibleUserPtr(optAddr) &&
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
        if (IsPlausibleUserPtr(entAddr) &&
            SafeReadPtr(entAddr, vft) && vft == kVtableProfileOptionEntityBool &&
            SafeReadPtr(entAddr + 0x28, entData) && IsPlausibleUserPtr(entData) &&
            SafeReadPtr(entData + 0x18, optAddr) && IsPlausibleUserPtr(optAddr) &&
            SafeReadI32(optAddr + 0x20, cat) && cat == 1 &&
            SafeReadCStr(optAddr + 0x18, uid) && uid &&
            (std::strcmp(uid, "HeadlightShadowsEnabled") == 0 || std::strcmp(uid, "MotionBlurEnabled") == 0)) {
            InvokeProfileEntitySyncSeh(ent, kAddrProfileOptionBoolSyncOut);
        }
    }

    g_applyingGraphicsPreset.store(false, std::memory_order_release);

    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiAliasing);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::UpscalerPreset);
    RefreshTrackedResScaleSlidersSeh();
    RefreshTrackedSharpnessSlidersSeh();
    SyncDisplayConditionalRowsVisibilitySeh();
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::Tonemapper);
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
            !SafeReadPtr(wAddr + 0x1C8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr)) {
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
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiLag2);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::NvidiaReflex);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::UpscalerPreset);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiAliasing);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::Tonemapper);

    RefreshTrackedResScaleSlidersSeh();
    RefreshTrackedSharpnessSlidersSeh();
    SyncDisplayConditionalRowsVisibilitySeh();
}


bool TryReadSelectedResolutionDimensionsSeh(uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0u;
    outH = 0u;
    void* resEnt = g_activeResolutionEntity.load(std::memory_order_acquire);
    const auto resAddr = reinterpret_cast<uintptr_t>(resEnt);
    uintptr_t resVft = 0;
    int32_t curIdx = -1;
    if (!IsPlausibleUserPtr(resAddr) ||
        !SafeReadPtr(resAddr, resVft) || resVft != kVtableProfileOptionEntityRes ||
        !SafeReadI32(resAddr + 0x44, curIdx) || curIdx < 0) {
        return false;
    }
    __try {
        struct ModePair {
            uint32_t width;
            uint32_t height;
        };
        ModePair* modeList = nullptr;
        uint32_t count = 0u;
        const auto fn = reinterpret_cast<FnResolutionGetModes>(kAddrResolutionGetModes);
        fn(reinterpret_cast<void**>(&modeList), &count);
        if (!modeList || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(modeList)) ||
            static_cast<uint32_t>(curIdx) >= count) {
            return false;
        }
        const ModePair sel = modeList[curIdx];
        if (sel.width >= 320u && sel.height >= 200u && sel.width <= 16384u && sel.height <= 16384u) {
            outW = sel.width;
            outH = sel.height;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return false;
    }
}

void CommitDisplayStateLive(const StagedDisplayState& state, bool forceWindowApply) noexcept {
    const Config prevCfg = Config::Get();
    const bool targetVsync = state.vsyncOn;
    const bool windowOrVsyncChanged =
        (prevCfg.windowMode != state.windowMode) || (prevCfg.vsync != targetVsync);

    Config cfg = prevCfg;
    cfg.windowMode = state.windowMode;
    cfg.vsync = targetVsync;
    cfg.maxFps = state.maxFps;
    cfg.antiLag2 = state.antiLag2;
    cfg.nvidiaReflex = state.nvidiaReflex;
    cfg.upscalerPreset = NormalizeFidelityFxPreset(state.upscalerPreset);
    cfg.resolutionScale = ClampResolutionScaleStep(state.resolutionScale, state.antiAliasing);
    cfg.antiAliasing = state.antiAliasing;
    cfg.upscalerSharpness = std::clamp(state.upscalerSharpness, 0.0f, 1.0f);
    cfg.ambientOcclusion = state.ambientOcclusion;
    cfg.lightingQuality = state.lightingQuality;
    cfg.reflectionQuality = state.reflectionQuality;
    cfg.tonemapper = state.tonemapper;
    Config::Update(cfg);

    display::SetTonemapperMode(cfg.tonemapper);
    display::SetVbaoEnabled(cfg.ambientOcclusion == AmbientOcclusionMode::Vbao);
    display::SetUnleashedShadowsEnabled(cfg.lightingQuality == LightingQualityMode::Unleashed);

    SetRenderProfileBoolSeh("FullscreenEnabled", state.windowMode == WindowMode::Fullscreen);
    SetRenderProfileBoolSeh("VSyncEnabled", state.vsyncOn);

    if (forceWindowApply || windowOrVsyncChanged) {
        uint32_t targetW = 0u;
        uint32_t targetH = 0u;
        if (state.windowMode == WindowMode::Fullscreen) {
            (void)TryReadSelectedResolutionDimensionsSeh(targetW, targetH);
        }
        display::ApplyWindowAndVSyncConfig(targetW, targetH);
    } else {
        frostbite::RequestImmediateSettingsSync();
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
    if (kind == CustomSelectorKind::DiscordRichPresence) {
        outCount = 2;
        return Config::Get().enableDiscordRichPresence ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
    }
    if (kind == CustomSelectorKind::GraphicsPreset) {
        outCount = 5; // 0..4 = Low..Unleashed; 5 = Custom (CanPrev = true, CanNext = false)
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
    case CustomSelectorKind::AntiLag2:
        outCount = 2;
        curIdx = g_stagedDisplay.antiLag2 ? 0 : 1; // 0 = "On" (Left), 1 = "Off" (Right)
        break;
    case CustomSelectorKind::NvidiaReflex:
        outCount = 3;
        curIdx = std::clamp(static_cast<int>(g_stagedDisplay.nvidiaReflex), 0, 2); // 0=Off, 1=On, 2=On+Boost
        break;
    case CustomSelectorKind::UpscalerPreset:
        if (IsUpscalerPresetLocked(g_stagedDisplay)) {
            outCount = 1;
            curIdx = 0;
        } else {
            outCount = 5; // 0=UltraPerformance, 1=Performance, 2=Balanced, 3=Quality, 4=NativeAA
            curIdx = UpscalerPresetToUiIndex(g_stagedDisplay.upscalerPreset);
        }
        break;
    case CustomSelectorKind::AntiAliasing:
        outCount = static_cast<int>(g_aaChoiceCount);
        curIdx = (outCount > 0) ? std::clamp(g_stagedDisplay.aaIndex, 0, outCount - 1) : 0;
        break;
    case CustomSelectorKind::Tonemapper:
        outCount = 3;
        curIdx = std::clamp(static_cast<int>(g_stagedDisplay.tonemapper), 0, 2); // 0=Default, 1=AgX, 2=GT7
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
        const bool enabled = (StepOnOffBool(cfg.enableImpulseTriggers, delta) == 0);
        cfg.enableImpulseTriggers = enabled;
        Config::Update(cfg);
        input::SetImpulseTriggersEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::SkipIntro) {
        Config cfg = Config::Get();
        const bool enabled = (StepOnOffBool(cfg.skipIntro, delta) == 0);
        cfg.skipIntro = enabled;
        Config::Update(cfg);
        gameplay::SetSkipIntroEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::SinglePlayerPause) {
        Config::SetSinglePlayerPauseEnabled(StepOnOffBool(Config::IsSinglePlayerPauseEnabled(), delta) == 0);
        return;
    }
    if (kind == CustomSelectorKind::DiscordRichPresence) {
        Config cfg = Config::Get();
        const bool enabled = (StepOnOffBool(cfg.enableDiscordRichPresence, delta) == 0);
        cfg.enableDiscordRichPresence = enabled;
        Config::Update(cfg);
        gameplay::SetDiscordRichPresenceEnabled(enabled);
        return;
    }
    if (kind == CustomSelectorKind::GraphicsPreset) {
        const int cur = DetectCurrentGraphicsPreset();
        const int target = (delta < 0) ? std::clamp(cur - 1, 0, 4) : std::clamp(cur + 1, 0, 4);
        ApplyGraphicsPreset(target);
        return;
    }
    if (kind == CustomSelectorKind::AudioSpeakers) {
        Config cfg = Config::Get();
        const int curIdx = std::clamp(static_cast<int>(cfg.speakers), 0, 3);
        const int nextIdx = std::clamp(curIdx + delta, 0, 3);
        cfg.speakers = static_cast<AudioSpeakersMode>(nextIdx);
        Config::Update(cfg);
        static constexpr const char* kSpeakerLabels[4] = {
            "Stereo", "Headphones", "5.1 Surround", "7.1 Surround",
        };
        log::Info("SettingsMenuMod: Audio Speakers changed -> %s.", kSpeakerLabels[nextIdx]);
        log::Flush();
        ApplyAudioSpeakersLiveSeh(cfg.speakers);
        return;
    }

    bool refreshPresetDependents = false;
    bool refreshAaDependents     = false;

    AcquireSRWLockExclusive(&g_uiLock);
    switch (kind) {
    case CustomSelectorKind::WindowMode:
        g_stagedDisplay.windowMode = static_cast<WindowMode>(
            std::clamp(static_cast<int>(g_stagedDisplay.windowMode) + delta, 0, 2));
        break;
    case CustomSelectorKind::VSync:
        g_stagedDisplay.vsyncOn = (StepOnOffBool(g_stagedDisplay.vsyncOn, delta) == 0);
        break;
    case CustomSelectorKind::LimitFps:
        if (g_fpsChoiceCount > 0) {
            const int maxIdx = static_cast<int>(g_fpsChoiceCount) - 1;
            const int nxt = std::clamp(g_stagedDisplay.fpsIndex + delta, 0, maxIdx);
            g_stagedDisplay.fpsIndex = nxt;
            g_stagedDisplay.maxFps = g_fpsChoices[static_cast<size_t>(nxt)].storedMaxFps;
        }
        break;
    case CustomSelectorKind::AntiLag2:
        g_stagedDisplay.antiLag2 = (StepOnOffBool(g_stagedDisplay.antiLag2, delta) == 0);
        break;
    case CustomSelectorKind::NvidiaReflex:
        g_stagedDisplay.nvidiaReflex = static_cast<ReflexMode>(
            std::clamp(static_cast<int>(g_stagedDisplay.nvidiaReflex) + delta, 0, 2));
        break;
    case CustomSelectorKind::UpscalerPreset:
        if (!IsUpscalerPresetLocked(g_stagedDisplay)) {
            const int cur = UpscalerPresetToUiIndex(g_stagedDisplay.upscalerPreset);
            const int nxt = std::clamp(cur + delta, 0, 4);
            if (nxt != cur) {
                g_stagedDisplay.upscalerPreset = UiIndexToUpscalerPreset(nxt);
                refreshPresetDependents = true;
            }
        }
        break;
    case CustomSelectorKind::AntiAliasing:
        if (g_aaChoiceCount > 0) {
            const int maxIdx = static_cast<int>(g_aaChoiceCount) - 1;
            const int nxt = std::clamp(g_stagedDisplay.aaIndex + delta, 0, maxIdx);
            if (nxt != g_stagedDisplay.aaIndex) {
                g_stagedDisplay.aaIndex = nxt;
                g_stagedDisplay.antiAliasing = g_aaChoices[static_cast<size_t>(nxt)].mode;
                g_stagedDisplay.resolutionScale = ClampResolutionScaleStep(
                    g_stagedDisplay.resolutionScale, g_stagedDisplay.antiAliasing);
                if (IsFidelityFxTemporalUpscaler(g_stagedDisplay.antiAliasing)) {
                    g_stagedDisplay.upscalerPreset = NormalizeFidelityFxPreset(g_stagedDisplay.upscalerPreset);
                }
                refreshAaDependents = true;
            }
        }
        break;
    case CustomSelectorKind::Tonemapper:
        g_stagedDisplay.tonemapper = static_cast<TonemapperMode>(
            std::clamp(static_cast<int>(g_stagedDisplay.tonemapper) + delta, 0, 2));
        break;
    default:
        break;
    }
    ReleaseSRWLockExclusive(&g_uiLock);

    if (refreshAaDependents) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::UpscalerPreset);
        RefreshTrackedResScaleSlidersSeh();
        RefreshTrackedSharpnessSlidersSeh();
        SyncDisplayConditionalRowsVisibilitySeh();
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    } else if (refreshPresetDependents) {
        RefreshTrackedResScaleSlidersSeh();
        RefreshTrackedSharpnessSlidersSeh();
        SyncDisplayConditionalRowsVisibilitySeh();
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    } else if (kind == CustomSelectorKind::Tonemapper) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    }
}

const char* FormatCustomSelectorValue(CustomSelectorKind kind) noexcept {
    static constexpr const char* kReflexSids[3] = {
        "ID_MENU_CONTENT_SETTINGS_OFF", "ID_MENU_CONTENT_SETTINGS_ON", "ID_RU_REFLEX_ON_BOOST",
    };
    static constexpr const char* kWindowModeSids[3] = {
        "ID_RU_WM_WINDOWED", "ID_RU_WM_BORDERLESS", "ID_RU_WM_FULLSCREEN",
    };
    static constexpr const char* kUpscalerPresetSids[5] = {
        "ID_RU_UPSCALER_PRESET_ULTRA_PERF",
        "ID_RU_UPSCALER_PRESET_PERF",
        "ID_RU_UPSCALER_PRESET_BALANCED",
        "ID_RU_UPSCALER_PRESET_QUALITY",
        "ID_RU_UPSCALER_PRESET_NATIVE_AA",
    };
    static constexpr const char* kTonemapperSids[3] = {
        "ID_RU_TONEMAPPER_DEFAULT", "ID_RU_TONEMAPPER_AGX", "ID_RU_TONEMAPPER_GT7",
    };
    static constexpr const char* kGraphicsPresetSids[5] = {
        "ID_MENU_CONTENT_SETTINGS_LOW",
        "ID_MENU_CONTENT_SETTINGS_MEDIUM",
        "ID_MENU_CONTENT_SETTINGS_HIGH",
        "ID_MENU_CONTENT_SETTINGS_ULTRA",
        "ID_RU_UNLEASHED",
    };
    static constexpr const char* kAudioSpeakerSids[4] = {
        "ID_RU_AUDIO_STEREO",
        "ID_MENU_AUDIO_SPEAKERS_HEADPHONES",
        "ID_RU_AUDIO_SURROUND_51",
        "ID_RU_AUDIO_SURROUND_71",
    };

    char* outBuf = g_selectorValueBufs[static_cast<size_t>(kind)].data();
    constexpr uint32_t kBufCap = 64U;

    int count = 0;
    const int idx = GetCustomSelectorIndexAndCount(kind, count);

    switch (kind) {
    case CustomSelectorKind::ImpulseTriggers:
    case CustomSelectorKind::SkipIntro:
    case CustomSelectorKind::SinglePlayerPause:
    case CustomSelectorKind::DiscordRichPresence:
    case CustomSelectorKind::VSync:
    case CustomSelectorKind::AntiLag2:
        LocalizeSidToBuffer(
            idx == 0 ? "ID_MENU_CONTENT_SETTINGS_ON" : "ID_MENU_CONTENT_SETTINGS_OFF",
            outBuf,
            kBufCap);
        return outBuf;

    case CustomSelectorKind::NvidiaReflex:
        LocalizeSidToBuffer(kReflexSids[std::clamp(idx, 0, 2)], outBuf, kBufCap);
        return outBuf;

    case CustomSelectorKind::WindowMode:
        LocalizeSidToBuffer(kWindowModeSids[std::clamp(idx, 0, 2)], outBuf, kBufCap);
        return outBuf;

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

    case CustomSelectorKind::UpscalerPreset: {
        bool locked = false;
        AcquireSRWLockShared(&g_uiLock);
        locked = IsUpscalerPresetLocked(g_stagedDisplay);
        ReleaseSRWLockShared(&g_uiLock);
        const char* sid = locked ? "ID_RU_UPSCALER_PRESET_NA" : kUpscalerPresetSids[std::clamp(idx, 0, 4)];
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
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

    case CustomSelectorKind::Tonemapper:
        LocalizeSidToBuffer(kTonemapperSids[std::clamp(idx, 0, 2)], outBuf, kBufCap);
        return outBuf;

    case CustomSelectorKind::GraphicsPreset: {
        const char* sid = (idx >= 0 && idx < 5) ? kGraphicsPresetSids[idx] : "ID_RU_PRESET_CUSTOM";
        LocalizeSidToBuffer(sid, outBuf, kBufCap);
        return outBuf;
    }

    case CustomSelectorKind::AudioSpeakers:
        LocalizeSidToBuffer(kAudioSpeakerSids[std::clamp(idx, 0, 3)], outBuf, kBufCap);
        return outBuf;

    default:
        outBuf[0] = '\0';
        return outBuf;
    }
}

// ============================================================================
// Hook Detours
// ============================================================================

void __fastcall Hooked_GetStringById(const char* sid, char* outBuf, uint32_t bufSize) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (ResolveCustomStringOrFallbackSeh(sid, outBuf, bufSize)) {
        return;
    }
    g_getStringByIdHook->call<void>(sid, outBuf, bufSize);
}

void __fastcall Hooked_LocMgrGetStringVt17(void* self, const char* sid, char* outBuf, uint32_t bufSize) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (ResolveCustomStringOrFallbackSeh(sid, outBuf, bufSize)) {
        return;
    }
    g_locMgrVt17Hook->call<void>(self, sid, outBuf, bufSize);
}


template <typename EnumT>
void SyncTierBeforeSave(
    const char* uniqueId,
    int32_t curIdx,
    int32_t extendedIdx,
    int32_t stockSafeIdx,
    const std::atomic<bool>& promotedFlag,
    EnumT Config::* cfgField,
    EnumT extendedValue,
    EnumT defaultValue,
    void (*setDisplayFn)(bool),
    bool& outClamped) noexcept {
    outClamped = (curIdx == extendedIdx);
    if (outClamped) {
        Config cfg = Config::Get();
        if (cfg.*cfgField != extendedValue) {
            cfg.*cfgField = extendedValue;
            Config::Update(cfg);
        }
        if (setDisplayFn) {
            setDisplayFn(true);
        }
        // Clamp to stock-valid value while Frostbite synchronously serializes
        // PROFILEOPTIONS_profile so disabling the mod never crashes stock NFS14.exe.
        SetProfileEnumIndexSeh(1, uniqueId, stockSafeIdx);
    } else if ((curIdx >= 0 && curIdx < stockSafeIdx) ||
               (curIdx == stockSafeIdx && promotedFlag.load(std::memory_order_acquire))) {
        Config cfg = Config::Get();
        if (cfg.*cfgField != defaultValue) {
            cfg.*cfgField = defaultValue;
            Config::Update(cfg);
            if (setDisplayFn) {
                setDisplayFn(false);
            }
        }
    }
}

bool __fastcall Hooked_ProfileOptionsSaveSettings(void* mgr) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int32_t curAo = GetProfileEnumIndexSeh(1, "AmbientOcclusion", -1);
    const bool isExtendedAo = (curAo == 3 || curAo == 4);
    if (isExtendedAo) {
        const AmbientOcclusionMode targetAo =
            (curAo == 4) ? AmbientOcclusionMode::Vbao : AmbientOcclusionMode::HbaoFull;
        Config cfg = Config::Get();
        if (cfg.ambientOcclusion != targetAo) {
            cfg.ambientOcclusion = targetAo;
            Config::Update(cfg);
        }
        display::SetVbaoEnabled(targetAo == AmbientOcclusionMode::Vbao);
        // Clamp to stock-valid HBAO (2) while Frostbite synchronously serializes
        // PROFILEOPTIONS_profile so disabling the mod never crashes stock NFS14.exe.
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", 2);
    } else if (curAo == 0 || curAo == 1 ||
               (curAo == 2 && g_aoPromotedToProfile.load(std::memory_order_acquire))) {
        Config cfg = Config::Get();
        if (cfg.ambientOcclusion != AmbientOcclusionMode::Default) {
            cfg.ambientOcclusion = AmbientOcclusionMode::Default;
            Config::Update(cfg);
            display::SetVbaoEnabled(false);
        }
    }

    const int32_t curShadow = GetProfileEnumIndexSeh(1, "ShadowQuality", -1);
    bool isExtendedShadow = false;
    SyncTierBeforeSave<LightingQualityMode>(
        "ShadowQuality", curShadow, 4, 3, g_shadowPromotedToProfile,
        &Config::lightingQuality, LightingQualityMode::Unleashed, LightingQualityMode::Default,
        &display::SetUnleashedShadowsEnabled, isExtendedShadow);

    const int32_t curRefl = GetProfileEnumIndexSeh(1, "ReflectionQuality", -1);
    bool isExtendedRefl = false;
    SyncTierBeforeSave<ReflectionQualityMode>(
        "ReflectionQuality", curRefl, 4, 3, g_reflectionPromotedToProfile,
        &Config::reflectionQuality, ReflectionQualityMode::Unleashed, ReflectionQualityMode::Default,
        nullptr, isExtendedRefl);

    const bool ok = g_saveSettingsHook->call<bool>(mgr);

    if (isExtendedAo) {
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", curAo);
    }
    if (isExtendedShadow) {
        SetProfileEnumIndexSeh(1, "ShadowQuality", curShadow);
    }
    if (isExtendedRefl) {
        SetProfileEnumIndexSeh(1, "ReflectionQuality", curRefl);
    }
    (void)Config::Save();
    return ok;
}

const char* __fastcall Hooked_SelectorListGetValue(void* self) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    CustomSelectorKind kind{};
    if (TryFindCustomSelectorKindSeh(self, kind)) {
        return FormatCustomSelectorValue(kind);
    }
    return g_selectorGetValueHook->call<const char*>(self);
}

bool __fastcall Hooked_SelectorListCanPrev(void* self) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    bool resScaleLocked = false;
    AcquireSRWLockShared(&g_uiLock);
    resScaleLocked = IsResolutionScaleLocked(g_stagedDisplay);
    ReleaseSRWLockShared(&g_uiLock);
    if (resScaleLocked) {
        RefreshTrackedResScaleSlidersSeh();
    }
    uintptr_t weakToken = 0;
    uintptr_t rawTarget = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x80, weakToken) || !IsPlausibleUserPtr(weakToken) ||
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    g_profileOptionBoolSyncOutHook->call<void>(self);

    if (!self) {
        return;
    }
    uintptr_t selfData = 0;
    uintptr_t optPtr = 0;
    int32_t cat = -1;
    const char* uid = nullptr;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleUserPtr(selfData) &&
        SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleUserPtr(optPtr) &&
        SafeReadI32(optPtr + 0x20, cat) && cat == 1 &&
        SafeReadCStr(optPtr + 0x18, uid) && uid &&
        (std::strcmp(uid, "HeadlightShadowsEnabled") == 0 || std::strcmp(uid, "MotionBlurEnabled") == 0)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeRenderBoolEntities, self, kVtableProfileOptionEntityBool);
        ReleaseSRWLockExclusive(&g_uiLock);
    }
}

void* __fastcall Hooked_ProfileOptionResCtor(void* self, void* params, const void* data) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    void* constructed = g_profileOptionResCtorHook->call<void*>(self, params, data);
    if (constructed) {
        g_activeResolutionEntity.store(constructed, std::memory_order_release);
        RefreshTrackedScreenResArrowsSeh();
    }
    return constructed;
}

void __fastcall Hooked_ProfileOptionResOnEvent(void* self, const void* entityEvent) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (self) {
        g_activeResolutionEntity.store(self, std::memory_order_release);
    }
    g_profileOptionResOnEventHook->call<void>(self, entityEvent);
    RefreshTrackedScreenResArrowsSeh();
}

void __fastcall Hooked_ProfileOptionEnumSyncOutput(void* self) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (self) {
        uintptr_t selfData = 0;
        uintptr_t optPtr = 0;
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleUserPtr(selfData) &&
            SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleUserPtr(optPtr) &&
            SafeReadI32(optPtr + 0x20, cat) &&
            SafeReadCStr(optPtr + 0x18, uid) && uid) {
            if (cat == 1 && std::strcmp(uid, "AmbientOcclusion") == 0) {
                PatchAmbientOcclusionTiers(reinterpret_cast<void*>(optPtr));
            } else if (cat == 1 && std::strcmp(uid, "ShadowQuality") == 0) {
                PatchShadowQualityTiers(reinterpret_cast<void*>(optPtr));
            } else if (cat == 1 && std::strcmp(uid, "ReflectionQuality") == 0) {
                PatchReflectionQualityTiers(reinterpret_cast<void*>(optPtr));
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
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(self) + 0x28, selfData) && IsPlausibleUserPtr(selfData) &&
        SafeReadPtr(selfData + 0x18, optPtr) && IsPlausibleUserPtr(optPtr) &&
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    g_selectorWidgetOnInitHook->call<void>(widget);
    if (!widget) {
        return;
    }
    uintptr_t ifaceAddr = 0;
    if (!SafeReadPtr(reinterpret_cast<uintptr_t>(widget) + 0x1C8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr)) {
        return;
    }
    if (IsScreenResSelectorIfaceSeh(reinterpret_cast<const void*>(ifaceAddr))) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeScreenResWidgets, widget, kVtableSelectorWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        InvokeSelectorArrowsRefreshSeh(widget);
        return;
    }
    CustomSelectorKind kind{};
    if (!TryFindCustomSelectorKindSeh(reinterpret_cast<const void*>(ifaceAddr), kind)) {
        return;
    }
    bool upscalerVisible = true;
    AcquireSRWLockExclusive(&g_uiLock);
    if (kind == CustomSelectorKind::AntiAliasing) {
        const auto& fsrCap = display::GetCachedFsrDx12Capability();
        const bool fsr3Supported = fsrCap.fsr3.supported;
        const bool fsr4Supported = fsrCap.fsr4.supported;
        if (g_aaBuiltFsr3 != fsr3Supported || g_aaBuiltFsr4 != fsr4Supported) {
            RebuildAaChoicesLocked(g_stagedDisplay.antiAliasing);
        }
    } else if (kind == CustomSelectorKind::UpscalerPreset) {
        upscalerVisible = !IsUpscalerPresetLocked(g_stagedDisplay);
    }
    RegisterEntitySlotLocked(
        g_activeSelectorWidgets[static_cast<size_t>(kind)], widget, kVtableSelectorWidget);
    ReleaseSRWLockExclusive(&g_uiLock);

    if (kind == CustomSelectorKind::UpscalerPreset) {
        ApplyMenuItemVisibilitySeh(widget, upscalerVisible);
    }
    RefreshTrackedSelectorWidgetSeh(kind);
}

void __fastcall Hooked_SubMenuStaticOnEnter(void* self, void* arg2, uint32_t* selectedIndexPtr) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);

    const void* expectedSubMenuData = g_displaySubMenuData.load(std::memory_order_acquire);
    bool isDisplaySubMenu = false;
    if (self && expectedSubMenuData) {
        const auto sAddr = reinterpret_cast<uintptr_t>(self);
        uintptr_t vft = 0;
        uintptr_t dataPtr = 0;
        if (SafeReadPtr(sAddr, vft) && vft == kVtableSubMenuStaticWidget &&
            SafeReadPtr(sAddr + 0x28ULL, dataPtr) &&
            reinterpret_cast<const void*>(dataPtr) == expectedSubMenuData) {
            isDisplaySubMenu = true;
        }
    }

    // Restore the full menu item list before original onEnterSubMenu so it binds every row.
    if (isDisplaySubMenu) {
        uintptr_t beginSnap = 0;
        std::array<void*, kMaxDisplayMenuRows> allItems{};
        size_t allCount = 0;
        bool matchesTracked = false;
        AcquireSRWLockShared(&g_uiLock);
        if (self == g_activeDisplaySubMenu && g_displayAllMenuItemCount > 0) {
            matchesTracked = true;
            beginSnap = g_displayMenuItemsBeginSnapshot;
            allItems = g_displayAllMenuItems;
            allCount = g_displayAllMenuItemCount;
        }
        ReleaseSRWLockShared(&g_uiLock);

        if (matchesTracked) {
            const auto sAddr = reinterpret_cast<uintptr_t>(self);
            uintptr_t curBegin = 0;
            uintptr_t curCap = 0;
            if (SafeReadPtr(sAddr + 0x320ULL, curBegin) && curBegin == beginSnap &&
                SafeReadPtr(sAddr + 0x330ULL, curCap) && curCap >= curBegin &&
                ((curCap - curBegin) / sizeof(void*)) >= allCount) {
                for (size_t i = 0; i < allCount; ++i) {
                    WriteFieldSafe<void*>(curBegin + i * sizeof(void*), allItems[i]);
                }
                WriteFieldSafe<uintptr_t>(sAddr + 0x328ULL, curBegin + allCount * sizeof(void*));
            }
        }
    }

    g_subMenuStaticOnEnterHook->call<void>(self, arg2, selectedIndexPtr);

    if (!isDisplaySubMenu) {
        return;
    }

    const auto sAddr = reinterpret_cast<uintptr_t>(self);
    uintptr_t itemsBegin = 0;
    uintptr_t itemsEnd = 0;
    uintptr_t itemsCap = 0;
    if (!SafeReadPtr(sAddr + 0x320ULL, itemsBegin) ||
        !SafeReadPtr(sAddr + 0x328ULL, itemsEnd) ||
        !SafeReadPtr(sAddr + 0x330ULL, itemsCap) ||
        !IsPlausibleUserPtr(itemsBegin) ||
        itemsEnd < itemsBegin ||
        itemsCap < itemsEnd) {
        return;
    }
    const size_t itemCount = (itemsEnd - itemsBegin) / sizeof(void*);
    if (itemCount == 0 || itemCount > kMaxDisplayMenuRows) {
        return;
    }

    void* upscalerRowRef  = g_upscalerPresetRowRef.load(std::memory_order_acquire);
    void* resScaleRowRef  = g_resScaleRowRef.load(std::memory_order_acquire);
    void* sharpnessRowRef = g_sharpnessRowRef.load(std::memory_order_acquire);
    void* resScaleIfaceData = g_resScaleIfaceData.load(std::memory_order_acquire);
    void* sharpnessIfaceData = g_sharpnessIfaceData.load(std::memory_order_acquire);
    const void* upscalerIfaceData = nullptr;
    AcquireSRWLockShared(&g_uiLock);
    upscalerIfaceData = g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::UpscalerPreset)];
    ReleaseSRWLockShared(&g_uiLock);

    auto matchDisplayRowItem = [](uintptr_t itemAddr, void* rowRef, uintptr_t ifaceOff, const void* ifaceData) noexcept -> bool {
        uintptr_t refPtr = 0;
        uintptr_t refData = 0;
        if (rowRef &&
            SafeReadPtr(itemAddr + 0x118ULL, refPtr) && IsPlausibleUserPtr(refPtr) &&
            SafeReadPtr(refPtr + 0x28ULL, refData) &&
            reinterpret_cast<void*>(refData) == rowRef) {
            return true;
        }
        if (ifaceData) {
            uintptr_t ifacePtr = 0;
            uintptr_t liveIfaceData = 0;
            if (SafeReadPtr(itemAddr + ifaceOff, ifacePtr) && IsPlausibleUserPtr(ifacePtr) &&
                SafeReadPtr(ifacePtr + 0x28ULL, liveIfaceData) &&
                reinterpret_cast<const void*>(liveIfaceData) == ifaceData) {
                return true;
            }
        }
        return false;
    };

    std::array<void*, kMaxDisplayMenuRows> captured{};
    void* foundUpscaler = nullptr;
    void* foundResScale = nullptr;
    void* foundSharpness = nullptr;
    for (size_t i = 0; i < itemCount; ++i) {
        uintptr_t itemAddr = 0;
        if (!SafeReadPtr(itemsBegin + i * sizeof(void*), itemAddr) || !IsPlausibleUserPtr(itemAddr)) {
            return;
        }
        captured[i] = reinterpret_cast<void*>(itemAddr);

        if (!foundUpscaler && matchDisplayRowItem(itemAddr, upscalerRowRef, 0x1C8ULL, upscalerIfaceData)) {
            foundUpscaler = reinterpret_cast<void*>(itemAddr);
        }
        if (!foundResScale && matchDisplayRowItem(itemAddr, resScaleRowRef, 0x1D8ULL, resScaleIfaceData)) {
            foundResScale = reinterpret_cast<void*>(itemAddr);
        }
        if (!foundSharpness && matchDisplayRowItem(itemAddr, sharpnessRowRef, 0x1D8ULL, sharpnessIfaceData)) {
            foundSharpness = reinterpret_cast<void*>(itemAddr);
        }
    }

    if (foundUpscaler || foundResScale || foundSharpness) {
        AcquireSRWLockExclusive(&g_uiLock);
        g_activeDisplaySubMenu = self;
        g_displayMenuItemsBeginSnapshot = itemsBegin;
        g_displayAllMenuItems = captured;
        g_displayAllMenuItemCount = itemCount;
        g_displayUpscalerMenuItem = foundUpscaler;
        g_displayResScaleMenuItem = foundResScale;
        g_displaySharpnessMenuItem = foundSharpness;
        ReleaseSRWLockExclusive(&g_uiLock);
    }

    SyncDisplayConditionalRowsVisibilitySeh();
}

void __fastcall Hooked_SliderWidgetOnInit(void* widget) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        int scale = 100;
        AcquireSRWLockShared(&g_uiLock);
        scale = ResolveDisplayedResolutionScale(g_stagedDisplay);
        ReleaseSRWLockShared(&g_uiLock);
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(scale));
    }
    if (void* sharpIface = g_sharpnessIfaceData.load(std::memory_order_acquire); sharpIface != nullptr) {
        float sharpness = 0.50f;
        AcquireSRWLockShared(&g_uiLock);
        sharpness = g_stagedDisplay.upscalerSharpness;
        ReleaseSRWLockShared(&g_uiLock);
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(sharpIface) + 0x30,
            SharpnessToSliderNorm(sharpness));
    }
    if (void* masterIface = g_masterVolIfaceData.load(std::memory_order_acquire); masterIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(masterIface) + 0x30,
            MasterVolumeToSliderNorm(Config::Get().masterVolume));
    }
    if (void* dzIface = g_stickDeadzoneIfaceData.load(std::memory_order_acquire); dzIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(dzIface) + 0x30,
            StickDeadzoneToSliderNorm(Config::Get().stickDeadzone));
    }

    g_sliderWidgetOnInitHook->call<void>(widget);

    if (IsCustomMasterVolSliderWidgetSeh(widget)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeMasterVolSliderWidgets, widget, kVtableSliderWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncMasterVolSliderWidgetVisuals(widget, Config::Get().masterVolume);
        return;
    }

    if (IsCustomStickDeadzoneSliderWidgetSeh(widget)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeStickDeadzoneSliderWidgets, widget, kVtableSliderWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncStickDeadzoneSliderWidgetVisuals(widget, Config::Get().stickDeadzone);
        return;
    }

    if (IsCustomSharpnessSliderWidgetSeh(widget)) {
        float sharpness = 0.50f;
        bool locked = false;
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterEntitySlotLocked(g_activeSharpnessSliderWidgets, widget, kVtableSliderWidget);
        sharpness = g_stagedDisplay.upscalerSharpness;
        locked = IsSharpnessLocked(g_stagedDisplay);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncSharpnessSliderWidgetVisuals(widget, sharpness, locked);
        ApplyMenuItemVisibilitySeh(widget, !locked);
        return;
    }

    if (!IsCustomResScaleSliderWidgetSeh(widget)) {
        return;
    }

    int scale = 100;
    bool locked = false;
    AcquireSRWLockExclusive(&g_uiLock);
    RegisterEntitySlotLocked(g_activeResScaleSliderWidgets, widget, kVtableSliderWidget);
    scale = ResolveDisplayedResolutionScale(g_stagedDisplay);
    locked = IsResolutionScaleLocked(g_stagedDisplay);
    ReleaseSRWLockExclusive(&g_uiLock);

    SyncResScaleSliderWidgetVisuals(widget, scale, locked);
    ApplyMenuItemVisibilitySeh(widget, !locked);
}

bool __fastcall Hooked_SliderWidgetOnInput(void* widget, int action) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const bool isMasterVol     = IsCustomMasterVolSliderWidgetSeh(widget);
    const bool isStickDeadzone = !isMasterVol && IsCustomStickDeadzoneSliderWidgetSeh(widget);
    const bool isSharpness     = !isMasterVol && !isStickDeadzone && IsCustomSharpnessSliderWidgetSeh(widget);
    const bool isResScale      = !isMasterVol && !isStickDeadzone && !isSharpness && IsCustomResScaleSliderWidgetSeh(widget);
    if (!isMasterVol && !isStickDeadzone && !isSharpness && !isResScale) {
        return g_sliderWidgetOnInputHook->call<bool>(widget, action);
    }

    uintptr_t widgetData = 0;
    uintptr_t ifaceAddr  = 0;
    int32_t incAction    = 3;
    int32_t decAction    = 2;
    const auto wAddr = reinterpret_cast<uintptr_t>(widget);
    if (SafeReadPtr(wAddr + 0x28, widgetData) && IsPlausibleUserPtr(widgetData)) {
        (void)SafeReadI32(widgetData + 0xC0, incAction);
        (void)SafeReadI32(widgetData + 0xC4, decAction);
    }
    (void)SafeReadPtr(wAddr + 0x1D8, ifaceAddr);

    if (action != decAction && action != incAction) {
        return false;
    }
    const bool decrease = (action == decAction);

    if (isMasterVol) {
        Config cfg = Config::Get();
        const int curVol = std::clamp(cfg.masterVolume, 0, 100);
        const int newVol = StepSliderValue(curVol, 0, 100, 5, decrease);
        if (newVol != curVol) {
            cfg.masterVolume = newVol;
            Config::Update(cfg);
            ApplyMasterVolumeLiveSeh(newVol);
            SyncMasterVolSliderWidgetVisuals(widget, newVol);
        }
        return true;
    }

    if (isStickDeadzone) {
        Config cfg = Config::Get();
        const int curDz = std::clamp(cfg.stickDeadzone, 0, 30);
        const int newDz = StepSliderValue(curDz, 0, 30, 2, decrease);
        if (newDz != curDz) {
            cfg.stickDeadzone = newDz;
            Config::Update(cfg);
            frostbite::RequestImmediateSettingsSync();
            SyncStickDeadzoneSliderWidgetVisuals(widget, newDz);
        }
        return true;
    }

    StagedDisplayState stagedCopy{};
    AcquireSRWLockShared(&g_uiLock);
    stagedCopy = g_stagedDisplay;
    ReleaseSRWLockShared(&g_uiLock);

    if (isSharpness) {
        if (IsSharpnessLocked(stagedCopy)) {
            SyncSharpnessSliderWidgetVisuals(widget, stagedCopy.upscalerSharpness, true);
            return false;
        }
        const int curPct = SharpnessToPercent(stagedCopy.upscalerSharpness);
        const int newPct = StepSliderValue(curPct, 0, 100, 5, decrease);
        if (newPct != curPct) {
            const float newSharp = static_cast<float>(newPct) / 100.0f;
            AcquireSRWLockExclusive(&g_uiLock);
            g_stagedDisplay.upscalerSharpness = newSharp;
            ReleaseSRWLockExclusive(&g_uiLock);

            SyncSharpnessSliderWidgetVisuals(widget, newSharp, false);
            if (IsPlausibleUserPtr(ifaceAddr)) {
                FireEntityEventOnSelfSeh(
                    reinterpret_cast<void*>(ifaceAddr),
                    static_cast<uint32_t>(decrease ? kEvent_SliderDecrease : kEvent_SliderIncrease));
            }
        }
        return true;
    }

    if (IsResolutionScaleLocked(stagedCopy)) {
        const int presetScale = ResolveDisplayedResolutionScale(stagedCopy);
        SyncResScaleSliderWidgetVisuals(widget, presetScale, true);
        return false;
    }

    const int minScale = GetMinManualResolutionScale(stagedCopy.antiAliasing);
    const int maxScale = 150;
    const int curScale = std::clamp(stagedCopy.resolutionScale, minScale, maxScale);
    const int newScale = StepSliderValue(curScale, minScale, maxScale, 5, decrease);
    const uint32_t firedEventId = static_cast<uint32_t>(decrease ? kEvent_SliderDecrease : kEvent_SliderIncrease);

    if (newScale != curScale) {
        AcquireSRWLockExclusive(&g_uiLock);
        g_stagedDisplay.resolutionScale = newScale;
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncResScaleSliderWidgetVisuals(widget, newScale, false);
        if (IsConditionalFsr1Mode(stagedCopy.antiAliasing) && ((curScale < 100) != (newScale < 100))) {
            RefreshTrackedSharpnessSlidersSeh();
            SyncDisplayConditionalRowsVisibilitySeh();
        }
        if (IsPlausibleUserPtr(ifaceAddr) && firedEventId != 0) {
            FireEntityEventOnSelfSeh(reinterpret_cast<void*>(ifaceAddr), firedEventId);
        }
    }
    return true;
}

void RefreshTrackedSliderArraySeh(
    const std::array<void*, kMaxTrackedWidgetSlots>& globalSlots,
    int value,
    void (*syncFn)(void*, int)) noexcept {
    std::array<void*, kMaxTrackedWidgetSlots> copy{};
    AcquireSRWLockShared(&g_uiLock);
    copy = globalSlots;
    ReleaseSRWLockShared(&g_uiLock);
    for (void* sliderWidget : copy) {
        if (sliderWidget) {
            syncFn(sliderWidget, value);
        }
    }
}

void HandleGameplayRestoreDefault() noexcept {
    const Config shipped = Config::GetShippedDefaults();
    Config cfg = Config::Get();
    cfg.enableImpulseTriggers = shipped.enableImpulseTriggers;
    cfg.stickDeadzone = shipped.stickDeadzone;
    cfg.skipIntro = shipped.skipIntro;
    cfg.singlePlayerPause = shipped.singlePlayerPause;
    cfg.enableDiscordRichPresence = shipped.enableDiscordRichPresence;
    Config::Update(cfg);

    input::SetImpulseTriggersEnabled(shipped.enableImpulseTriggers);
    frostbite::RequestImmediateSettingsSync();
    gameplay::SetSkipIntroEnabled(shipped.skipIntro);
    gameplay::SetDiscordRichPresenceEnabled(shipped.enableDiscordRichPresence);

    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::ImpulseTriggers);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SkipIntro);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SinglePlayerPause);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::DiscordRichPresence);
    RefreshTrackedSliderArraySeh(
        g_activeStickDeadzoneSliderWidgets, shipped.stickDeadzone, &SyncStickDeadzoneSliderWidgetVisuals);
}

void HandleAudioRestoreDefault() noexcept {
    const Config shipped = Config::GetShippedDefaults();
    Config cfg = Config::Get();
    cfg.masterVolume = shipped.masterVolume;
    cfg.speakers = shipped.speakers;
    Config::Update(cfg);

    ApplyMasterVolumeLiveSeh(shipped.masterVolume);
    ApplyAudioSpeakersLiveSeh(shipped.speakers);

    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AudioSpeakers);
    RefreshTrackedSliderArraySeh(
        g_activeMasterVolSliderWidgets, shipped.masterVolume, &SyncMasterVolSliderWidgetVisuals);
}

void HandleDisplayAnchorEvent(fb::s32 evId) noexcept {
    if (evId == kEvent_Snapshot) {
        SyncStagedStateFromLiveConfig();
        RefreshAllDisplayCustomWidgets();
    } else if (evId == kEvent_Apply) {
        const int32_t curAo = GetProfileEnumIndexSeh(1, "AmbientOcclusion", 2);
        const AmbientOcclusionMode wantAo =
            (curAo == 4) ? AmbientOcclusionMode::Vbao
          : (curAo == 3) ? AmbientOcclusionMode::HbaoFull
                         : AmbientOcclusionMode::Default;
        const int32_t curShadow = GetProfileEnumIndexSeh(1, "ShadowQuality", 3);
        const LightingQualityMode wantLighting =
            (curShadow == 4) ? LightingQualityMode::Unleashed : LightingQualityMode::Default;
        const int32_t curRefl = GetProfileEnumIndexSeh(1, "ReflectionQuality", 3);
        const ReflectionQualityMode wantReflection =
            (curRefl == 4) ? ReflectionQualityMode::Unleashed : ReflectionQualityMode::Default;
        StagedDisplayState toApply{};
        AcquireSRWLockExclusive(&g_uiLock);
        g_stagedDisplay.ambientOcclusion  = wantAo;
        g_stagedDisplay.lightingQuality   = wantLighting;
        g_stagedDisplay.reflectionQuality = wantReflection;
        toApply = g_stagedDisplay;
        g_snapshotDisplay = toApply;
        ReleaseSRWLockExclusive(&g_uiLock);

        CommitDisplayStateLive(toApply, true);
        (void)Config::Save();
        ru::state::NotifyPausedSceneDirty();
    } else if (evId == kEvent_Revert) {
        StagedDisplayState restored{};
        AcquireSRWLockExclusive(&g_uiLock);
        g_stagedDisplay = g_snapshotDisplay;
        restored = g_stagedDisplay;
        ReleaseSRWLockExclusive(&g_uiLock);

        CommitDisplayStateLive(restored, false);
        RefreshAllDisplayCustomWidgets();
        ru::state::NotifyPausedSceneDirty();
    } else if (evId == kEvent_RestoreDefault) {
        const Config shipped = Config::GetShippedDefaults();
        const double refreshHz = frostbite::GetPrimaryDisplayRefreshHz();
        const bool defaultVsync = shipped.vsync;
        const int defaultScale = ClampResolutionScaleStep(shipped.resolutionScale, shipped.antiAliasing);

        AcquireSRWLockExclusive(&g_uiLock);
        g_stagedDisplay.windowMode = shipped.windowMode;
        g_stagedDisplay.vsyncOn = defaultVsync;
        g_stagedDisplay.antiLag2 = shipped.antiLag2;
        g_stagedDisplay.nvidiaReflex = shipped.nvidiaReflex;
        g_stagedDisplay.upscalerPreset = NormalizeFidelityFxPreset(shipped.upscalerPreset);
        g_stagedDisplay.resolutionScale = defaultScale;
        g_stagedDisplay.upscalerSharpness = shipped.upscalerSharpness;
        g_stagedDisplay.ambientOcclusion = shipped.ambientOcclusion;
        g_stagedDisplay.lightingQuality = shipped.lightingQuality;
        g_stagedDisplay.reflectionQuality = shipped.reflectionQuality;
        g_stagedDisplay.tonemapper = shipped.tonemapper;
        RebuildDisplayChoiceTablesLocked(shipped.maxFps, shipped.antiAliasing, refreshHz);
        ReleaseSRWLockExclusive(&g_uiLock);

        // Override vanilla's FullscreenEnabled = 1 default with shipped Borderless (0) & VSync = On (1)
        SetRenderProfileBoolSeh("FullscreenEnabled", shipped.windowMode == WindowMode::Fullscreen);
        SetRenderProfileBoolSeh("VSyncEnabled", defaultVsync);

        RefreshAllDisplayCustomWidgets();
        ru::state::NotifyPausedSceneDirty();
    }
}

void __fastcall Hooked_ProfileOptionBoolOnEvent(void* self, const void* entityEvent) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    if ((gpAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == gpAnchorData) ||
        (gpAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == gpAnchorOpt)) {
        if (evId == kEvent_RestoreDefault) {
            HandleGameplayRestoreDefault();
        }
        return;
    }

    // 1b. AUDIO Settings Reset to Default (anchored on Obj[56] VoipEnabled across all compartments)
    const void* auAnchorData = g_audioAnchorBoolData.load(std::memory_order_acquire);
    const void* auAnchorOpt  = g_audioAnchorOptionAsset.load(std::memory_order_acquire);
    bool isAudioAnchor =
        (auAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == auAnchorData) ||
        (auAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == auAnchorOpt);
    if (!isAudioAnchor && IsPlausibleUserPtr(optPtr)) {
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadI32(optPtr + 0x20, cat) && cat == 0 &&
            SafeReadCStr(optPtr + 0x18, uid) && uid && std::strcmp(uid, "VoipEnabled") == 0) {
            isAudioAnchor = true;
        }
    }
    if (isAudioAnchor) {
        if (evId == kEvent_RestoreDefault) {
            HandleAudioRestoreDefault();
        }
        return;
    }

    // Track HeadlightShadowsEnabled & MotionBlurEnabled bool changes so Graphics Preset stays live-synced
    bool isRenderPresetBool = false;
    if (IsPlausibleUserPtr(optPtr)) {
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
    if (!isDisplayAnchor && IsPlausibleUserPtr(optPtr)) {
        int32_t cat = -1;
        const char* uid = nullptr;
        if (SafeReadI32(optPtr + 0x20, cat) && cat == 1 &&
            SafeReadCStr(optPtr + 0x18, uid) && uid && std::strcmp(uid, "MotionBlurEnabled") == 0) {
            isDisplayAnchor = true;
        }
    }

    if (isDisplayAnchor) {
        HandleDisplayAnchorEvent(evId);
    }

    if (isRenderPresetBool && !g_applyingGraphicsPreset.load(std::memory_order_acquire) &&
        (evId == kEvent_SetTrue || evId == kEvent_SetFalse || evId == kEvent_Toggle ||
         evId == kEvent_Revert || evId == kEvent_RestoreDefault)) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    }
}

template <typename FnPtr>
bool InstallVerifiedInline(
    uintptr_t targetAddr,
    FnPtr detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    const uint8_t (&expectedProlog)[16],
    uintptr_t expectedEnd = 0,
    bool exactEnd = false) {
    const uintptr_t pdataEnd = (expectedEnd != 0) ? expectedEnd : targetAddr;
    return ru::hooks::InstallInlineHookVerified(
        outHook, targetAddr, pdataEnd, expectedProlog, sizeof(expectedProlog),
        reinterpret_cast<void*>(detour), label, exactEnd);
}

template <typename EnumT>
void SyncUnleashedTierProfile(
    std::atomic<bool>& promotedFlag,
    const char* uniqueId,
    EnumT Config::* cfgField,
    EnumT unleashedVal,
    EnumT defaultVal,
    void (*setDisplayFn)(bool)) noexcept {
    if (promotedFlag.load(std::memory_order_acquire)) {
        return;
    }
    const int32_t cur = GetProfileEnumIndexSeh(1, uniqueId, -1);
    if (cur < 0) {
        return;
    }
    if (promotedFlag.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    Config cfg = Config::Get();
    if (cur == 4) {
        if (cfg.*cfgField != unleashedVal) {
            cfg.*cfgField = unleashedVal;
            Config::Update(cfg);
        }
        if (setDisplayFn) {
            setDisplayFn(true);
        }
    } else if (cur == 3 && cfg.*cfgField == unleashedVal) {
        // Promote stock-safe saved Ultra (3) back to Unleashed (4) in memory.
        SetProfileEnumIndexSeh(1, uniqueId, 4);
        if (setDisplayFn) {
            setDisplayFn(true);
        }
    } else if ((cur == 0 || cur == 1 || cur == 2) && cfg.*cfgField != defaultVal) {
        // User lowered quality in stock; respect it and clear stale Unleashed override.
        cfg.*cfgField = defaultVal;
        Config::Update(cfg);
        if (setDisplayFn) {
            setDisplayFn(false);
        }
        frostbite::RequestImmediateSettingsSync();
    }
}

} // namespace

void SetProfileFloatSeh(int categoryIndex, const char* uniqueId, float value) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return;
    }
    const auto fn = reinterpret_cast<FnCategorySetFloat>(kAddrCategorySetFloat);
    fn(cat, uniqueId, value);
}

void* FindRenderProfileOptionDataSeh(const char* uniqueId) noexcept {
    return FindProfileOptionDataSeh(1, uniqueId); // 1 = GstRender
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


void SyncStagedStateFromLiveConfig() noexcept {
    const Config cfg = Config::Get();
    const double refreshHz = frostbite::GetPrimaryDisplayRefreshHz();

    AcquireSRWLockExclusive(&g_uiLock);
    g_stagedDisplay.windowMode = cfg.windowMode;
    g_stagedDisplay.vsyncOn = cfg.vsync;
    g_stagedDisplay.antiLag2 = cfg.antiLag2;
    g_stagedDisplay.nvidiaReflex = cfg.nvidiaReflex;
    g_stagedDisplay.upscalerPreset = NormalizeFidelityFxPreset(cfg.upscalerPreset);
    g_stagedDisplay.resolutionScale = ClampResolutionScaleStep(cfg.resolutionScale, cfg.antiAliasing);
    g_stagedDisplay.upscalerSharpness = std::clamp(cfg.upscalerSharpness, 0.0f, 1.0f);
    g_stagedDisplay.ambientOcclusion = cfg.ambientOcclusion;
    g_stagedDisplay.lightingQuality = cfg.lightingQuality;
    g_stagedDisplay.reflectionQuality = cfg.reflectionQuality;
    g_stagedDisplay.tonemapper = cfg.tonemapper;
    RebuildDisplayChoiceTablesLocked(cfg.maxFps, cfg.antiAliasing, refreshHz);
    g_snapshotDisplay = g_stagedDisplay;
    const int displayedScale = ResolveDisplayedResolutionScale(g_stagedDisplay);
    ReleaseSRWLockExclusive(&g_uiLock);

    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(displayedScale));
    }
}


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
    if (curAo == 3 || curAo == 4) {
        // Legacy/in-memory PROFILEOPTIONS_profile already holds extended index 3/4: adopt into INI config.
        const AmbientOcclusionMode adopted =
            (curAo == 4) ? AmbientOcclusionMode::Vbao : AmbientOcclusionMode::HbaoFull;
        if (cfg.ambientOcclusion != adopted) {
            cfg.ambientOcclusion = adopted;
            Config::Update(cfg);
        }
        display::SetVbaoEnabled(adopted == AmbientOcclusionMode::Vbao);
    } else if (curAo == 2 && cfg.ambientOcclusion != AmbientOcclusionMode::Default) {
        // Promote stock-safe saved HBAO (2) back to HBAO Full (3) or VBAO (4) in memory.
        const int32_t targetIdx = (cfg.ambientOcclusion == AmbientOcclusionMode::Vbao) ? 4 : 3;
        SetProfileEnumIndexSeh(1, "AmbientOcclusion", targetIdx);
        display::SetVbaoEnabled(cfg.ambientOcclusion == AmbientOcclusionMode::Vbao);
    } else if ((curAo == 0 || curAo == 1) && cfg.ambientOcclusion != AmbientOcclusionMode::Default) {
        // User lowered AO to Off/SSAO in stock; respect it and clear stale extended AO override.
        cfg.ambientOcclusion = AmbientOcclusionMode::Default;
        Config::Update(cfg);
        display::SetVbaoEnabled(false);
        frostbite::RequestImmediateSettingsSync();
    }
}


void SyncShadowQualityProfileFromConfig() noexcept {
    SyncUnleashedTierProfile<LightingQualityMode>(
        g_shadowPromotedToProfile, "ShadowQuality",
        &Config::lightingQuality, LightingQualityMode::Unleashed, LightingQualityMode::Default,
        &display::SetUnleashedShadowsEnabled);
}

void SyncReflectionQualityProfileFromConfig() noexcept {
    SyncUnleashedTierProfile<ReflectionQualityMode>(
        g_reflectionPromotedToProfile, "ReflectionQuality",
        &Config::reflectionQuality, ReflectionQualityMode::Unleashed, ReflectionQualityMode::Default,
        nullptr);
}


void SyncDisplayConditionalRowsVisibilitySeh() noexcept {
    bool wantUpscaler = false;
    bool wantResScale = true;
    bool wantSharpness = false;
    std::array<void*, kMaxDisplayMenuRows> orderedRowRefs{};
    std::array<void*, kMaxDisplayMenuRows> cascadeFlashTracks{};
    std::array<void*, kMaxDisplayMenuRows> cascadeAlphaTracks{};
    size_t orderedRowCount = 0;
    void* upscalerRowRef  = g_upscalerPresetRowRef.load(std::memory_order_acquire);
    void* resScaleRowRef  = g_resScaleRowRef.load(std::memory_order_acquire);
    void* sharpnessRowRef = g_sharpnessRowRef.load(std::memory_order_acquire);
    const void* expectedSubMenuData = g_displaySubMenuData.load(std::memory_order_acquire);
    void* subMenu = nullptr;
    uintptr_t beginSnap = 0;
    std::array<void*, kMaxDisplayMenuRows> allItems{};
    size_t allCount = 0;
    void* upscalerItem = nullptr;
    void* resScaleItem = nullptr;
    void* sharpnessItem = nullptr;

    AcquireSRWLockShared(&g_uiLock);
    wantUpscaler = !IsUpscalerPresetLocked(g_stagedDisplay);
    wantResScale = !IsResolutionScaleLocked(g_stagedDisplay);
    wantSharpness = !IsSharpnessLocked(g_stagedDisplay);
    orderedRowRefs = g_displayOrderedRowRefs;
    cascadeFlashTracks = g_displayCascadeFlashTracks;
    cascadeAlphaTracks = g_displayCascadeAlphaTracks;
    orderedRowCount = g_displayOrderedRowCount;
    subMenu = g_activeDisplaySubMenu;
    beginSnap = g_displayMenuItemsBeginSnapshot;
    allItems = g_displayAllMenuItems;
    allCount = g_displayAllMenuItemCount;
    upscalerItem = g_displayUpscalerMenuItem;
    resScaleItem = g_displayResScaleMenuItem;
    sharpnessItem = g_displaySharpnessMenuItem;
    ReleaseSRWLockShared(&g_uiLock);

    // Compact row Y positions in blueprint data so there is no blank 72px gap when hidden.
    size_t visIdx = 0;
    for (size_t i = 0; i < orderedRowCount; ++i) {
        void* rowRef = orderedRowRefs[i];
        if (!rowRef || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rowRef))) {
            continue;
        }
        const bool isHiddenRow =
            (!wantUpscaler && rowRef == upscalerRowRef) ||
            (!wantResScale && rowRef == resScaleRowRef) ||
            (!wantSharpness && rowRef == sharpnessRowRef);
        const size_t rowVisIdx = isHiddenRow ? visIdx : visIdx++;
        const float offsetY = 4.0f + 72.0f * static_cast<float>(rowVisIdx);
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(rowRef) + 0x138ULL, offsetY);
        ApplyDisplayRowCascadeSlotSeh(
            cascadeFlashTracks[i], cascadeAlphaTracks[i], isHiddenRow, rowVisIdx);
    }

    if (upscalerItem) {
        ApplyMenuItemVisibilitySeh(upscalerItem, wantUpscaler);
    }
    if (resScaleItem) {
        ApplyMenuItemVisibilitySeh(resScaleItem, wantResScale);
    }
    if (sharpnessItem) {
        ApplyMenuItemVisibilitySeh(sharpnessItem, wantSharpness);
    }

    if (!subMenu || !expectedSubMenuData ||
        (!upscalerItem && !resScaleItem && !sharpnessItem) ||
        allCount == 0 || allCount > kMaxDisplayMenuRows) {
        return;
    }

    const auto sAddr = reinterpret_cast<uintptr_t>(subMenu);
    uintptr_t vft = 0;
    uintptr_t dataPtr = 0;
    uintptr_t curBegin = 0;
    uintptr_t curEnd = 0;
    uintptr_t curCap = 0;
    if (!SafeReadPtr(sAddr, vft) || vft != kVtableSubMenuStaticWidget ||
        !SafeReadPtr(sAddr + 0x28ULL, dataPtr) ||
        reinterpret_cast<const void*>(dataPtr) != expectedSubMenuData ||
        !SafeReadPtr(sAddr + 0x320ULL, curBegin) || curBegin != beginSnap ||
        !SafeReadPtr(sAddr + 0x328ULL, curEnd) ||
        !SafeReadPtr(sAddr + 0x330ULL, curCap) ||
        curEnd < curBegin || curCap < curBegin ||
        ((curCap - curBegin) / sizeof(void*)) < allCount) {
        return;
    }

    const size_t curCount = (curEnd - curBegin) / sizeof(void*);
    uint32_t curSel = 0;
    int32_t curFirstVis = 0;
    int32_t visBtnCount = 9;
    (void)SafeReadU32(sAddr + 0x1E0ULL, curSel);
    uint32_t rawFirstVis = 0;
    if (SafeReadU32(sAddr + 0x348ULL, rawFirstVis)) {
        curFirstVis = static_cast<int32_t>(rawFirstVis);
    }
    int32_t rawVisCount = 0;
    if (SafeReadI32(dataPtr + 0xE0ULL, rawVisCount) && rawVisCount > 0 && rawVisCount <= 32) {
        visBtnCount = rawVisCount;
    }

    uintptr_t curSelectedItemAddr = 0;
    if (curSel < curCount) {
        (void)SafeReadPtr(curBegin + static_cast<size_t>(curSel) * sizeof(void*), curSelectedItemAddr);
    }
    void* curSelectedItem = reinterpret_cast<void*>(curSelectedItemAddr);

    auto isItemHidden = [&](void* item) noexcept -> bool {
        return (!wantUpscaler && item == upscalerItem) ||
               (!wantResScale && item == resScaleItem) ||
               (!wantSharpness && item == sharpnessItem);
    };

    std::array<void*, kMaxDisplayMenuRows> newItems{};
    size_t newCount = 0;
    for (size_t i = 0; i < allCount; ++i) {
        if (isItemHidden(allItems[i])) {
            continue;
        }
        newItems[newCount++] = allItems[i];
    }
    if (newCount == 0) {
        return;
    }

    for (size_t i = 0; i < newCount; ++i) {
        WriteFieldSafe<void*>(curBegin + i * sizeof(void*), newItems[i]);
    }
    WriteFieldSafe<uintptr_t>(sAddr + 0x328ULL, curBegin + newCount * sizeof(void*));

    uint32_t newSel = 0;
    bool foundCurSel = false;
    if (curSelectedItem) {
        for (size_t i = 0; i < newCount; ++i) {
            if (newItems[i] == curSelectedItem) {
                newSel = static_cast<uint32_t>(i);
                foundCurSel = true;
                break;
            }
        }
    }
    if (!foundCurSel) {
        if (curSelectedItem && isItemHidden(curSelectedItem)) {
            InvokeMenuItemSetSelectedSeh(curSelectedItem, 0);
        }
        size_t origSelIdx = 0;
        for (size_t i = 0; i < allCount; ++i) {
            if (allItems[i] == curSelectedItem) {
                origSelIdx = i;
                break;
            }
        }
        bool foundFallback = false;
        for (size_t k = origSelIdx; k-- > 0;) {
            for (size_t j = 0; j < newCount; ++j) {
                if (newItems[j] == allItems[k]) {
                    newSel = static_cast<uint32_t>(j);
                    foundFallback = true;
                    break;
                }
            }
            if (foundFallback) {
                break;
            }
        }
    }

    WriteFieldSafe<uint32_t>(sAddr + 0x1E0ULL, newSel);
    WriteFieldSafe<uint32_t>(sAddr + 0x1E4ULL, newSel);

    const int32_t maxFirstVis = std::max<int32_t>(0, static_cast<int32_t>(newCount) - visBtnCount);
    int32_t targetFirstVis = std::clamp(curFirstVis, 0, maxFirstVis);
    const int32_t newSelI = static_cast<int32_t>(newSel);
    if (newSelI < targetFirstVis) {
        targetFirstVis = newSelI;
    } else if (newSelI > targetFirstVis + visBtnCount - 1) {
        targetFirstVis = std::clamp(newSelI - visBtnCount + 1, 0, maxFirstVis);
    }

    InvokeSubMenuUpdateScrollSeh(subMenu, static_cast<uint64_t>(static_cast<uint32_t>(targetFirstVis)));
    if (!foundCurSel || newSel != curSel) {
        InvokeSubMenuSelectItemSeh(subMenu, static_cast<uint64_t>(newSel));
    }
}

} // namespace ru::ui::detail

namespace ru::ui {

void InstallSettingsMenuMod() {
    using namespace detail;
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    SyncStagedStateFromLiveConfig();
    (void)EnsureHeadphonesDacSlotPatchedSeh();
    ApplyAudioSettingsLive();

    size_t hooked = 0;
    hooked += InstallVerifiedInline(
        kAddrGetStringById, &Hooked_GetStringById, g_getStringByIdHook,
        "UILocalization_GetStringById", kPrologGetStringById) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrLocMgrGetStringVt17, &Hooked_LocMgrGetStringVt17, g_locMgrVt17Hook,
        "LocalizationManager::vt[17]", kPrologLocMgrVt17) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionsSaveSettings, &Hooked_ProfileOptionsSaveSettings, g_saveSettingsHook,
        "ProfileOptionsManager::saveSettings", kPrologSaveSettings) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorListGetValue, &Hooked_SelectorListGetValue, g_selectorGetValueHook,
        "SelectorListIface::getValue", kPrologSelectorGetValue) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorListCanPrev, &Hooked_SelectorListCanPrev, g_selectorCanPrevHook,
        "SelectorListIface::canPrev", kPrologSelectorCanPrev) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorListCanNext, &Hooked_SelectorListCanNext, g_selectorCanNextHook,
        "SelectorListIface::canNext", kPrologSelectorCanNext) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorListSelPrev, &Hooked_SelectorListSelPrev, g_selectorSelPrevHook,
        "SelectorListIface::selPrev", kPrologSelectorSelPrev) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorListSelNext, &Hooked_SelectorListSelNext, g_selectorSelNextHook,
        "SelectorListIface::selNext", kPrologSelectorSelNext) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorIfaceOnPropChanged, &Hooked_SelectorIfaceOnPropChanged, g_selectorIfaceOnPropChangedHook,
        "SelectorIface::onPropertyChanged", kPrologSelectorIfaceOnPropChanged) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSelectorWidgetOnInit, &Hooked_SelectorWidgetOnInit, g_selectorWidgetOnInitHook,
        "SelectorWidget::onInit", kPrologSelectorWidgetOnInit) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSubMenuStaticOnEnter, &Hooked_SubMenuStaticOnEnter, g_subMenuStaticOnEnterHook,
        "SubMenuStatic::onEnterSubMenu", kPrologSubMenuStaticOnEnter,
        kAddrSubMenuStaticOnEnterEnd, true) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSliderWidgetOnInput, &Hooked_SliderWidgetOnInput, g_sliderWidgetOnInputHook,
        "SliderWidget::onInput", kPrologSliderWidgetOnInput) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrSliderWidgetOnInit, &Hooked_SliderWidgetOnInit, g_sliderWidgetOnInitHook,
        "SliderWidget::onInit", kPrologSliderWidgetOnInit) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionBoolOnEvent, &Hooked_ProfileOptionBoolOnEvent, g_profileOptionBoolOnEventHook,
        "ProfileOptionBool::onEvent", kPrologProfileOptionBoolOnEvent) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionBoolSyncOut, &Hooked_ProfileOptionBoolSyncOutput, g_profileOptionBoolSyncOutHook,
        "ProfileOptionBool::syncOutput", kPrologProfileOptionBoolSyncOut) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionResCtor, &Hooked_ProfileOptionResCtor, g_profileOptionResCtorHook,
        "ProfileOptionRes::ctor", kPrologProfileOptionResCtor) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionResOnEvent, &Hooked_ProfileOptionResOnEvent, g_profileOptionResOnEventHook,
        "ProfileOptionRes::onEvent", kPrologProfileOptionResOnEvent) ? 1 : 0;
    hooked += InstallVerifiedInline(
        kAddrProfileOptionEnumSyncOut, &Hooked_ProfileOptionEnumSyncOutput, g_profileOptionEnumSyncOutHook,
        "ProfileOptionEnum::syncOutput", kPrologProfileOptionEnumSyncOut) ? 1 : 0;
    hooked += InstallAudioSettingsHooks();
    hooked += InstallControlsSettingsHooks();

    frostbite::RegisterPreInstantiateCallback(&OnPreInstantiateBlueprint);
    frostbite::InstallBlueprintPatcher();

    log::Info("SettingsMenuMod: active (%zu/26 inline UI/Audio hooks + pre-EntityBus blueprint patcher).", hooked);
}

} // namespace ru::ui
