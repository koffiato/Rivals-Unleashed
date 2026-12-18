// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "display/AntiLag2.h"
#include "display/NvidiaReflex.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ru::ui::detail {
namespace {

INIT_ONCE g_blueprintCsOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION g_blueprintCs{};

BOOL CALLBACK InitBlueprintCsCallback(PINIT_ONCE, PVOID, PVOID*) noexcept {
    InitializeCriticalSectionAndSpinCount(&g_blueprintCs, 4000u);
    return TRUE;
}

class ScopedBlueprintCs {
public:
    ScopedBlueprintCs() noexcept {
        (void)InitOnceExecuteOnce(&g_blueprintCsOnce, &InitBlueprintCsCallback, nullptr, nullptr);
        EnterCriticalSection(&g_blueprintCs);
    }
    ~ScopedBlueprintCs() noexcept {
        LeaveCriticalSection(&g_blueprintCs);
    }
    ScopedBlueprintCs(const ScopedBlueprintCs&) = delete;
    ScopedBlueprintCs& operator=(const ScopedBlueprintCs&) = delete;
};

ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_patchedBlueprints{};
static_assert(std::is_trivially_destructible_v<decltype(g_patchedBlueprints)>);
std::atomic<void*> g_cachedGettingStartedBp{nullptr};
alignas(16) uint8_t g_templateListIfaceBytes[0x38]{};
std::atomic<bool> g_hasTemplateListIfaceSnapshot{false};
alignas(16) uint8_t g_templateSliderIfaceBytes[0x38]{};
std::atomic<bool> g_hasTemplateSliderIfaceSnapshot{false};
alignas(16) uint8_t g_templateSliderWidgetRefBytes[0x170]{};
std::atomic<bool> g_hasTemplateSliderWidgetRefSnapshot{false};
std::atomic<void*> g_latestStickDeadzoneSliderBp{nullptr};

bool IsValidDataContainerSeh(const void* ptr) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    if (!IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(addr);
        return mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* CloneDataContainerSeh(const void* src, size_t byteSize) noexcept {
    if (!src || byteSize < 0x10u || !IsValidDataContainerSeh(src)) {
        return nullptr;
    }
    void* dst = AllocPermanentAligned(byteSize, 16);
    if (!dst) {
        return nullptr;
    }
    __try {
        std::memcpy(dst, src, byteSize);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    PinDataContainerRefCount(dst);
    return dst;
}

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
            *reinterpret_cast<uintptr_t*>(data) = kVtableSelectorListIfaceData;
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
            *reinterpret_cast<uintptr_t*>(obj) = kVtableProfileOptionEnumData;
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


} // namespace

void PatchAmbientOcclusionTiers(void* aoOptionEnumAsset) noexcept {
    if (!aoOptionEnumAsset) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(aoOptionEnumAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    if (count >= 5) {
        SyncAmbientOcclusionProfileFromConfig();
        return;
    }
    if ((count != 3 && count != 4) || !oldItems) {
        return;
    }
    ProfileOptionDataEnumItem items[5]{};
    items[0] = oldItems[0]; // Off
    items[1] = oldItems[1]; // SSAO
    items[2] = oldItems[2]; // HBAO (Default = true)
    items[3].displayName = "ID_RU_HBAO_FULL";
    items[3].isDefault = false;
    items[4].displayName = "ID_RU_VBAO";
    items[4].isDefault = false;
    if (auto* newArr = AllocFbArray(items, 5)) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
        SyncAmbientOcclusionProfileFromConfig();
    }
}

void PatchShadowQualityTiers(void* shadowOptionEnumAsset) noexcept {
    if (!shadowOptionEnumAsset) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(shadowOptionEnumAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    if (count >= 5) {
        SyncShadowQualityProfileFromConfig();
        return;
    }
    if (count != 4 || !oldItems) {
        return;
    }
    ProfileOptionDataEnumItem items[5]{};
    items[0] = oldItems[0]; // Low
    items[1] = oldItems[1]; // Medium
    items[2] = oldItems[2]; // High
    items[3] = oldItems[3]; // Ultra
    items[4].displayName = "ID_RU_UNLEASHED";
    items[4].isDefault = false;
    if (auto* newArr = AllocFbArray(items, 5)) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
        SyncShadowQualityProfileFromConfig();
    }
}

void PatchReflectionQualityTiers(void* reflOptionEnumAsset) noexcept {
    if (!reflOptionEnumAsset) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(reflOptionEnumAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    if (count >= 5) {
        SyncReflectionQualityProfileFromConfig();
        return;
    }
    if (count != 4 || !oldItems) {
        return;
    }
    ProfileOptionDataEnumItem items[5]{};
    items[0] = oldItems[0]; // Low
    items[1] = oldItems[1]; // Medium
    items[2] = oldItems[2]; // High
    items[3] = oldItems[3]; // Ultra
    items[4].displayName = "ID_RU_UNLEASHED";
    items[4].isDefault = false;
    if (auto* newArr = AllocFbArray(items, 5)) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
        SyncReflectionQualityProfileFromConfig();
    }
}

namespace {


// Clones UI/Menu/UIMenuSliderButton with a custom MathOp (0=Add, 2=Multiply) and float constant
// feeding LocalizationUnits_Percent (11, Precision=0) so unfocused Obj[9] displays custom percent ranges
// (e.g. "50%".."150%" for Resolution Scale, "0%".."50%" for Stick Deadzone).
void* BuildCustomPercentSliderBlueprint(
    const void* origSliderBp,
    const char* clonedBpName,
    int32_t mathOp,
    float floatOperand) noexcept {
    const auto bpAddr = reinterpret_cast<uintptr_t>(origSliderBp);
    uintptr_t origSliderObj = 0;
    if (!IsPlausibleUserPtr(bpAddr) || !SafeReadPtr(bpAddr + 0x40, origSliderObj) || !IsPlausibleUserPtr(origSliderObj)) {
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

    *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x10) = clonedBpName;
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x40) = clonedSliderObj;

    int32_t* opsArr = AllocFbArray(&mathOp, 1);
    if (!opsArr) {
        return nullptr;
    }
    *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(clonedFloat) + 0x1C) = floatOperand;
    *reinterpret_cast<int32_t**>(reinterpret_cast<uintptr_t>(clonedMathOp) + 0x20) = opsArr;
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
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    if (!compsArr) {
        return nullptr;
    }
    *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(clonedSliderObj) + 0x30) = compsArr;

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
    fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
    if (!propsArr) {
        return nullptr;
    }
    *reinterpret_cast<fb::PropertyConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x18) = propsArr;

    if (eventCount > 0 && origEvents) {
        std::vector<EventConnection> newEvents(origEvents, origEvents + eventCount);
        for (auto& ec : newEvents) {
            ec.source = remapObj(ec.source);
            ec.target = remapObj(ec.target);
        }
        EventConnection* eventsArr = AllocFbArray(newEvents.data(), newEvents.size());
        if (!eventsArr) {
            return nullptr;
        }
        *reinterpret_cast<EventConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x38) = eventsArr;
    }

    return clonedBp;
}

// Clones UI/Menu/UIMenuSliderButton so unfocused Obj[9] displays "50%".."150%" (BarValue + 0.5 -> Percent)
// while both unfocused Obj[8] and focused Obj[10] natively display localized "Resolution Scale".
void* BuildResolutionScaleSliderBlueprint(const void* origSliderBp) noexcept {
    // (+0.0005f = +0.05% bias prevents cvttsd2si truncation at 0.55f + 0.5f = 104.999992% -> "105%")
    return BuildCustomPercentSliderBlueprint(
        origSliderBp,
        "UI/Menu/UIMenuResolutionScaleSliderButton",
        0 /* MathOp_Add */,
        0.5005f);
}

