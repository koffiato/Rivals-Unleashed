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
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ru::ui::detail {
namespace {

INIT_ONCE g_blueprintCsOnce = INIT_ONCE_STATIC_INIT;
CRITICAL_SECTION g_blueprintCs{};

std::atomic<bool> g_loggedReorderSettings{false};
std::atomic<bool> g_loggedAddGameRows{false};
std::atomic<bool> g_loggedRebuildPc{false};
std::atomic<bool> g_loggedRebuildAudio{false};

BOOL CALLBACK InitBlueprintCsCallback(PINIT_ONCE, PVOID, PVOID*) noexcept {
    InitializeCriticalSectionAndSpinCount(&g_blueprintCs, 4000u);
    return TRUE;
}

ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_patchedBlueprints{};
static_assert(std::is_trivially_destructible_v<decltype(g_patchedBlueprints)>);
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

struct SubMenuBlueprintView {
    uintptr_t subMenuObj = 0;
    uintptr_t buttonsLayerAddr = 0;
    void* const* layerElems = nullptr;
    size_t elemCount = 0;
    void* const* comps = nullptr;
    size_t compCount = 0;
    const fb::PropertyConnection* origProps = nullptr;
    size_t propCount = 0;
    const fb::LinkConnection* origLinks = nullptr;
    size_t linkCount = 0;
    const EventConnection* origEvents = nullptr;
    size_t eventCount = 0;
};

bool ReadSubMenuBlueprintView(
    uintptr_t bpAddr,
    SubMenuBlueprintView& out,
    size_t minElemCount,
    bool requireProps,
    bool requireEvents) noexcept {
    out = {};
    if (!SafeReadPtr(bpAddr + 0x40, out.subMenuObj) || !IsPlausibleUserPtr(out.subMenuObj)) {
        return false;
    }
    void* const* layers = nullptr;
    const size_t layerCount = ReadFbArraySpan<void*>(out.subMenuObj + 0x20, layers);
    out.compCount = ReadFbArraySpan<void*>(out.subMenuObj + 0x30, out.comps);
    out.propCount = ReadFbArraySpan<fb::PropertyConnection>(bpAddr + 0x18, out.origProps);
    out.linkCount = ReadFbArraySpan<fb::LinkConnection>(bpAddr + 0x20, out.origLinks);
    out.eventCount = ReadFbArraySpan<EventConnection>(bpAddr + 0x38, out.origEvents);
    if (layerCount == 0 || !layers || !layers[0] ||
        out.compCount == 0 || !out.comps ||
        out.linkCount == 0 || !out.origLinks ||
        (requireProps && (out.propCount == 0 || !out.origProps)) ||
        (requireEvents && (out.eventCount == 0 || !out.origEvents))) {
        return false;
    }
    out.buttonsLayerAddr = reinterpret_cast<uintptr_t>(layers[0]);
    out.elemCount = ReadFbArraySpan<void*>(out.buttonsLayerAddr + 0x20, out.layerElems);
    return out.elemCount >= minElemCount && out.layerElems != nullptr;
}

void* CreateSliderInterfaceData(
    const void* templateSliderIface,
    const char* labelSid,
    const char* helpSid,
    float initialNorm) noexcept {
    void* iface = CloneDataContainer(templateSliderIface, 0x38);
    if (!iface) {
        return nullptr;
    }
    const auto addr = reinterpret_cast<uintptr_t>(iface);
    *reinterpret_cast<const char**>(addr + 0x18) = labelSid;
    *reinterpret_cast<const char**>(addr + 0x20) = helpSid;
    *reinterpret_cast<float*>(addr + 0x28) = 0.0f; // Min (must be 0.0..1.0)
    *reinterpret_cast<float*>(addr + 0x2C) = 1.0f; // Max
    *reinterpret_cast<float*>(addr + 0x30) = initialNorm;
    return iface;
}

bool DeepCopyMathOpOperators(const void* srcMathOp, void* dstMathOp) noexcept {
    if (!srcMathOp || !dstMathOp) {
        return false;
    }
    const int32_t* ops = nullptr;
    const size_t opCount = ReadFbArraySpan<int32_t>(reinterpret_cast<uintptr_t>(srcMathOp) + 0x20, ops);
    if (opCount > 0 && ops) {
        int32_t* opsArr = AllocFbArray(ops, opCount);
        if (!opsArr) {
            return false;
        }
        WriteFieldSafe<int32_t*>(reinterpret_cast<uintptr_t>(dstMathOp) + 0x20, opsArr);
    } else {
        WriteFieldSafe<void*>(reinterpret_cast<uintptr_t>(dstMathOp) + 0x20, GetEmptyFbArray());
    }
    return true;
}

void AppendProfileEnumTiers(
    void* optionAsset,
    size_t minOrigCount,
    size_t maxOrigCount,
    const char* const* extraSids,
    size_t extraCount,
    void (*syncFn)()) noexcept {
    if (!optionAsset || !extraSids || extraCount == 0 || !syncFn) {
        return;
    }
    const auto optAddr = reinterpret_cast<uintptr_t>(optionAsset);
    const ProfileOptionDataEnumItem* oldItems = nullptr;
    const size_t count = ReadFbArraySpan<ProfileOptionDataEnumItem>(optAddr + 0x28, oldItems);
    const size_t targetCount = maxOrigCount + extraCount;
    if (count >= targetCount) {
        syncFn();
        return;
    }
    if (count < minOrigCount || count > maxOrigCount || !oldItems) {
        return;
    }
    std::vector<ProfileOptionDataEnumItem> items;
    items.reserve(count + extraCount);
    for (size_t i = 0; i < count; ++i) {
        items.push_back(oldItems[i]);
    }
    for (size_t i = 0; i < extraCount; ++i) {
        items.push_back(ProfileOptionDataEnumItem{extraSids[i], false, {}});
    }
    if (auto* newArr = AllocFbArray(items.data(), items.size())) {
        WriteFieldSafe<ProfileOptionDataEnumItem*>(optAddr + 0x28, newArr);
        syncFn();
    }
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

void EnterBlueprintCs() noexcept {
    (void)InitOnceExecuteOnce(&g_blueprintCsOnce, &InitBlueprintCsCallback, nullptr, nullptr);
    EnterCriticalSection(&g_blueprintCs);
}

void LeaveBlueprintCs() noexcept {
    LeaveCriticalSection(&g_blueprintCs);
}

void LogOnceOrDebug(std::atomic<bool>& flag, const char* fmt, ...) noexcept {
    if (!fmt) {
        return;
    }
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) {
        return;
    }
    buf[sizeof(buf) - 1] = '\0';
    if (!flag.exchange(true, std::memory_order_acq_rel)) {
        log::Info("%s", buf);
    } else {
        log::Debug("%s", buf);
    }
}

void* CloneWidgetRef(const void* templateWidgetRef, const char* instanceName, void* overrideBp) noexcept {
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

void PatchAmbientOcclusionTiers(void* aoOptionEnumAsset) noexcept {
    static constexpr const char* kExtraSids[2] = {"ID_RU_HBAO_FULL", "ID_RU_VBAO"};
    AppendProfileEnumTiers(aoOptionEnumAsset, 3, 3, kExtraSids, 2, &SyncAmbientOcclusionProfileFromConfig);
}

void PatchShadowQualityTiers(void* shadowOptionEnumAsset) noexcept {
    static constexpr const char* kExtraSids[1] = {"ID_RU_UNLEASHED"};
    AppendProfileEnumTiers(shadowOptionEnumAsset, 4, 4, kExtraSids, 1, &SyncShadowQualityProfileFromConfig);
}

void PatchReflectionQualityTiers(void* reflOptionEnumAsset) noexcept {
    static constexpr const char* kExtraSids[1] = {"ID_RU_UNLEASHED"};
    AppendProfileEnumTiers(reflOptionEnumAsset, 4, 4, kExtraSids, 1, &SyncReflectionQualityProfileFromConfig);
}

namespace {


// Clones UI/Menu/UIMenuSliderButton with a custom 1-op MathOp and float constant
// feeding LocalizationUnits_Percent (11, Precision=0) so unfocused Obj[9] displays custom percent ranges
// (e.g. "50%".."150%" for Resolution Scale, "0%".."100%" for Sharpness, "0%".."30%" for Stick Deadzone).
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

// Clones UI/Menu/UIMenuSliderButton so unfocused Obj[9] displays "50%".."150%"
// via Add(BarValue, 0.5005f) -> Percent (0.0 = 50% empty bar, 0.5 = 100%, 1.0 = 150%).
void* BuildResolutionScaleSliderBlueprint(const void* origSliderBp) noexcept {
    return BuildCustomPercentSliderBlueprint(
        origSliderBp,
        "UI/Menu/UIMenuResolutionScaleSliderButton",
        0 /* MathOp_Add */,
        0.5005f);
}

// Clones UI/Menu/UIMenuSliderButton so unfocused Obj[9] displays "0%".."100%"
// via Multiply(BarValue, 1.0005f) -> Percent (avoids float32 truncation at 5% steps).
void* BuildSharpnessSliderBlueprint(const void* origSliderBp) noexcept {
    return BuildCustomPercentSliderBlueprint(
        origSliderBp,
        "UI/Menu/UIMenuSharpnessSliderButton",
        2 /* MathOp_Multiply */,
        1.0005f);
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
        LogOnceOrDebug(
            g_loggedReorderSettings,
            "SettingsMenuMod: reordered SubMenuSettingsWidget (PC SETTINGS next to GAME).");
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
constexpr uint32_t kTrack_OffscreenAlphaBase = Fnv1Hash32("RuAlphaRow00");
constexpr uint32_t kTrack_DisplayFlashBase = Fnv1Hash32("RuDispFlash00");
constexpr uint32_t kTrack_DisplayAlphaBase = Fnv1Hash32("RuDispAlpha00");

struct FloatTrackCurve {
    int32_t* times = nullptr;
    float*   values = nullptr;
    int32_t  interpType = 0;
};

struct DisplayCascadeCurves {
    FloatTrackCurve flashSlots[9]{};
    FloatTrackCurve alphaSlots[9]{};
    FloatTrackCurve flashInactive{};
    FloatTrackCurve alphaInactive{};
};

INIT_ONCE g_displayCascadeCurvesOnce = INIT_ONCE_STATIC_INIT;
DisplayCascadeCurves g_displayCascadeCurves{};

BOOL CALLBACK InitDisplayCascadeCurvesOnce(PINIT_ONCE, PVOID, PVOID*) noexcept {
    auto initCurve = [](FloatTrackCurve& out,
                        int32_t interpType,
                        int32_t t0, int32_t t1, int32_t t2,
                        float v0, float v1, float v2) noexcept {
        const int32_t times[3]{t0, t1, t2};
        const float values[3]{v0, v1, v2};
        out.times = AllocFbArray(times, 3);
        out.values = AllocFbArray(values, 3);
        out.interpType = interpType;
    };

    for (size_t s = 0; s < std::size(kCascadeSlots); ++s) {
        const auto& spec = kCascadeSlots[s];
        initCurve(g_displayCascadeCurves.flashSlots[s], 1,
                  spec.startMs, spec.flashEndMs, 1000,
                  1.0f, 0.0f, 0.0f);
        if (spec.startMs <= 0) {
            initCurve(g_displayCascadeCurves.alphaSlots[s], 0,
                      0, 500, 1000,
                      1.0f, 1.0f, 1.0f);
        } else {
            initCurve(g_displayCascadeCurves.alphaSlots[s], 0,
                      0, spec.startMs, 1000,
                      0.0f, 1.0f, 1.0f);
        }
    }
    initCurve(g_displayCascadeCurves.flashInactive, 0,
              0, 500, 1000,
              0.0f, 0.0f, 0.0f);
    initCurve(g_displayCascadeCurves.alphaInactive, 0,
              0, 500, 1000,
              1.0f, 1.0f, 1.0f);
    return TRUE;
}

void ApplyDisplayRowCascadeSlotInternal(
    void* flashTrack,
    void* alphaTrack,
    bool isHiddenRow,
    size_t visibleIndex) noexcept {
    InitOnceExecuteOnce(&g_displayCascadeCurvesOnce, &InitDisplayCascadeCurvesOnce, nullptr, nullptr);

    const bool active = !isHiddenRow && visibleIndex < std::size(kCascadeSlots);
    const FloatTrackCurve& fCurve =
        active ? g_displayCascadeCurves.flashSlots[visibleIndex] : g_displayCascadeCurves.flashInactive;
    const FloatTrackCurve& aCurve =
        active ? g_displayCascadeCurves.alphaSlots[visibleIndex] : g_displayCascadeCurves.alphaInactive;

    if (flashTrack && IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(flashTrack)) &&
        fCurve.times && fCurve.values) {
        const auto trAddr = reinterpret_cast<uintptr_t>(flashTrack);
        WriteFieldSafe<int32_t*>(trAddr + 0x18, fCurve.times);
        WriteFieldSafe<int32_t>(trAddr + 0x20, fCurve.interpType);
        WriteFieldSafe<float*>(trAddr + 0x28, fCurve.values);
    }
    if (alphaTrack && IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(alphaTrack)) &&
        aCurve.times && aCurve.values) {
        const auto trAddr = reinterpret_cast<uintptr_t>(alphaTrack);
        WriteFieldSafe<int32_t*>(trAddr + 0x18, aCurve.times);
        WriteFieldSafe<int32_t>(trAddr + 0x20, aCurve.interpType);
        WriteFieldSafe<float*>(trAddr + 0x28, aCurve.values);
    }
}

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

    if (totalRows > std::size(kCascadeSlots)) {
        if (!hasTrackId(kTrack_OffscreenFlashZero)) {
            const int32_t times[1]{0};
            const float vals[1]{0.0f};
            appendFloatTrack(kTrack_OffscreenFlashZero, 0, times, vals, 1);
        }
        for (size_t i = std::size(kCascadeSlots); i < totalRows; ++i) {
            const auto alphaId = static_cast<fb::s32>(kTrack_OffscreenAlphaBase + static_cast<uint32_t>(i));
            if (!hasTrackId(alphaId)) {
                const int32_t times[1]{0};
                const float vals[1]{1.0f};
                appendFloatTrack(alphaId, 0, times, vals, 1);
            }
        }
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
            // and a dedicated Alpha = 1.0f track so rows remain independent and readable when scrolled.
            const auto alphaId = static_cast<fb::s32>(kTrack_OffscreenAlphaBase + static_cast<uint32_t>(i));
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
                alphaId,
                alphaTargetField,
                false,
            });
        }
    }
}

