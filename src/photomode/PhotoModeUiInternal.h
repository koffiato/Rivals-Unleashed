// SPDX-License-Identifier: MIT
#pragma once

#include "photomode/PhotoModeUI.h"

#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ru::photomode::ui_detail {

// Verified Frostbite DataContainer Vtable Fallbacks (also resolved dynamically via BlueprintPatcher)
constexpr uintptr_t kVtableUIWidgetBlueprint        = 0x1414AB278ULL;
constexpr uintptr_t kVtableUIScreenRenderEntityData = 0x1414AB838ULL;
constexpr uintptr_t kVtableRaceUIScreenData         = 0x1415D2090ULL;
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
constexpr uintptr_t kVtableUIElementFontStyle       = 0x1414AB3C0ULL;
constexpr uintptr_t kVtableUIElementFontDefinition  = 0x1414AB3B0ULL;
constexpr uintptr_t kVtableUIElementTextFilterGlow  = 0x1414AB3A0ULL;
constexpr uintptr_t kVtableUIElementTextFilterShadow= 0x1414AB390ULL;
constexpr uintptr_t kVtableUIElementTextFilterBlur  = 0x1414AB380ULL;
constexpr uintptr_t kVtableUIElementTextFilterBase  = 0x1414AB370ULL;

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
constexpr RgbColor kColorWhite      = {1.00f, 1.00f, 1.00f};
constexpr RgbColor kColorIceFrost   = {0.80f, 0.90f, 1.00f};
constexpr RgbColor kColorRedChan    = {1.00f, 0.00f, 0.00f};
constexpr RgbColor kColorGreenChan  = {0.00f, 1.00f, 0.00f};
constexpr RgbColor kColorBlueChan   = {0.00f, 0.00f, 1.00f};
constexpr RgbColor kColorGoldSp     = {1.00f, 0.863f, 0.251f};
constexpr RgbColor kColorSoftWhite  = {0.94f, 0.96f, 0.98f};
constexpr RgbColor kColorLevelLock  = {0.72f, 0.96f, 0.84f};
constexpr RgbColor kColorBlack      = {0.00f, 0.00f, 0.00f};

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
constexpr float kMarginX                = 192.0f;
constexpr float kProfileRightMarginX    = 166.0f;
constexpr float kCompassFocalPitch      = 46.0f;
constexpr float kCompassAperturePitch   = 56.0f;
constexpr float kCompassTopY            = 56.0f;
constexpr float kCompassSpineY          = 100.0f;

constexpr float kListX            = 166.0f;
constexpr float kListW            = 778.0f;
constexpr float kListRowH         = 64.0f;
constexpr float kListRowPitch     = 72.0f;
constexpr float kListFirstRowY    = 200.0f;
constexpr float kListLabelX       = kListX + 24.0f;
constexpr float kListLabelW       = 430.0f;
constexpr float kListValueW       = 224.0f;
constexpr float kListValueX       = kListX + kListW - 40.0f - kListValueW;
constexpr float kListLeftArrowX   = kListX + kListW - 264.0f - 24.0f;
constexpr float kListRightArrowX  = kListX + kListW - 16.0f - 24.0f;
constexpr float kListSliderValX   = kListRightArrowX + 32.0f;
constexpr float kListSliderValW   = 144.0f;
constexpr float kNineSliceBleed   = 7.0f;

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
// Shared Low-Level SEH & Persistent Arena Helpers
// ============================================================================

using ru::seh::SafeReadPtr;
using ru::seh::SafeReadI32;
using ru::seh::SafeReadU8;
using ru::seh::SafeReadCStr;
using ru::seh::SafeWriteU8;
using ru::seh::WriteFieldSafe;
using ru::seh::IsPlausibleUserPtr;

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept;
bool ContainsIgnoreCase(const char* haystack, const char* needle) noexcept;
void* AllocPermanentAligned(size_t size, size_t alignment = 16) noexcept;
void PinDataContainerRefCount(void* obj) noexcept;
const char* GetEmptyFbCString() noexcept;
void* CloneDataContainer(const void* src, size_t byteSize) noexcept;
void* GetEmptyFbArray() noexcept;