// Clones UI/Menu/UIMenuSliderButton so Obj[9] displays "0%".."30%" (BarValue * 0.3005 -> Percent).
// Verified across all integers 0..30 in IEEE-754 float32 for both truncation and nearest rounding.
void* BuildStickDeadzoneSliderBlueprint(const void* origSliderBp) noexcept {
    return BuildCustomPercentSliderBlueprint(
        origSliderBp,
        "UI/Menu/UIMenuStickDeadzoneSliderButton",
        2 /* MathOp_Multiply */,
        0.3005f);
}

// ============================================================================
// 1. Patch Main Settings Hub (UI/Menu/Settings/SubMenuSettingsWidget)
// ============================================================================

void PatchSubMenuSettingsWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleUserPtr(subMenuObj)) {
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
        static std::atomic<bool> loggedOnce{false};
        if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
            log::Info("SettingsMenuMod: reordered SubMenuSettingsWidget (PC SETTINGS next to GAME).");
        } else {
            log::Debug("SettingsMenuMod: reordered SubMenuSettingsWidget (PC SETTINGS next to GAME).");
        }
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
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(rowRef) + 0x18, childBp) && IsPlausibleUserPtr(childBp) &&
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

    auto* const clonedVec    = static_cast<const fb::DataContainer*>(CloneDataContainerSeh(vecBuilder, 0x30));
    auto* const clonedMath   = static_cast<fb::DataContainer*>(CloneDataContainerSeh(mathOp, 0x28));
    auto* const clonedCast   = static_cast<const fb::DataContainer*>(CloneDataContainerSeh(propCast, 0x38));
    auto* const clonedLogic  = logicRef    ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(logicRef, 0x90))     : nullptr;
    auto* const clonedFloatA = floatA      ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(floatA, 0x28))       : nullptr;
    auto* const clonedFloatB = floatB      ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(floatB, 0x28))       : nullptr;
    auto* const clonedNotTop = notTop      ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(notTop, 0x20))       : nullptr;
    auto* const clonedNotBot = notBot      ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(notBot, 0x20))       : nullptr;
    auto* const clonedTopArr = topArrow    ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(topArrow, 0x110))    : nullptr;
    auto* const clonedBotArr = bottomArrow ? static_cast<const fb::DataContainer*>(CloneDataContainerSeh(bottomArrow, 0x110)) : nullptr;
    if (!clonedVec || !clonedMath || !clonedCast) {
        return;
    }

    // Deep-copy MathOpEntityData::Operators (+0x20) into permanent memory so clonedMath never
    // aliases DisplayWidget's EBX array across compartment unloads.
    {
        const int32_t* ops = nullptr;
        const size_t opCount = ReadFbArraySpan<int32_t>(reinterpret_cast<uintptr_t>(mathOp) + 0x20, ops);
        if (opCount > 0 && ops) {
            int32_t* opsArr = AllocFbArray(ops, opCount);
            if (!opsArr) {
                return;
            }
            WriteFieldSafe<int32_t*>(reinterpret_cast<uintptr_t>(clonedMath) + 0x20, opsArr);
        } else {
            WriteFieldSafe<void*>(reinterpret_cast<uintptr_t>(clonedMath) + 0x20, GetEmptyFbArray());
        }
    }

    auto remapCapturedPtr = [&](fb::DataContainer* p) noexcept -> fb::DataContainer* {
        if (!p) {
            return nullptr;
        }
        if (p == vecBuilder)  return const_cast<fb::DataContainer*>(clonedVec);
        if (p == mathOp)      return clonedMath;
        if (p == propCast)    return const_cast<fb::DataContainer*>(clonedCast);
        if (p == logicRef)    return const_cast<fb::DataContainer*>(clonedLogic);
        if (p == floatA)      return const_cast<fb::DataContainer*>(clonedFloatA);
        if (p == floatB)      return const_cast<fb::DataContainer*>(clonedFloatB);
        if (p == notTop)      return const_cast<fb::DataContainer*>(clonedNotTop);
        if (p == notBot)      return const_cast<fb::DataContainer*>(clonedNotBot);
        if (p == topArrow)    return const_cast<fb::DataContainer*>(clonedTopArr);
        if (p == bottomArrow) return const_cast<fb::DataContainer*>(clonedBotArr);
        return p;
    };

    AcquireSRWLockExclusive(&g_scrollTemplateLock);
    DisplayScrollTemplate& tmpl = *g_displayScrollTemplate.get();
    tmpl.subMenuObj  = subDc;
    tmpl.seqEntity   = seqEntityData;
    tmpl.vecBuilder  = clonedVec;
    tmpl.mathOp      = clonedMath;
    tmpl.propCast    = clonedCast;
    tmpl.logicRef    = clonedLogic;
    tmpl.floatA      = clonedFloatA;
    tmpl.floatB      = clonedFloatB;
    tmpl.notTop      = clonedNotTop;
    tmpl.notBot      = clonedNotBot;
    tmpl.topArrow    = clonedTopArr;
    tmpl.bottomArrow = clonedBotArr;

    tmpl.textureMappings.clear();
    void* const* texMaps = nullptr;
    const size_t texMapCount = ReadFbArraySpan<void*>(subMenuObj + 0x28, texMaps);
    if (texMapCount > 0 && texMaps) {
        for (size_t i = 0; i < texMapCount; ++i) {
            if (IsValidDataContainerSeh(texMaps[i])) {
                tmpl.textureMappings.push_back(texMaps[i]);
            }
        }
    }

    tmpl.scrollProps.clear();
    for (size_t i = 0; i < propCount; ++i) {
        const auto& pc = origProps[i];
        if (pc.source == vecBuilder && pc.sourceFieldId == kProp_Vec3 && pc.targetFieldId == kProp_PositionOffset) {
            continue; // Synthesized dynamically for each target row
        }
        if ((isScrollNode(pc.source) || isScrollNode(pc.target)) &&
            isKnownEndpoint(pc.source) && isKnownEndpoint(pc.target)) {
            fb::PropertyConnection remapped = pc;
            remapped.source = remapCapturedPtr(pc.source);
            remapped.target = remapCapturedPtr(pc.target);
            if (remapped.source && remapped.target) {
                tmpl.scrollProps.push_back(remapped);
            }
        }
    }

    tmpl.scrollEvents.clear();
    for (size_t i = 0; i < eventCount; ++i) {
        const auto& ec = origEvents[i];
        if ((isScrollNode(ec.source) || isScrollNode(ec.target)) &&
            isKnownEndpoint(ec.source) && isKnownEndpoint(ec.target)) {
            EventConnection remapped = ec;
            remapped.source = remapCapturedPtr(ec.source);
            remapped.target = remapCapturedPtr(ec.target);
            if (remapped.source && remapped.target) {
                tmpl.scrollEvents.push_back(remapped);
            }
        }
    }

    tmpl.scrollLinks.clear();
    for (size_t i = 0; i < linkCount; ++i) {
        const auto& lc = origLinks[i];
        if ((isScrollNode(lc.source) || isScrollNode(lc.target)) &&
            isKnownEndpoint(lc.source) && isKnownEndpoint(lc.target)) {
            fb::LinkConnection remapped = lc;
            remapped.source = remapCapturedPtr(lc.source);
            remapped.target = remapCapturedPtr(lc.target);
            if (remapped.source && remapped.target) {
                tmpl.scrollLinks.push_back(remapped);
            }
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

    void* const gpVec    = CloneDataContainerSeh(tmpl.vecBuilder, 0x30);
    void* const gpMath   = CloneDataContainerSeh(tmpl.mathOp, 0x28);
    void* const gpCast   = CloneDataContainerSeh(tmpl.propCast, 0x38);
    void* const gpLogic  = IsValidDataContainerSeh(tmpl.logicRef) ? CloneDataContainerSeh(tmpl.logicRef, 0x90) : nullptr;
    void* const gpFloatA = tmpl.floatA      ? CloneDataContainerSeh(tmpl.floatA, 0x28)      : nullptr;
    void* const gpFloatB = tmpl.floatB      ? CloneDataContainerSeh(tmpl.floatB, 0x28)      : nullptr;
    void* const gpNotTop = tmpl.notTop      ? CloneDataContainerSeh(tmpl.notTop, 0x20)      : nullptr;
    void* const gpNotBot = tmpl.notBot      ? CloneDataContainerSeh(tmpl.notBot, 0x20)      : nullptr;
    void* const gpTopArr = tmpl.topArrow    ? CloneDataContainerSeh(tmpl.topArrow, 0x110)   : nullptr;
    void* const gpBotArr = tmpl.bottomArrow ? CloneDataContainerSeh(tmpl.bottomArrow, 0x110): nullptr;

    if (!gpVec || !gpMath || !gpCast) {
        ReleaseSRWLockShared(&g_scrollTemplateLock);
        return;
    }

    // Deep-copy MathOpEntityData::Operators (+0x20) so it never points into DisplayWidget's EBX array.
    if (tmpl.mathOp) {
        const int32_t* ops = nullptr;
        const size_t opCount = ReadFbArraySpan<int32_t>(reinterpret_cast<uintptr_t>(tmpl.mathOp) + 0x20, ops);
        if (opCount > 0 && ops) {
            int32_t* opsArr = AllocFbArray(ops, opCount);
            if (!opsArr) {
                ReleaseSRWLockShared(&g_scrollTemplateLock);
                return;
            }
            WriteFieldSafe<int32_t*>(reinterpret_cast<uintptr_t>(gpMath) + 0x20, opsArr);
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
            if (IsValidDataContainerSeh(tm) &&
                std::find(mergedTex.begin(), mergedTex.end(), tm) == mergedTex.end()) {
                mergedTex.push_back(tm);
            }
        }
        if (!mergedTex.empty()) {
            if (void** texArr = AllocFbArray(mergedTex.data(), mergedTex.size())) {
                WriteFieldSafe<void**>(subMenuObj + 0x28, texArr);
            }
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
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleUserPtr(subMenuObj)) {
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
                IsPlausibleUserPtr(optPtr) && SafeReadI32(optPtr + 0x20, cat) && cat == 4) {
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

    void* stickDzRef   = nullptr;
    void* stickDzIface = nullptr;
    void* stickDzBp    = g_latestStickDeadzoneSliderBp.load(std::memory_order_acquire);
    if (stickDzBp != nullptr &&
        g_hasTemplateSliderIfaceSnapshot.load(std::memory_order_acquire) &&
        g_hasTemplateSliderWidgetRefSnapshot.load(std::memory_order_acquire)) {
        stickDzRef   = CloneWidgetRef(g_templateSliderWidgetRefBytes, "ru_stick_deadzone", stickDzBp);
        stickDzIface = CloneDataContainer(g_templateSliderIfaceBytes, 0x38);
        if (stickDzRef && stickDzIface) {
            // Match Gameplay row horizontal alignment cleanly.
            float templateOffsetX = 0.0f;
            if (mem::IsMemoryReadable(reinterpret_cast<uintptr_t>(templateSelectorRef) + 0x134, sizeof(float))) {
                std::memcpy(&templateOffsetX, reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(templateSelectorRef) + 0x134), sizeof(float));
                WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(stickDzRef) + 0x134, templateOffsetX);
            }
            const auto sdiAddr = reinterpret_cast<uintptr_t>(stickDzIface);
            *reinterpret_cast<const char**>(sdiAddr + 0x18) = "ID_RU_STICK_DEADZONE";
            *reinterpret_cast<const char**>(sdiAddr + 0x20) = "ID_RU_STICK_DEADZONE_HELP";
            *reinterpret_cast<float*>(sdiAddr + 0x28) = 0.0f; // Min (must be 0.0..1.0)
            *reinterpret_cast<float*>(sdiAddr + 0x2C) = 1.0f; // Max
            *reinterpret_cast<float*>(sdiAddr + 0x30) = StickDeadzoneToSliderNorm(Config::Get().stickDeadzone);
        } else {
            stickDzRef   = nullptr;
            stickDzIface = nullptr;
        }
    }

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

    void* discordRpRef = CloneWidgetRef(templateSelectorRef, "ru_discord_rich_presence");
    void* discordRpIface = CreateSelectorListInterfaceData(
        tmplListIface,
        fallbackIfaceFlags,
        "ID_RU_DISCORD_RP",
        "ID_RU_DISCORD_RP_HELP");

    if (!impulseRef || !impulseIface || !skipIntroRef || !skipIntroIface || !spPauseRef || !spPauseIface ||
        !discordRpRef || !discordRpIface) {
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::ImpulseTriggers)]     = impulseIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::SkipIntro)]           = skipIntroIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::SinglePlayerPause)]   = spPauseIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::DiscordRichPresence)] = discordRpIface;
    ReleaseSRWLockExclusive(&g_uiLock);
    if (stickDzIface) {
        g_stickDeadzoneIfaceData.store(stickDzIface, std::memory_order_release);
    }

    // Insert custom rows immediately before reset_to_default
    auto insertPos = menuItemLinks.end();
    for (auto it = menuItemLinks.begin(); it != menuItemLinks.end(); ++it) {
        if (it->target == resetRowRef) {
            insertPos = it;
            break;
        }
    }
    std::vector<fb::LinkConnection> customMenuLinks;
    customMenuLinks.reserve(5);
    customMenuLinks.push_back({reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(impulseRef),   kLink_MenuItems, 0});
    if (stickDzRef && stickDzIface) {
        customMenuLinks.push_back({reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(stickDzRef), kLink_MenuItems, 0});
    }
    customMenuLinks.push_back({reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(skipIntroRef), kLink_MenuItems, 0});
    customMenuLinks.push_back({reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(spPauseRef),   kLink_MenuItems, 0});
    customMenuLinks.push_back({reinterpret_cast<fb::DataContainer*>(subMenuObj), static_cast<fb::DataContainer*>(discordRpRef), kLink_MenuItems, 0});
    menuItemLinks.insert(insertPos, customMenuLinks.begin(), customMenuLinks.end());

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
    if (stickDzRef && stickDzIface) {
        otherLinks.push_back(fb::LinkConnection{
            static_cast<fb::DataContainer*>(stickDzRef),
            static_cast<fb::DataContainer*>(stickDzIface),
            kLink_Interface,
            0,
        });
    }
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
        static_cast<fb::DataContainer*>(discordRpRef),
        static_cast<fb::DataContainer*>(discordRpIface),
        kLink_Interface,
        0,
    });

    std::vector<fb::LinkConnection> newLinks;
    newLinks.reserve(menuItemLinks.size() + otherLinks.size());
    newLinks.insert(newLinks.end(), menuItemLinks.begin(), menuItemLinks.end());
    newLinks.insert(newLinks.end(), otherLinks.begin(), otherLinks.end());

    std::vector<void*> newElems(layerElems, layerElems + elemCount);
    newElems.push_back(impulseRef);
    if (stickDzRef && stickDzIface) {
        newElems.push_back(stickDzRef);
    }
    newElems.push_back(skipIntroRef);
    newElems.push_back(spPauseRef);
    newElems.push_back(discordRpRef);

    std::vector<void*> newComps(comps, comps + compCount);
    newComps.push_back(impulseIface);
    if (stickDzRef && stickDzIface) {
        newComps.push_back(stickDzIface);
    }
    newComps.push_back(skipIntroIface);
    newComps.push_back(spPauseIface);
    newComps.push_back(discordRpIface);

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

    void** elemsArr = AllocFbArray(newElems.data(), newElems.size());
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    fb::LinkConnection* linksArr = AllocFbArray(newLinks.data(), newLinks.size());
    fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
    EventConnection* eventsArr = !newEvents.empty() ? AllocFbArray(newEvents.data(), newEvents.size()) : nullptr;
    if (!elemsArr || !compsArr || !linksArr || !propsArr || (!newEvents.empty() && !eventsArr)) {
        return;
    }

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, elemsArr);
    WriteFieldSafe<void**>(subMenuObj + 0x30, compsArr);
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, linksArr);
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, propsArr);
    if (eventsArr) {
        WriteFieldSafe<EventConnection*>(bpAddr + 0x38, eventsArr);
    }

    static std::atomic<bool> loggedOnce{false};
    if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info("SettingsMenuMod: added RU Gameplay rows to GAME settings (%zu rows).", menuItemLinks.size());
    } else {
        log::Debug("SettingsMenuMod: added RU Gameplay rows to GAME settings (%zu rows).", menuItemLinks.size());
    }
}