void AppendDynamicDisplayCascadeConnections(
    fb::DataContainer* seqEntityData,
    const std::vector<fb::DataContainer*>& orderedRows,
    const std::vector<bool>& rowHidden,
    const std::vector<size_t>& rowVisibleIdx,
    std::vector<fb::PropertyConnection>& outProps,
    std::vector<void*>& outFlashTracks,
    std::vector<void*>& outAlphaTracks) {
    outFlashTracks.assign(orderedRows.size(), nullptr);
    outAlphaTracks.assign(orderedRows.size(), nullptr);
    if (!seqEntityData || orderedRows.empty() ||
        rowHidden.size() != orderedRows.size() || rowVisibleIdx.size() != orderedRows.size()) {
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
    const size_t initialCount = tracks.size();

    for (size_t i = 0; i < orderedRows.size(); ++i) {
        fb::DataContainer* row = orderedRows[i];
        if (!row) {
            continue;
        }
        void* flashTrack = CloneDataContainer(templateFloatTrack, 0x30);
        void* alphaTrack = CloneDataContainer(templateFloatTrack, 0x30);
        if (!flashTrack || !alphaTrack) {
            continue;
        }
        const auto flashId = static_cast<fb::s32>(kTrack_DisplayFlashBase + static_cast<uint32_t>(i));
        const auto alphaId = static_cast<fb::s32>(kTrack_DisplayAlphaBase + static_cast<uint32_t>(i));
        *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(flashTrack) + 0x10) = static_cast<int32_t>(flashId);
        *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(alphaTrack) + 0x10) = static_cast<int32_t>(alphaId);
        ApplyDisplayRowCascadeSlotInternal(flashTrack, alphaTrack, rowHidden[i], rowVisibleIdx[i]);

        tracks.push_back(flashTrack);
        tracks.push_back(alphaTrack);
        outFlashTracks[i] = flashTrack;
        outAlphaTracks[i] = alphaTrack;

        const fb::s32 alphaTargetField = IsSliderWidgetRowRef(row) ? kProp_WidgetAlpha : kProp_Alpha;
        outProps.push_back(fb::PropertyConnection{
            seqEntityData,
            row,
            flashId,
            kProp_Flash,
            false,
        });
        outProps.push_back(fb::PropertyConnection{
            seqEntityData,
            row,
            alphaId,
            alphaTargetField,
            false,
        });
    }

    if (tracks.size() != initialCount) {
        if (void** newArr = AllocFbArray(tracks.data(), tracks.size())) {
            WriteFieldSafe<void**>(seqAddr + 0x30, newArr);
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
    if (!DeepCopyMathOpOperators(mathOp, clonedMath)) {
        return;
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
    if (tmpl.mathOp && !DeepCopyMathOpOperators(tmpl.mathOp, gpMath)) {
        ReleaseSRWLockShared(&g_scrollTemplateLock);
        return;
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
    SubMenuBlueprintView view{};
    if (!ReadSubMenuBlueprintView(bpAddr, view, 1, false, false)) {
        return;
    }
    const uintptr_t subMenuObj = view.subMenuObj;
    const uintptr_t buttonsLayerAddr = view.buttonsLayerAddr;
    void* const* layerElems = view.layerElems;
    const size_t elemCount = view.elemCount;
    void* const* comps = view.comps;
    const size_t compCount = view.compCount;
    const fb::PropertyConnection* origProps = view.origProps;
    const size_t propCount = view.propCount;
    const fb::LinkConnection* origLinks = view.origLinks;
    const size_t linkCount = view.linkCount;
    const EventConnection* origEvents = view.origEvents;
    const size_t eventCount = view.eventCount;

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

    struct GameplaySelectorSpec {
        CustomSelectorKind kind;
        const char* instName;
        const char* labelSid;
        const char* helpSid;
    };
    static constexpr GameplaySelectorSpec kGameplaySelectors[4] = {
        {CustomSelectorKind::ImpulseTriggers,     "ru_impulse_triggers",      "ID_RU_IMPULSE_TRIGGERS", "ID_RU_IMPULSE_TRIGGERS_HELP"},
        {CustomSelectorKind::SkipIntro,           "ru_skip_intro",            "ID_RU_SKIP_INTRO",       "ID_RU_SKIP_INTRO_HELP"},
        {CustomSelectorKind::SinglePlayerPause,   "ru_single_player_pause",   "ID_RU_SP_PAUSE",         "ID_RU_SP_PAUSE_HELP"},
        {CustomSelectorKind::DiscordRichPresence, "ru_discord_rich_presence", "ID_RU_DISCORD_RP",       "ID_RU_DISCORD_RP_HELP"},
    };
    void* selectorRefs[4]{};
    void* selectorIfaces[4]{};
    for (size_t i = 0; i < 4; ++i) {
        selectorRefs[i] = CloneWidgetRef(templateSelectorRef, kGameplaySelectors[i].instName);
        selectorIfaces[i] = CreateSelectorListInterfaceData(
            tmplListIface,
            fallbackIfaceFlags,
            kGameplaySelectors[i].labelSid,
            kGameplaySelectors[i].helpSid);
        if (!selectorRefs[i] || !selectorIfaces[i]) {
            return;
        }
    }

    void* stickDzRef   = nullptr;
    void* stickDzIface = nullptr;
    void* stickDzBp    = g_latestStickDeadzoneSliderBp.load(std::memory_order_acquire);
    if (stickDzBp != nullptr &&
        g_hasTemplateSliderIfaceSnapshot.load(std::memory_order_acquire) &&
        g_hasTemplateSliderWidgetRefSnapshot.load(std::memory_order_acquire)) {
        stickDzRef = CloneWidgetRef(g_templateSliderWidgetRefBytes, "ru_stick_deadzone", stickDzBp);
        stickDzIface = CreateSliderInterfaceData(
            g_templateSliderIfaceBytes,
            "ID_RU_STICK_DEADZONE",
            "ID_RU_STICK_DEADZONE_HELP",
            StickDeadzoneToSliderNorm(Config::Get().stickDeadzone));
        if (stickDzRef && stickDzIface) {
            // Match Gameplay row horizontal alignment cleanly.
            float templateOffsetX = 0.0f;
            if (mem::IsMemoryReadable(reinterpret_cast<uintptr_t>(templateSelectorRef) + 0x134, sizeof(float))) {
                std::memcpy(&templateOffsetX, reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(templateSelectorRef) + 0x134), sizeof(float));
                WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(stickDzRef) + 0x134, templateOffsetX);
            }
        } else {
            stickDzRef   = nullptr;
            stickDzIface = nullptr;
        }
    }

    AcquireSRWLockExclusive(&g_uiLock);
    for (size_t i = 0; i < 4; ++i) {
        g_selectorIfaceDataPtrs[static_cast<size_t>(kGameplaySelectors[i].kind)] = selectorIfaces[i];
    }
    ReleaseSRWLockExclusive(&g_uiLock);
    if (stickDzIface) {
        g_stickDeadzoneIfaceData.store(stickDzIface, std::memory_order_release);
    }

    void* impulseRef   = selectorRefs[0];
    void* impulseIface = selectorIfaces[0];
    void* skipIntroRef = selectorRefs[1];
    void* skipIntroIface = selectorIfaces[1];
    void* spPauseRef   = selectorRefs[2];
    void* spPauseIface = selectorIfaces[2];
    void* discordRpRef = selectorRefs[3];
    void* discordRpIface = selectorIfaces[3];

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

    LogOnceOrDebug(
        g_loggedAddGameRows,
        "SettingsMenuMod: added RU Gameplay rows to GAME settings (%zu rows).",
        menuItemLinks.size());
}

// ============================================================================
// 3. Patch PC SETTINGS (UI/Menu/Settings/SubMenuSettingsDisplayWidget)
// ============================================================================

void PatchSubMenuSettingsDisplayWidget(uintptr_t bpAddr) {
    SubMenuBlueprintView view{};
    if (!ReadSubMenuBlueprintView(bpAddr, view, 2, true, true)) {
        return;
    }
    const uintptr_t subMenuObj = view.subMenuObj;
    const uintptr_t buttonsLayerAddr = view.buttonsLayerAddr;
    void* const* layerElems = view.layerElems;
    const size_t elemCount = view.elemCount;
    void* const* comps = view.comps;
    const size_t compCount = view.compCount;
    const fb::PropertyConnection* origProps = view.origProps;
    const size_t propCount = view.propCount;
    const fb::LinkConnection* origLinks = view.origLinks;
    const size_t linkCount = view.linkCount;
    const EventConnection* origEvents = view.origEvents;
    const size_t eventCount = view.eventCount;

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
    const void* gammaOldFloatEnt      = nullptr;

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
        } else if (templateSliderIface && pc.target == templateSliderIface && pc.sourceFieldId == kProp_Value) {
            gammaOldFloatEnt = pc.source;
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
    void* resScaleIface = CreateSliderInterfaceData(
        templateSliderIface,
        "ID_RU_RESOLUTION_SCALE",
        "ID_RU_RESOLUTION_SCALE_HELP",
        ScalePercentToNormalized(GetEffectiveRenderScalePercent(Config::Get())));

    void* clonedSharpnessBp = BuildSharpnessSliderBlueprint(reinterpret_cast<const void*>(origSliderBp));
    void* sharpnessRef = CloneWidgetRef(rowGamma, "ru_sharpness", clonedSharpnessBp);
    void* sharpnessIface = CreateSliderInterfaceData(
        templateSliderIface,
        "ID_RU_SHARPNESS",
        "ID_RU_SHARPNESS_HELP",
        SharpnessToSliderNorm(Config::Get().upscalerSharpness));

    void* upscalerPresetRef = CloneWidgetRef(rowShadowLevel, "ru_upscaler_preset");
    void* upscalerPresetIface = CreateSelectorListInterfaceData(
        templateListIface, 0x0A000000U, "ID_RU_UPSCALER_PRESET", "ID_RU_UPSCALER_PRESET_HELP");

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
        !upscalerPresetRef || !upscalerPresetIface ||
        !resScaleRef || !resScaleIface || !presetRef || !presetIface || !aaRef || !aaIface ||
        !sharpnessRef || !sharpnessIface || !tonemapRef || !tonemapIface) {
        return;
    }

    AcquireSRWLockExclusive(&g_uiLock);
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::WindowMode)]      = windowModeIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::VSync)]           = vsyncIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::LimitFps)]        = fpsIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AntiLag2)]        = antiLag2Iface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::NvidiaReflex)]    = nvidiaReflexIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::UpscalerPreset)]  = upscalerPresetIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::GraphicsPreset)]  = presetIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::AntiAliasing)]    = aaIface;
    g_selectorIfaceDataPtrs[static_cast<size_t>(CustomSelectorKind::Tonemapper)]      = tonemapIface;
    ReleaseSRWLockExclusive(&g_uiLock);
    g_resScaleIfaceData.store(resScaleIface, std::memory_order_release);
    g_sharpnessIfaceData.store(sharpnessIface, std::memory_order_release);

    SyncStagedStateFromLiveConfig();

    std::vector<void*> addedElemRefs{
        vsyncRef, fpsRef, upscalerPresetRef, resScaleRef, presetRef, aaRef, sharpnessRef, tonemapRef};
    std::vector<void*> addedComps{
        windowModeIface, vsyncIface, fpsIface, upscalerPresetIface,
        resScaleIface, presetIface, aaIface, sharpnessIface, tonemapIface};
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
        if (pc.source == rowGamma || pc.target == rowGamma ||
            pc.source == templateSliderIface || pc.target == templateSliderIface ||
            (gammaOldFloatEnt && (pc.source == gammaOldFloatEnt || pc.target == gammaOldFloatEnt))) {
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
        // Disconnect vanilla full_screen OnOff/FullscreenEnabled and gamma_correction
        // slider/profile option entities so unused vanilla plumbing does not react to
        // Revert / RestoreDefault (e.g. forcing FullscreenEnabled = 1 over Borderless).
        if ((fullScreenOldIface &&
             (origEvents[i].source == fullScreenOldIface || origEvents[i].target == fullScreenOldIface)) ||
            (fullScreenOldBoolEnt &&
             (origEvents[i].source == fullScreenOldBoolEnt || origEvents[i].target == fullScreenOldBoolEnt)) ||
            origEvents[i].source == templateSliderIface || origEvents[i].target == templateSliderIface ||
            (gammaOldFloatEnt &&
             (origEvents[i].source == gammaOldFloatEnt || origEvents[i].target == gammaOldFloatEnt))) {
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
        if (origLinks[i].source == rowGamma || origLinks[i].target == rowGamma) {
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
             std::pair{upscalerPresetRef, upscalerPresetIface},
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

    auto wireSliderRow = [&](void* rowRef, void* sliderIface) {
        wireNewRowScrollOffset(rowRef);
        nonMenuLinks.push_back(fb::LinkConnection{
            static_cast<fb::DataContainer*>(rowRef),
            static_cast<fb::DataContainer*>(sliderIface),
            kLink_Interface,
            0,
        });
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(sliderIface),
            menuModBool,
            EventSpec{kEvent_SliderIncrease},
            EventSpec{kEvent_SetTrue},
            kEventTargetClient,
        });
        newEvents.push_back(EventConnection{
            static_cast<fb::DataContainer*>(sliderIface),
            menuModBool,
            EventSpec{kEvent_SliderDecrease},
            EventSpec{kEvent_SetTrue},
            kEventTargetClient,
        });
    };
    wireSliderRow(resScaleRef, resScaleIface);
    wireSliderRow(sharpnessRef, sharpnessIface);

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
        static_cast<fb::DataContainer*>(presetRef),          // 6. Graphics Preset
        static_cast<fb::DataContainer*>(aaRef),              // 7. Anti-Aliasing
        static_cast<fb::DataContainer*>(upscalerPresetRef),  // 8. Upscaler Quality
        static_cast<fb::DataContainer*>(resScaleRef),        // 9. Resolution Scale
        static_cast<fb::DataContainer*>(sharpnessRef),       // 10. Sharpness
        rowTexQuality,                                       // 11. Texture Quality
        rowMeshQuality,                                      // 12. Mesh Quality
        rowShadowLevel,                                      // 13. Lighting Quality
        rowHeadlights,                                       // 14. Headlight Shadows
        rowReflection,                                       // 15. Reflection Quality
        rowEffects,                                          // 16. Effects Quality
        rowTerrainQuality,                                   // 17. Terrain Quality
        rowUndergrowthQuality,                               // 18. Undergrowth Quality
        rowAmbientOcc,                                       // 19. Ambient Occlusion
        rowMotionBlur,                                       // 20. Motion Blur
        static_cast<fb::DataContainer*>(tonemapRef),         // 21. Tonemapper
        rowReset,                                            // 22. Reset to Default
    };

    std::vector<fb::LinkConnection> finalLinks;
    finalLinks.reserve(std::size(desiredRows) + nonMenuLinks.size());
    std::vector<fb::DataContainer*> orderedDisplayRows;
    std::vector<bool> displayRowHidden;
    std::vector<size_t> displayRowVisibleIdx;
    orderedDisplayRows.reserve(std::size(desiredRows));
    displayRowHidden.reserve(std::size(desiredRows));
    displayRowVisibleIdx.reserve(std::size(desiredRows));
    const Config initCfg = Config::Get();
    const bool showUpscalerPreset = IsFidelityFxTemporalUpscaler(initCfg.antiAliasing);
    const bool showResScale = !showUpscalerPreset;
    const bool showSharpness =
        IsSharpnessApplicable(initCfg.antiAliasing, initCfg.resolutionScale);
    size_t visibleIdx = 0;
    for (fb::DataContainer* row : desiredRows) {
        if (!row) {
            continue;
        }
        const bool isHiddenRow =
            (!showUpscalerPreset && row == static_cast<fb::DataContainer*>(upscalerPresetRef)) ||
            (!showResScale && row == static_cast<fb::DataContainer*>(resScaleRef)) ||
            (!showSharpness && row == static_cast<fb::DataContainer*>(sharpnessRef));
        const size_t rowVisIdx = isHiddenRow ? visibleIdx : visibleIdx++;
        const float offsetY = 4.0f + 72.0f * static_cast<float>(rowVisIdx);
        WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(row) + 0x138, offsetY);
        orderedDisplayRows.push_back(row);
        displayRowHidden.push_back(isHiddenRow);
        displayRowVisibleIdx.push_back(rowVisIdx);
        finalLinks.push_back(fb::LinkConnection{
            reinterpret_cast<fb::DataContainer*>(subMenuObj),
            row,
            kLink_MenuItems,
            0,
        });
    }
    finalLinks.insert(finalLinks.end(), nonMenuLinks.begin(), nonMenuLinks.end());

    std::vector<void*> cascadeFlashTracks;
    std::vector<void*> cascadeAlphaTracks;
    AppendDynamicDisplayCascadeConnections(
        seqEntityData,
        orderedDisplayRows,
        displayRowHidden,
        displayRowVisibleIdx,
        newProps,
        cascadeFlashTracks,
        cascadeAlphaTracks);

    g_displaySubMenuData.store(reinterpret_cast<const void*>(subMenuObj), std::memory_order_release);
    g_upscalerPresetRowRef.store(upscalerPresetRef, std::memory_order_release);
    g_resScaleRowRef.store(resScaleRef, std::memory_order_release);
    g_sharpnessRowRef.store(sharpnessRef, std::memory_order_release);
    AcquireSRWLockExclusive(&g_uiLock);
    g_displayOrderedRowRefs.fill(nullptr);
    g_displayCascadeFlashTracks.fill(nullptr);
    g_displayCascadeAlphaTracks.fill(nullptr);
    const size_t copyRowCount = std::min(orderedDisplayRows.size(), kMaxDisplayMenuRows);
    for (size_t i = 0; i < copyRowCount; ++i) {
        g_displayOrderedRowRefs[i] = orderedDisplayRows[i];
        g_displayCascadeFlashTracks[i] = cascadeFlashTracks[i];
        g_displayCascadeAlphaTracks[i] = cascadeAlphaTracks[i];
    }
    g_displayOrderedRowCount = copyRowCount;
    ReleaseSRWLockExclusive(&g_uiLock);

    // Keep TopArrow & BottomArrow (the last 2 bitmap elements in Buttons.Elements) on top at the end
    std::vector<void*> newElems;
    newElems.reserve(elemCount + addedElemRefs.size());
    const size_t insertBeforeArrows = (elemCount >= 2) ? (elemCount - 2) : elemCount;
    for (size_t i = 0; i < insertBeforeArrows; ++i) {
        if (layerElems[i] == rowGamma) {
            continue;
        }
        newElems.push_back(layerElems[i]);
    }
    newElems.insert(newElems.end(), addedElemRefs.begin(), addedElemRefs.end());
    for (size_t i = insertBeforeArrows; i < elemCount; ++i) {
        newElems.push_back(layerElems[i]);
    }

    std::vector<void*> newComps;
    newComps.reserve(compCount + addedComps.size());
    for (size_t i = 0; i < compCount; ++i) {
        if (comps[i] == templateSliderIface ||
            (gammaOldFloatEnt && comps[i] == gammaOldFloatEnt)) {
            continue;
        }
        newComps.push_back(comps[i]);
    }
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

    LogOnceOrDebug(
        g_loggedRebuildPc,
        "SettingsMenuMod: rebuilt PC SETTINGS with %zu ordered rows.",
        visibleIdx);
}