template <typename T>
T* AllocFbArray(const T* items, size_t count) noexcept {
    if (count == 0 || items == nullptr) {
        return static_cast<T*>(GetEmptyFbArray());
    }
    const size_t totalBytes = 16 + count * sizeof(T);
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
// Persistent Arena & Element Slot Registry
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
    uint8_t            fontTier = 0;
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

struct PhotoModeUiLayout {
    bool  built                 = false;
    bool  hasMenuTextures       = false;
    bool  hasEasyDriveTextures  = false;
    bool  has360ButtonIcons     = false;
    bool  hasPcButtonIcons      = false;
    void* rootBlueprint         = nullptr;
    void* rootWidgetData        = nullptr;

    int letterBox      = -1;
    int gridLines[4]   = {-1, -1, -1, -1};
    int headerFade     = -1;
    int footerFade     = -1;
    int drawerLeftFade = -1;

    int headerRule     = -1;
    int headerRuleFall = -1;
    int headerTitle    = -1;
    int headerLbBg     = -1;
    int headerLbText   = -1;
    int headerLbIcon   = -1;
    int headerTabPips[static_cast<size_t>(PhotoModeTab::Count)] = {-1, -1, -1};
    int headerTabHi    = -1;
    int headerRbBg     = -1;
    int headerRbText   = -1;
    int headerRbIcon   = -1;

    int compassBackdrop      = -1;
    int compassTopRule       = -1;
    int compassBotRule       = -1;
    int compassSpine         = -1;
    int compassFocalFlash    = -1;
    int compassApertureFlash = -1;
    int compassIrisBar       = -1;
    int compassIrisLeftCap   = -1;
    int compassIrisRightCap  = -1;
    int compassFocalUnit     = -1;
    int compassFocalGlow     = -1;
    int compassFocalNeedle   = -1;
    int compassPrimeTicks[PhotoModeUiViewModel::kPrimeCount]{};
    int compassPrimeLabels[PhotoModeUiViewModel::kPrimeCount]{};
    int compassApertureUnit   = -1;
    int compassApertureGlow   = -1;
    int compassApertureNeedle = -1;
    int compassApertureTicks[kApertureCount]{};
    int compassApertureLabels[kApertureCount]{};
    int compassFocusText      = -1;
    int compassEvText         = -1;

    int statusModeText  = -1;
    int statusStateText = -1;

    int reticleCorners[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    int reticleCenterDot  = -1;
    int horizonRef[2]     = {-1, -1};
    int horizonBars[2]    = {-1, -1};

    RivalsChromaticPanelSlots drawerSel{};
    int drawerSelFlash          = -1;
    int drawerSelLabel          = -1;
    int drawerSelLeftArrow      = -1;
    int drawerSelRightArrow     = -1;
    int drawerSelSliderTrack    = -1;
    int drawerSelSliderFill     = -1;
    int drawerSelSliderZeroTick = -1;
    int drawerSelSliderVal      = -1;
    int drawerScrollUp          = -1;
    int drawerScrollDown        = -1;
    struct DrawerRowSlots {
        int label    = -1;
        int value    = -1;
        int lockIcon = -1;
    };
    DrawerRowSlots drawerRows[PhotoModeUiViewModel::kMaxVisibleRows]{};

    static constexpr int kPromptCount = 8;
    int footerRule     = -1;
    int footerRuleFall = -1;
    int promptKeyBg[kPromptCount]{};
    int promptKeyText[kPromptCount]{};
    int promptKeyIcon[kPromptCount]{};
    int promptLabelText[kPromptCount]{};

    int toastBg        = -1;
    int toastTopShadow = -1;
    int toastBotShadow = -1;
    int toastTopLine   = -1;
    int toastBotLine   = -1;
    int toastFlash     = -1;
    int toastText      = -1;

    int shutterFlash   = -1;
};

extern uint8_t*  g_elementArena;
extern uintptr_t g_arenaBegin;
extern uintptr_t g_arenaEnd;
extern std::array<UiElementSlot, kMaxUiSlots> g_slots;
extern std::atomic<size_t> g_slotCount;
extern std::atomic<int32_t> g_activeHookCalls;
void LockScreenState() noexcept;
void UnlockScreenState() noexcept;
extern PhotoModeUiLayout g_layout;

extern std::atomic<bool>        g_shuttingDown;
extern std::atomic<bool>        g_currentHudIsCop;
extern std::atomic<const void*> g_photoModeScreenDataPersistent;
extern std::atomic<const void*> g_racerHudScreenData;
extern std::atomic<const void*> g_copHudScreenData;
extern std::atomic<void*>       g_persistentPhotoEntity;
extern std::atomic<bool>        g_persistentScreenReady;
extern std::atomic<bool>        g_hasFullHarvestedResources;

// PhotoModeUiBuilder.cpp
bool EnsureElementArenaAllocated() noexcept;
void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName);

} // namespace ru::photomode::ui_detail