// ============================================================================
// 3. Patch PC SETTINGS (UI/Menu/Settings/SubMenuSettingsDisplayWidget)
// ============================================================================

void PatchSubMenuSettingsDisplayWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleUserPtr(subMenuObj)) {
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
    if (mem::IsMemoryReadable(reinterpret_cast<uintptr_t>(templateSliderIface), sizeof(g_templateSliderIfaceBytes))) {
        std::memcpy(g_templateSliderIfaceBytes, templateSliderIface, sizeof(g_templateSliderIfaceBytes));
        g_hasTemplateSliderIfaceSnapshot.store(true, std::memory_order_release);
    }
    if (mem::IsMemoryReadable(reinterpret_cast<uintptr_t>(rowGamma), sizeof(g_templateSliderWidgetRefBytes))) {
        std::memcpy(g_templateSliderWidgetRefBytes, rowGamma, sizeof(g_templateSliderWidgetRefBytes));
        g_hasTemplateSliderWidgetRefSnapshot.store(true, std::memory_order_release);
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
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(pc.source) + 0x18, enumOptPtr) && IsPlausibleUserPtr(enumOptPtr)) {
                RegisterEnumSelectorBinding(pc.target, reinterpret_cast<const void*>(enumOptPtr));
            }
        } else if (fullScreenOldIface && pc.target == fullScreenOldIface && pc.sourceFieldId == kProp_Value) {
            fullScreenOldBoolEnt = pc.source;
        } else if (motionBlurIface && pc.target == motionBlurIface && pc.sourceFieldId == kProp_Value && pc.source != nullptr) {
            g_displayAnchorBoolData.store(pc.source, std::memory_order_release);
            uintptr_t mbOptPtr = 0;
            if (SafeReadPtr(reinterpret_cast<uintptr_t>(pc.source) + 0x18, mbOptPtr) && IsPlausibleUserPtr(mbOptPtr)) {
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

    // Resolve & patch hidden Frostbite ProfileOptionDataEnum assets + extended AO, Lighting & Reflection tiers
    void* texQualityOpt   = FindRenderProfileOptionDataSeh("TextureQuality");
    void* meshQualityOpt  = FindRenderProfileOptionDataSeh("MeshQuality");
    void* terrainQualOpt  = FindRenderProfileOptionDataSeh("TerrainQuality");
    void* undergrowthOpt  = FindRenderProfileOptionDataSeh("UndergrowthQuality");
    void* ambientOccOpt   = FindRenderProfileOptionDataSeh("AmbientOcclusion");
    void* shadowQualOpt   = FindRenderProfileOptionDataSeh("ShadowQuality");
    void* reflQualOpt     = FindRenderProfileOptionDataSeh("ReflectionQuality");

    PatchRenderEnumItemsDefaultUltra(meshQualityOpt);
    PatchRenderEnumItemsDefaultUltra(undergrowthOpt);
    PatchAmbientOcclusionTiers(ambientOccOpt);
    PatchShadowQualityTiers(shadowQualOpt);
    PatchReflectionQualityTiers(reflQualOpt);

    // Build custom row widgets & interface DataContainers
    void* windowModeIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_WINDOW_MODE", "ID_RU_WINDOW_MODE_HELP");

    void* vsyncRef   = CloneWidgetRef(rowShadowLevel, "ru_vsync");
    void* vsyncIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_VSYNC", "ID_RU_VSYNC_HELP");

    void* fpsRef   = CloneWidgetRef(rowShadowLevel, "ru_limit_fps");
    void* fpsIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_LIMIT_FPS", "ID_RU_LIMIT_FPS_HELP");

    auto createOptionalDriverRow = [&](bool available,
                                       const char* instName,
                                       const char* labelSid,
                                       const char* helpSid,
                                       void*& outRef,
                                       void*& outIface) {
        outRef   = nullptr;
        outIface = nullptr;
        if (!available) {
            return;
        }
        outRef   = CloneWidgetRef(rowShadowLevel, instName);
        outIface = CreateSelectorListInterfaceData(templateListIface, 0x0A000000U, labelSid, helpSid);
        if (!outRef || !outIface) {
            outRef   = nullptr;
            outIface = nullptr;
        }
    };

    void* antiLag2Ref     = nullptr;
    void* antiLag2Iface   = nullptr;
    void* nvidiaReflexRef = nullptr;
    void* nvidiaReflexIface = nullptr;
    createOptionalDriverRow(
        ru::display::IsAntiLag2Available(),
        "ru_antilag2",
        "ID_RU_ANTILAG2",
        "ID_RU_ANTILAG2_HELP",
        antiLag2Ref,
        antiLag2Iface);
    createOptionalDriverRow(
        ru::display::IsNvidiaReflexAvailable(),
        "ru_nvidia_reflex",
        "ID_RU_NVIDIA_REFLEX",
        "ID_RU_NVIDIA_REFLEX_HELP",
        nvidiaReflexRef,
        nvidiaReflexIface);

    uintptr_t origSliderBp = 0;
    (void)SafeReadPtr(reinterpret_cast<uintptr_t>(rowGamma) + 0x18, origSliderBp);
    if (void* stickDzBp = BuildStickDeadzoneSliderBlueprint(reinterpret_cast<const void*>(origSliderBp))) {
        g_latestStickDeadzoneSliderBp.store(stickDzBp, std::memory_order_release);
    }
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

    void* tonemapRef   = CloneWidgetRef(rowShadowLevel, "ru_tonemapper");
    void* tonemapIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_TONEMAPPER", "ID_RU_TONEMAPPER_HELP");

    if (!windowModeIface || !vsyncRef || !vsyncIface || !fpsRef || !fpsIface ||
        !resScaleRef || !resScaleIface || !presetRef || !presetIface || !aaRef || !aaIface ||
        !tonemapRef || !tonemapIface) {
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::WindowMode)]     = windowModeIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::VSync)]          = vsyncIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::LimitFps)]       = fpsIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AntiLag2)]       = antiLag2Iface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::NvidiaReflex)]   = nvidiaReflexIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::GraphicsPreset)] = presetIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AntiAliasing)]   = aaIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::Tonemapper)]     = tonemapIface;
    ReleaseSRWLockExclusive(&g_uiLock);
    g_resScaleIfaceData.store(resScaleIface, std::memory_order_release);

    SyncStagedStateFromLiveConfig();

    std::vector<void*> addedElemRefs{vsyncRef, fpsRef, resScaleRef, presetRef, aaRef, tonemapRef};
    std::vector<void*> addedComps{windowModeIface, vsyncIface, fpsIface, resScaleIface, presetIface, aaIface, tonemapIface};
    if (antiLag2Ref && antiLag2Iface) {
        addedElemRefs.push_back(antiLag2Ref);
        addedComps.push_back(antiLag2Iface);
    }
    if (nvidiaReflexRef && nvidiaReflexIface) {
        addedElemRefs.push_back(nvidiaReflexRef);
        addedComps.push_back(nvidiaReflexIface);
    }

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
             std::pair{antiLag2Ref, antiLag2Iface},
             std::pair{nvidiaReflexRef, nvidiaReflexIface},
             std::pair{presetRef, presetIface},
             std::pair{aaRef, aaIface},
             std::pair{tonemapRef, tonemapIface},
         }) {
        if (!rowRef || !listIface) {
            continue;
        }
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

    // Ordered PC-first layout (AMD Anti-Lag 2 / NVIDIA Reflex row is inserted only when detected on this system)
    fb::DataContainer* const desiredRows[] = {
        rowScreenRes,                                        // 1. Screen Resolution
        rowFullScreen,                                       // 2. Window Mode
        static_cast<fb::DataContainer*>(vsyncRef),           // 3. VSync
        static_cast<fb::DataContainer*>(fpsRef),             // 4. Limit FPS
        static_cast<fb::DataContainer*>(antiLag2Ref),        // 5a. AMD Anti-Lag 2 (optional, detected-only)
        static_cast<fb::DataContainer*>(nvidiaReflexRef),    // 5b. NVIDIA Reflex (optional, detected-only)
        static_cast<fb::DataContainer*>(resScaleRef),        // 6. Resolution Scale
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
        static_cast<fb::DataContainer*>(tonemapRef),         // 19. Tonemapper
        rowReset,                                            // 20. Reset to Default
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

    void** elemsArr = AllocFbArray(newElems.data(), newElems.size());
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
    fb::LinkConnection* linksArr = AllocFbArray(finalLinks.data(), finalLinks.size());
    EventConnection* eventsArr = AllocFbArray(newEvents.data(), newEvents.size());
    if (!elemsArr || !compsArr || !propsArr || !linksArr || !eventsArr) {
        return;
    }

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, elemsArr);
    WriteFieldSafe<void**>(subMenuObj + 0x30, compsArr);
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, propsArr);
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, linksArr);
    WriteFieldSafe<EventConnection*>(bpAddr + 0x38, eventsArr);

    static std::atomic<bool> loggedOnce{false};
    if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info("SettingsMenuMod: rebuilt PC SETTINGS with %zu ordered rows.", visibleIdx);
    } else {
        log::Debug("SettingsMenuMod: rebuilt PC SETTINGS with %zu ordered rows.", visibleIdx);
    }
}