// ============================================================================
// 3b. Patch AUDIO Settings (UI/Menu/Settings/SubMenuSettingsAudioWidget)
// ============================================================================

void PatchSubMenuSettingsAudioWidget(uintptr_t bpAddr) {
    SubMenuBlueprintView view{};
    if (!ReadSubMenuBlueprintView(bpAddr, view, 1, false, false)) {
        return;
    }
    const uintptr_t subMenuObj = view.subMenuObj;
    const uintptr_t buttonsLayerAddr = view.buttonsLayerAddr;
    void* const* layerElems = view.layerElems;
    const size_t elemCount = view.elemCount;
    void* const* comps = view.comps;
    const size_t compCount = view.compCount;
    const fb::PropertyConnection* origProps = view.origProps;
    const size_t propCount = view.propCount;
    const fb::LinkConnection* origLinks = view.origLinks;
    const size_t linkCount = view.linkCount;
    const EventConnection* origEvents = view.origEvents;
    const size_t eventCount = view.eventCount;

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
    void* masterVolIface = CreateSliderInterfaceData(
        musicSliderIface,
        "ID_MENU_CONTENT_AUDIO_MASTERVOL",
        "ID_MENU_CONTENT_AUDIO_MASTERVOL_HELPTEXT",
        MasterVolumeToSliderNorm(liveCfg.masterVolume));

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

    LogOnceOrDebug(
        g_loggedRebuildAudio,
        "SettingsMenuMod: rebuilt AUDIO settings with Master Volume & Speakers (%zu Win32 rows).",
        visibleIdx);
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

    // Patch Display first so g_templateListIfaceBytes is populated before Gameplay.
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

} // namespace

void EnsureBlueprintPatchedOnce(uintptr_t bpAddr) {
    if (!IsPlausibleUserPtr(bpAddr)) {
        return;
    }
    const char* name = nullptr;
    if (!SafeReadCStr(bpAddr + 0x10, name) || !IsSettingsMenuTargetName(name)) {
        return;
    }

    if (MatchSuffixIgnoreCase(name, "UI/Menu/Settings/Manual/SubMenuManualGettingStartedWidget")) {
        CacheGettingStartedBlueprint(reinterpret_cast<void*>(bpAddr));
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

void ApplyDisplayRowCascadeSlotSeh(
    void* flashTrack,
    void* alphaTrack,
    bool isHiddenRow,
    size_t visibleIndex) noexcept {
    ApplyDisplayRowCascadeSlotInternal(flashTrack, alphaTrack, isHiddenRow, visibleIndex);
}


} // namespace ru::ui::detail
