// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "core/Logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ru::ui::detail {
namespace {

std::atomic<void*> g_cachedGettingStartedBp{nullptr};
std::atomic<bool> g_loggedAddExtrasBtn{false};
std::atomic<bool> g_loggedWireExtrasPage{false};
std::atomic<bool> g_loggedPatchXboxL3{false};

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

void* CloneButtonInterfaceWithInfo(const void* templateBtn, const char* titleSid, const char* bodySid) noexcept {
    void* btn = CloneDataContainer(templateBtn, 0x50);
    if (!btn) {
        return nullptr;
    }
    const auto bAddr = reinterpret_cast<uintptr_t>(btn);
    *reinterpret_cast<const char**>(bAddr + 0x18) = titleSid;
    *reinterpret_cast<uint8_t*>(bAddr + 0x38) = 1; // Included
    *reinterpret_cast<uint8_t*>(bAddr + 0x39) = 1; // Visible (always visible offline & online)
    *reinterpret_cast<uint8_t*>(bAddr + 0x3A) = 1; // Selectable
    *reinterpret_cast<uint8_t*>(bAddr + 0x3B) = 0; // Locked
    *reinterpret_cast<uint8_t*>(bAddr + 0x3C) = 0; // New
    *reinterpret_cast<const char**>(bAddr + 0x40) = bodySid;
    return btn;
}

void* BuildRivalsUnleashedEasterEggBlueprint(const void* gettingStartedBp) {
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
        clonedBtns[i] = CloneButtonInterfaceWithInfo(origBtns[i], kChapters[i].titleSid, kChapters[i].bodySid);
        if (!clonedBtns[i]) {
            return nullptr;
        }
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

// Gamepad Configuration Diagram (UI/Menu/Settings/SubMenuSettingsXBOX360Widget)
// Shipped XBOX360Widget authors OBJ[12] ("L3") with UIElementEntityData::Color.Alpha
// (+0x60) = 0.0f so vanilla "None" is invisible, and XBOX360Controller.dds has no
// baked dotted leader line for L3. We:
//   1. Show L3 by setting Color.Alpha (+0x60) = 1.0f when enablePhotoMode is enabled
//      (0.0f when disabled), copy R3's FrontEndControllers 30pt FontStyle (+0x100) onto L3,
//      and rewrite L3 String (+0x120) -> ID_RU_CTRL_PAD_L3.
//   2. Synthesize 23 permanent RaceUIElementFillEntityData dots (1 center stick marker
//      5x5 + 15 diagonal 45-deg dots + 7 horizontal dots, matching R3's exact 3x3 / 9px
//      pitch in 800x500 widget coords) into OBJ[18] UIElementLayerEntityData::Elements.
//      UIElementColor::evaluate (0x140390A80) reads m_data + 0x60 live every frame, so
//      toggling Color.Alpha live shows/hides the entire L3 leader.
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
        *reinterpret_cast<float*>(dAddr + 0x60ULL)       = dotAlpha;               // Color.Alpha (live-read)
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

} // namespace

void CacheGettingStartedBlueprint(void* bp) noexcept {
    g_cachedGettingStartedBp.store(bp, std::memory_order_release);
}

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

    void* unleashedBtn = CloneButtonInterfaceWithInfo(creditsBtn, "ID_RU_EXTRAS_BTN", "ID_RU_EXTRAS_BTN_HELP");
    if (!unleashedBtn) {
        return;
    }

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

    LogOnceOrDebug(g_loggedAddExtrasBtn, "SettingsMenuMod: added RIVALS UNLEASHED button to EXTRAS.");
}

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

    // Ensure child SubMenuExtraWidget is patched first so its OutputLinks has kLink_RivalsUnleashed.
    uintptr_t extrasChildBp = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(extrasRef) + 0x18, extrasChildBp) && IsPlausibleUserPtr(extrasChildBp)) {
        EnsureBlueprintPatchedOnce(extrasChildBp);
    }

    // Always resolve SubMenuManualGettingStartedWidget fresh from manualRef inside the active compartment first.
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

    LogOnceOrDebug(
        g_loggedWireExtrasPage,
        "SettingsMenuMod: wired RIVALS UNLEASHED 4-chapter page into SubMenuExtraContainerWidget.");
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
        LogOnceOrDebug(
            g_loggedPatchXboxL3,
            "SettingsMenuMod: patched SubMenuSettingsXBOX360Widget L3 callout "
            "(L3=0x%llX, L3Alpha=%.1f, dots=%s).",
            static_cast<unsigned long long>(l3Elem),
            l3Active ? 1.0f : 0.0f,
            dotsInjected ? "injected(23)" : "reused");
    }
}

} // namespace ru::ui::detail