// ============================================================================
// 3b. Patch AUDIO Settings (UI/Menu/Settings/SubMenuSettingsAudioWidget)
// ============================================================================

void PatchSubMenuSettingsAudioWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleUserPtr(subMenuObj)) {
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
                IsPlausibleUserPtr(optPtr) && SafeReadI32(optPtr + 0x20, cat) && cat == 0 &&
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

    void** elemsArr = AllocFbArray(newElems.data(), newElems.size());
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
    fb::LinkConnection* linksArr = AllocFbArray(finalLinks.data(), finalLinks.size());
    if (!elemsArr || !compsArr || !propsArr || !linksArr) {
        return;
    }

    WriteFieldSafe<void**>(buttonsLayerAddr + 0x20, elemsArr);
    WriteFieldSafe<void**>(subMenuObj + 0x30, compsArr);
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, propsArr);
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, linksArr);

    static std::atomic<bool> loggedOnce{false};
    if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info("SettingsMenuMod: rebuilt AUDIO settings with Master Volume & Speakers (%zu Win32 rows).", visibleIdx);
    } else {
        log::Debug("SettingsMenuMod: rebuilt AUDIO settings with Master Volume & Speakers (%zu Win32 rows).", visibleIdx);
    }
}

// ============================================================================
// 4. Patch EXTRAS Easter Egg (SubMenuExtraWidget + SubMenuExtraContainerWidget)
// ============================================================================

void PatchSubMenuExtraWidget(uintptr_t bpAddr) {
    uintptr_t subMenuObj = 0;
    uintptr_t ifaceDesc  = 0;
    if (!SafeReadPtr(bpAddr + 0x40, subMenuObj) || !IsPlausibleUserPtr(subMenuObj) ||
        !SafeReadPtr(bpAddr + 0x28, ifaceDesc) || !IsPlausibleUserPtr(ifaceDesc)) {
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

    DynamicLink* outLinksArr = AllocFbArray(newOutLinks.data(), newOutLinks.size());
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    fb::LinkConnection* linksArr = AllocFbArray(newLinks.data(), newLinks.size());
    if (!outLinksArr || !compsArr || !linksArr) {
        return;
    }

    WriteFieldSafe<DynamicLink*>(ifaceDesc + 0x30, outLinksArr);
    WriteFieldSafe<void**>(subMenuObj + 0x30, compsArr);
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, linksArr);

    static std::atomic<bool> loggedOnce{false};
    if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info("SettingsMenuMod: added RIVALS UNLEASHED button to EXTRAS.");
    } else {
        log::Debug("SettingsMenuMod: added RIVALS UNLEASHED button to EXTRAS.");
    }
}

void* FindGettingStartedBlueprintFromManualContainer(uintptr_t manualContainerBpAddr) noexcept {
    if (!IsPlausibleUserPtr(manualContainerBpAddr)) {
        return nullptr;
    }
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(manualContainerBpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
        return nullptr;
    }
    constexpr uintptr_t widgetRefVft = kVtableWidgetRefEntityData;
    constexpr uintptr_t widgetBpVft  = kVtableUIWidgetBlueprint;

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
                SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleUserPtr(childBp) &&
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
    if (!IsPlausibleUserPtr(srcBpAddr) || !SafeReadPtr(srcBpAddr + 0x40, srcSubMenu) || !IsPlausibleUserPtr(srcSubMenu)) {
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
    void** layerElemsArr = AllocFbArray(singleElem, 1);
    void** subLayersArr = AllocFbArray(singleLayer, 1);
    if (!layerElemsArr || !subLayersArr) {
        return nullptr;
    }
    *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(clonedLayer) + 0x20) = layerElemsArr;
    *reinterpret_cast<void***>(subAddr + 0x20) = subLayersArr;

    std::vector<void*> newComps(origComps, origComps + compCount);
    for (void*& c : newComps) {
        c = remapPtr(static_cast<fb::DataContainer*>(c));
    }
    void** compsArr = AllocFbArray(newComps.data(), newComps.size());
    if (!compsArr) {
        return nullptr;
    }
    *reinterpret_cast<void***>(subAddr + 0x30) = compsArr;

    if (propCount > 0 && origProps) {
        std::vector<fb::PropertyConnection> newProps(origProps, origProps + propCount);
        for (auto& pc : newProps) {
            pc.source = remapPtr(pc.source);
            pc.target = remapPtr(pc.target);
        }
        fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
        if (!propsArr) {
            return nullptr;
        }
        *reinterpret_cast<fb::PropertyConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x18) = propsArr;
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
    fb::LinkConnection* linksArr = AllocFbArray(newLinks.data(), newLinks.size());
    if (!linksArr) {
        return nullptr;
    }
    *reinterpret_cast<fb::LinkConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x20) = linksArr;

    if (eventCount > 0 && origEvents) {
        std::vector<EventConnection> newEvents(origEvents, origEvents + eventCount);
        for (auto& ec : newEvents) {
            ec.source = remapPtr(ec.source);
            ec.target = remapPtr(ec.target);
        }
        EventConnection* eventsArr = AllocFbArray(newEvents.data(), newEvents.size());
        if (!eventsArr) {
            return nullptr;
        }
        *reinterpret_cast<EventConnection**>(reinterpret_cast<uintptr_t>(clonedBp) + 0x38) = eventsArr;
    }

    return clonedBp;
}

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept;
void EnsureBlueprintPatchedOnce(uintptr_t bpAddr);

void PatchSubMenuExtraContainerWidget(uintptr_t bpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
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
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(extrasRef) + 0x18, extrasChildBp) && IsPlausibleUserPtr(extrasChildBp)) {
        EnsureBlueprintPatchedOnce(extrasChildBp);
    }

    // Always resolve SubMenuManualGettingStartedWidget fresh from manualRef inside the active compartment first!
    void* gettingStartedBp = nullptr;
    uintptr_t manualContainerBp = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(manualRef) + 0x18, manualContainerBp) &&
        IsPlausibleUserPtr(manualContainerBp)) {
        gettingStartedBp = FindGettingStartedBlueprintFromManualContainer(manualContainerBp);
        if (gettingStartedBp) {
            g_cachedGettingStartedBp.store(gettingStartedBp, std::memory_order_release);
        }
    }
    if (!gettingStartedBp) {
        void* cached = g_cachedGettingStartedBp.load(std::memory_order_acquire);
        const auto cachedAddr = reinterpret_cast<uintptr_t>(cached);
        constexpr uintptr_t widgetBpVft = kVtableUIWidgetBlueprint;
        uintptr_t cachedVft = 0;
        const char* cachedName = nullptr;
        if (IsPlausibleUserPtr(cachedAddr) &&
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
    const char** strPropsArr = nullptr;
    const bool expandStrProps = (strPropCount == 2 && origStrProps);
    if (expandStrProps) {
        const char* newStrProps[3]{origStrProps[0], origStrProps[1], "Unleashed"};
        strPropsArr = AllocFbArray(newStrProps, 3);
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

    void** elemsArr = AllocFbArray(newElems.data(), newElems.size());
    fb::PropertyConnection* propsArr = AllocFbArray(newProps.data(), newProps.size());
    fb::LinkConnection* linksArr = AllocFbArray(newLinks.data(), newLinks.size());
    if ((expandStrProps && !strPropsArr) || !elemsArr || !propsArr || !linksArr) {
        return;
    }

    if (expandStrProps) {
        WriteFieldSafe<const char**>(switchAddr + 0x18, strPropsArr);
    }
    WriteFieldSafe<void**>(menusLayerAddr + 0x20, elemsArr);
    WriteFieldSafe<fb::PropertyConnection*>(bpAddr + 0x18, propsArr);
    WriteFieldSafe<fb::LinkConnection*>(bpAddr + 0x20, linksArr);

    static std::atomic<bool> loggedOnce{false};
    if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        log::Info("SettingsMenuMod: wired RIVALS UNLEASHED 4-chapter page into SubMenuExtraContainerWidget.");
    } else {
        log::Debug("SettingsMenuMod: wired RIVALS UNLEASHED 4-chapter page into SubMenuExtraContainerWidget.");
    }
}

// ============================================================================
// Gamepad Configuration Diagram (UI/Menu/Settings/SubMenuSettingsXBOX360Widget)
// ============================================================================
// Shipped XBOX360Widget authors OBJ[12] ("L3") with UIElementEntityData::Color.Alpha
// (+0x60) = 0.0f so vanilla "None" is invisible, and XBOX360Controller.dds has no
// baked dotted leader line for L3. We:
//   1. Un-hide L3 by setting Color.Alpha (+0x60) = 1.0f when L3 Photo Mode is active
//      (0.0f when R3 or Off is selected), copy R3's FrontEndControllers 30pt FontStyle
//      (+0x100) onto L3, and rewrite L3/R3 String (+0x120) -> ID_RU_CTRL_PAD_{L3,R3}.
//   2. Synthesize 23 permanent RaceUIElementFillEntityData dots (1 center stick marker
//      5x5 + 15 diagonal 45-deg dots + 7 horizontal dots, matching R3's exact 3x3 / 9px
//      pitch in 800x500 widget coords) into OBJ[18] UIElementLayerEntityData::Elements.
//      UIElementColor::evaluate (0x140390A80) reads m_data + 0x60 live every frame, so
//      toggling Color.Alpha live shows/hides the entire L3 leader with zero extra hooks.
struct Xbox360DotSpec {
    float x;
    float y;
    float w;
    float h;
    const char* name;
};

// Measured in 800x500 widget space from ui/textures/generic/settings/xbox360 (512x256 DXT5):
// Left Stick cap center = (188.7, 316.7), 45-deg bend = (94.4, 411.0), leftmost dot = (28.0, 411.0),
// matching LS ("Steering", Offset.Y=293, line Y=317 = Offset.Y+24) and L3 (Offset.Y=387, line Y=411).
constexpr Xbox360DotSpec kXbox360L3DotSpecs[kXbox360L3DotCount] = {
    {186.20f, 314.20f, 5.0f, 5.0f, "RuL3Dot00"}, // Left Stick center marker (matches R3 center dot)
    {180.91f, 321.49f, 3.0f, 3.0f, "RuL3Dot01"},
    {174.63f, 327.77f, 3.0f, 3.0f, "RuL3Dot02"},
    {168.34f, 334.06f, 3.0f, 3.0f, "RuL3Dot03"},
    {162.05f, 340.35f, 3.0f, 3.0f, "RuL3Dot04"},
    {155.77f, 346.63f, 3.0f, 3.0f, "RuL3Dot05"},
    {149.48f, 352.92f, 3.0f, 3.0f, "RuL3Dot06"},
    {143.19f, 359.21f, 3.0f, 3.0f, "RuL3Dot07"},
    {136.91f, 365.49f, 3.0f, 3.0f, "RuL3Dot08"},
    {130.62f, 371.78f, 3.0f, 3.0f, "RuL3Dot09"},
    {124.33f, 378.07f, 3.0f, 3.0f, "RuL3Dot10"},
    {118.05f, 384.35f, 3.0f, 3.0f, "RuL3Dot11"},
    {111.76f, 390.64f, 3.0f, 3.0f, "RuL3Dot12"},
    {105.47f, 396.93f, 3.0f, 3.0f, "RuL3Dot13"},
    { 99.19f, 403.21f, 3.0f, 3.0f, "RuL3Dot14"},
    { 92.90f, 409.50f, 3.0f, 3.0f, "RuL3Dot15"}, // 45-deg corner
    { 83.41f, 409.50f, 3.0f, 3.0f, "RuL3Dot16"},
    { 73.93f, 409.50f, 3.0f, 3.0f, "RuL3Dot17"},
    { 64.44f, 409.50f, 3.0f, 3.0f, "RuL3Dot18"},
    { 54.96f, 409.50f, 3.0f, 3.0f, "RuL3Dot19"},
    { 45.47f, 409.50f, 3.0f, 3.0f, "RuL3Dot20"},
    { 35.99f, 409.50f, 3.0f, 3.0f, "RuL3Dot21"},
    { 26.50f, 409.50f, 3.0f, 3.0f, "RuL3Dot22"}, // Leftmost dot (X=28.0 center, matching LS/DUp)
};

bool EnsureXbox360L3LeaderDots(uintptr_t l3TemplateElem, bool l3Active) noexcept {
    if (l3TemplateElem == 0) {
        return false;
    }
    if (g_xbox360L3DotDataPtrs[0].load(std::memory_order_acquire) != nullptr) {
        return true;
    }

    ScopedBlueprintCs cs;
    if (g_xbox360L3DotDataPtrs[0].load(std::memory_order_acquire) != nullptr) {
        return true;
    }

    constexpr uintptr_t fillVft = kVtableRaceFillEntityData;
    const char* const emptyCStr = GetEmptyFbCString();

    bool allAllocated = true;
    std::array<void*, kXbox360L3DotCount> built{};
    for (size_t i = 0; i < kXbox360L3DotCount; ++i) {
        // RaceUIElementFillEntityData (size 0x100) has zero extra fields beyond RaceUIElementEntityData;
        // cloning the first 0x100 bytes from OBJ[12] copies exact transform/color/tint/scale defaults.
        void* dot = CloneDataContainer(reinterpret_cast<const void*>(l3TemplateElem), 0x100);
        if (!dot) {
            allAllocated = false;
            break;
        }
        const auto dAddr = reinterpret_cast<uintptr_t>(dot);
        const auto& spec = kXbox360L3DotSpecs[i];
        const float dotAlpha = l3Active ? (i == 0 ? 1.0f : 0.92f) : 0.0f;

        *reinterpret_cast<uintptr_t*>(dAddr + 0x00ULL)   = fillVft;
        *reinterpret_cast<uint32_t*>(dAddr + 0x10ULL)    = 0U;                     // Flags
        *reinterpret_cast<const char**>(dAddr + 0x18ULL) = spec.name;              // InstanceName
        *reinterpret_cast<const char**>(dAddr + 0x48ULL) = emptyCStr;              // Transform.PropertyName
        *reinterpret_cast<float*>(dAddr + 0x50ULL)       = 1.0f;                   // Color.Rgb.x
        *reinterpret_cast<float*>(dAddr + 0x54ULL)       = 1.0f;                   // Color.Rgb.y
        *reinterpret_cast<float*>(dAddr + 0x58ULL)       = 1.0f;                   // Color.Rgb.z
        *reinterpret_cast<float*>(dAddr + 0x60ULL)       = dotAlpha;               // Color.Alpha (live-read!)
        *reinterpret_cast<const char**>(dAddr + 0x68ULL) = emptyCStr;              // Color.PropertyName
        *reinterpret_cast<uint32_t*>(dAddr + 0x90ULL)    = Fnv1Hash32(spec.name);  // InstanceNameHash
        *reinterpret_cast<float*>(dAddr + 0x94ULL)       = spec.w;                 // Size.X
        *reinterpret_cast<float*>(dAddr + 0x98ULL)       = spec.h;                 // Size.Y
        *reinterpret_cast<int32_t*>(dAddr + 0x9CULL)     = 0;                      // UILayoutMode_AnchorOffset
        *reinterpret_cast<float*>(dAddr + 0xA0ULL)       = spec.x;                 // Offset.X
        *reinterpret_cast<float*>(dAddr + 0xA4ULL)       = spec.y;                 // Offset.Y
        *reinterpret_cast<float*>(dAddr + 0xA8ULL)       = 0.0f;                   // Anchor.X
        *reinterpret_cast<float*>(dAddr + 0xACULL)       = 0.0f;                   // Anchor.Y
        *reinterpret_cast<uint8_t*>(dAddr + 0xC8ULL)     = 1U;                     // Visible = true
        *reinterpret_cast<float*>(dAddr + 0xD0ULL)       = 1.0f;                   // Tint.x
        *reinterpret_cast<float*>(dAddr + 0xD4ULL)       = 1.0f;                   // Tint.y
        *reinterpret_cast<float*>(dAddr + 0xD8ULL)       = 1.0f;                   // Tint.z
        *reinterpret_cast<float*>(dAddr + 0xE0ULL)       = 1.0f;                   // Scale.x
        *reinterpret_cast<float*>(dAddr + 0xE4ULL)       = 1.0f;                   // Scale.y
        *reinterpret_cast<float*>(dAddr + 0xE8ULL)       = 1.0f;                   // Scale.z
        *reinterpret_cast<float*>(dAddr + 0xF0ULL)       = 1.0f;                   // RaceUIElementEntityData::Alpha
        *reinterpret_cast<int32_t*>(dAddr + 0xF4ULL)     = 1;                      // UIElementBlendType_AlphaBlend
        built[i] = dot;
    }

    if (allAllocated) {
        // Store index 1..N-1 first, then index 0 with release semantics as the published sentinel.
        for (size_t i = 1; i < kXbox360L3DotCount; ++i) {
            g_xbox360L3DotDataPtrs[i].store(built[i], std::memory_order_relaxed);
        }
        g_xbox360L3DotDataPtrs[0].store(built[0], std::memory_order_release);
    }

    return allAllocated;
}

void PatchSubMenuSettingsXBOX360Widget(uintptr_t bpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(bpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
        return;
    }

    constexpr uintptr_t textFieldVft = kVtableRaceTextFieldEntityData;

    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(rootObj + 0x20, layers);
    if (layerCount == 0 || !layers) {
        return;
    }

    uintptr_t l3Elem = 0;
    uintptr_t r3Elem = 0;
    uintptr_t l3LayerAddr = 0;
    for (size_t li = 0; li < layerCount; ++li) {
        if (!layers[li]) {
            continue;
        }
        const auto curLayerAddr = reinterpret_cast<uintptr_t>(layers[li]);
        void* const* elems = nullptr;
        const size_t elemCount = ReadFbArraySpan<void*>(curLayerAddr + 0x20, elems);
        for (size_t ei = 0; ei < elemCount; ++ei) {
            if (!elems[ei]) {
                continue;
            }
            const auto elemAddr = reinterpret_cast<uintptr_t>(elems[ei]);
            uintptr_t elemVft = 0;
            if (!SafeReadPtr(elemAddr, elemVft) || elemVft != textFieldVft) {
                continue;
            }
            const char* instName = nullptr;
            if (!SafeReadCStr(elemAddr + 0x18, instName) || !instName) {
                continue;
            }
            if (std::strcmp(instName, "L3") == 0) {
                l3Elem = elemAddr;
                l3LayerAddr = curLayerAddr;
            } else if (std::strcmp(instName, "R3") == 0) {
                r3Elem = elemAddr;
            }
        }
    }

    if (l3Elem == 0) {
        return;
    }

    const Config cfg = Config::Get();
    const bool l3Active = cfg.enablePhotoMode;
    bool mutated = false;
    bool dotsInjected = false;

    // Pin refcount before mutating CString (+0x120) / FontStyle (+0x100) / Color.Alpha (+0x60)
    // so compartment unload never runs ~RaceUIElementTextFieldEntityData.
    PinDataContainerRefCount(reinterpret_cast<void*>(l3Elem));
    const char* curStr = nullptr;
    if (!SafeReadCStr(l3Elem + 0x120, curStr) || !curStr ||
        std::strcmp(curStr, "ID_RU_CTRL_PAD_L3") != 0) {
        WriteFieldSafe<const char*>(l3Elem + 0x120, "ID_RU_CTRL_PAD_L3");
        mutated = true;
    }
    uintptr_t r3Font = 0;
    uintptr_t l3Font = 0;
    if (r3Elem != 0 &&
        SafeReadPtr(r3Elem + 0x100, r3Font) && IsPlausibleUserPtr(r3Font) &&
        (!SafeReadPtr(l3Elem + 0x100, l3Font) || l3Font != r3Font)) {
        WriteFieldSafe<uintptr_t>(l3Elem + 0x100, r3Font);
        mutated = true;
    }
    // Shipped OBJ[12] ("L3") has UIElementEntityData::Color.Alpha (+0x60) = 0.0f; un-hide
    // when Photo Mode is enabled and ensure Visible (+0xC8) / Color.Rgb / RaceAlpha are valid.
    WriteFieldSafe<float>(l3Elem + 0x50ULL, 1.0f);
    WriteFieldSafe<float>(l3Elem + 0x54ULL, 1.0f);
    WriteFieldSafe<float>(l3Elem + 0x58ULL, 1.0f);
    WriteFieldSafe<float>(l3Elem + 0x60ULL, l3Active ? 1.0f : 0.0f);
    WriteFieldSafe<uint8_t>(l3Elem + 0xC8ULL, uint8_t{1});
    WriteFieldSafe<float>(l3Elem + 0xF0ULL, 1.0f);

    // Append synthesized native RaceUIElementFillEntityData dotted leader line to OBJ[18]->Elements.
    if (l3LayerAddr != 0 && EnsureXbox360L3LeaderDots(l3Elem, l3Active)) {
        void* const firstDot = g_xbox360L3DotDataPtrs[0].load(std::memory_order_acquire);
        void* const* layerElems = nullptr;
        const size_t layerElemCount = ReadFbArraySpan<void*>(l3LayerAddr + 0x20, layerElems);
        bool alreadyHasDots = false;
        for (size_t ei = 0; ei < layerElemCount; ++ei) {
            if (layerElems[ei] == firstDot) {
                alreadyHasDots = true;
                break;
            }
        }
        if (!alreadyHasDots && layerElems != nullptr && layerElemCount > 0) {
            PinDataContainerRefCount(reinterpret_cast<void*>(l3LayerAddr));
            std::vector<void*> newElems;
            newElems.reserve(layerElemCount + kXbox360L3DotCount);
            newElems.insert(newElems.end(), layerElems, layerElems + layerElemCount);
            for (size_t di = 0; di < kXbox360L3DotCount; ++di) {
                if (void* d = g_xbox360L3DotDataPtrs[di].load(std::memory_order_acquire); d != nullptr) {
                    newElems.push_back(d);
                }
            }
            if (void** newArr = AllocFbArray(newElems.data(), newElems.size())) {
                WriteFieldSafe<void**>(l3LayerAddr + 0x20ULL, newArr);
                dotsInjected = true;
                mutated = true;
            }
        }
    }

    OnXbox360CalloutTextDataPatched(reinterpret_cast<const void*>(l3Elem));

    if (mutated) {
        static std::atomic<bool> loggedOnce{false};
        if (!loggedOnce.exchange(true, std::memory_order_acq_rel)) {
            log::Info(
                "SettingsMenuMod: patched SubMenuSettingsXBOX360Widget L3 callout "
                "(L3=0x%llX, L3Alpha=%.1f, dots=%s).",
                static_cast<unsigned long long>(l3Elem),
                l3Active ? 1.0f : 0.0f,
                dotsInjected ? "injected(23)" : "reused");
        } else {
            log::Debug(
                "SettingsMenuMod: patched SubMenuSettingsXBOX360Widget L3 callout "
                "(L3=0x%llX, L3Alpha=%.1f, dots=%s).",
                static_cast<unsigned long long>(l3Elem),
                l3Active ? 1.0f : 0.0f,
                dotsInjected ? "injected(23)" : "reused");
        }
    }
}

// ============================================================================
// Blueprint Dispatch & Container Pre-Walk
// ============================================================================

bool MatchSuffixIgnoreCaseWithLen(const char* str, size_t sLen, const char* suffix, size_t xLen) noexcept {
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

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept {
    if (!str || !suffix) {
        return false;
    }
    return MatchSuffixIgnoreCaseWithLen(str, std::strlen(str), suffix, std::strlen(suffix));
}

bool IsSettingsMenuTargetName(const char* name) noexcept {
    if (!name) {
        return false;
    }
    const size_t len = std::strlen(name);
    // Shortest target is "UI/Menu/Settings/SubMenuExtraWidget" (35 chars) and every target ends with "Widget".
    if (len < 35u || !MatchSuffixIgnoreCaseWithLen(name, len, "Widget", 6u)) {
        return false;
    }
    return MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/Manual/SubMenuManualGettingStartedWidget", 57u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsContainerWidget", 47u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsControlsWidget", 46u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsXBOX360Widget", 45u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsWidget", 38u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsGameplayWidget", 46u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsDisplayWidget", 45u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuSettingsAudioWidget", 43u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuExtraWidget", 35u) ||
           MatchSuffixIgnoreCaseWithLen(name, len, "UI/Menu/Settings/SubMenuExtraContainerWidget", 44u);
}

void PatchSubMenuSettingsContainerChildren(uintptr_t containerBpAddr) {
    uintptr_t rootObj = 0;
    if (!SafeReadPtr(containerBpAddr + 0x40, rootObj) || !IsPlausibleUserPtr(rootObj)) {
        return;
    }
    constexpr uintptr_t widgetRefVft = kVtableWidgetRefEntityData;
    constexpr uintptr_t widgetBpVft  = kVtableUIWidgetBlueprint;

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
                SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleUserPtr(childBp) &&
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
    if (!IsPlausibleUserPtr(bpAddr)) {
        return;
    }
    const char* name = nullptr;
    if (!SafeReadCStr(bpAddr + 0x10, name) || !IsSettingsMenuTargetName(name)) {
        return;
    }

    if (MatchSuffixIgnoreCase(name, "UI/Menu/Settings/Manual/SubMenuManualGettingStartedWidget")) {
        g_cachedGettingStartedBp.store(reinterpret_cast<void*>(bpAddr), std::memory_order_release);
        return;
    }

    ScopedBlueprintCs cs;

    const bool isContainer    = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsContainerWidget");
    const bool isControls     = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsControlsWidget");
    const bool isXbox360      = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsXBOX360Widget");
    const bool isHub          = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsWidget");
    const bool isGameplay     = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsGameplayWidget");
    const bool isDisplay      = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsDisplayWidget");
    const bool isAudio        = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuSettingsAudioWidget");
    const bool isExtra        = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuExtraWidget");
    const bool isExtraCont    = MatchSuffixIgnoreCase(name, "UI/Menu/Settings/SubMenuExtraContainerWidget");

    if (!isContainer && !isControls && !isXbox360 && !isHub &&
        !isGameplay && !isDisplay && !isAudio && !isExtra && !isExtraCont) {
        return;
    }

    // Verify vtable is a valid .rdata pointer before mutating
    uintptr_t vft = 0;
    if (!SafeReadPtr(bpAddr, vft) || !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return;
    }

    // Container / Controls blueprints do not replace their own LinkConnections; always walk children so
    // streamed compartment reloads (Hideout <-> Driving) verify each child blueprint.
    if (isContainer || isControls) {
        PatchSubMenuSettingsContainerChildren(bpAddr);
        return;
    }

    // SubMenuSettingsXBOX360Widget has an empty LinkConnections array; patch directly & idempotently
    // without caching in g_patchedBlueprints so Hideout <-> Driving reloads never skip it.
    if (isXbox360) {
        PatchSubMenuSettingsXBOX360Widget(bpAddr);
        return;
    }

    uintptr_t liveLinks = 0;
    (void)SafeReadPtr(bpAddr + 0x20, liveLinks);

    const auto it = g_patchedBlueprints->find(bpAddr);
    const bool alreadyPatched = (it != g_patchedBlueprints->end() && liveLinks != 0 && it->second == liveLinks);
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
    }

    uintptr_t postLinks = 0;
    if (SafeReadPtr(bpAddr + 0x20, postLinks) && postLinks != 0 && postLinks != liveLinks) {
        (*g_patchedBlueprints)[bpAddr] = postLinks;
    }
}

} // namespace

void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName) {
    ru::hooks::ScopedActiveCall<uint32_t> activeCall(g_activeHookCalls);
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    if (rawAssetName != nullptr && !IsSettingsMenuTargetName(rawAssetName)) {
        return;
    }
    EnsureBlueprintPatchedOnce(reinterpret_cast<uintptr_t>(dataBusPtr));
}


} // namespace ru::ui::detail
