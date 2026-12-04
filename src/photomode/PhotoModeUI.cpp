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
constexpr uintptr_t kVtableRaceUIHThreeSliceData    = 0x1415C4D88ULL; // sizeof == 0x130 (MenuOverlayBaseWidget HeaderSection/HeaderEnd)
constexpr uintptr_t kVtableRaceUINineSliceData      = 0x1415C4DF8ULL; // sizeof == 0x190 (UIMenuButtonBackground / ButtonText 9-slice)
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

// Frostbite UIElementBlendType
constexpr int32_t kBlendAlpha    = 1;
constexpr int32_t kBlendAdditive = 2;

// Frostbite UITextureOrientation (verified from fb_enums)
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

// Vanilla NFS Rivals Monochrome Frosted-Glass Palette (verified from MAP / PC SETTINGS / HUD)
constexpr RgbColor kColorWhite      = {1.00f, 1.00f, 1.00f}; // Pure crisp white (titles, outlines, active text, arrows, sliders)
constexpr RgbColor kColorSoftWhite  = {0.92f, 0.94f, 0.96f}; // Dimmed unselected row labels, inactive prime numerals, prompts
constexpr RgbColor kColorDisabled   = {0.72f, 0.75f, 0.79f}; // Disabled/locked rows
constexpr RgbColor kColorGlassDark  = {0.03f, 0.04f, 0.05f}; // Smoked translucent dark frosted glass panels & edge scrims
constexpr RgbColor kColorShadowDark = {0.00f, 0.00f, 0.00f}; // Ambient drop shadow tint for frontend_shadow_*
constexpr RgbColor kColorBadgeDark  = {0.06f, 0.07f, 0.09f}; // Dark glyph text inside crisp white PC keycap pills
constexpr RgbColor kColorOnlinePill = {0.95f, 0.78f, 0.34f}; // Subtle warm gold accent for MULTIPLAYER status badge

constexpr const char* kPrimeLabels[PhotoModeUiViewModel::kPrimeCount] = {
    "14", "18", "24", "28", "35", "50", "55", "85", "105", "135", "200",
};

constexpr const char* kTabDisplayNames[static_cast<size_t>(PhotoModeTab::Count)] = {
    "CAMERA",
    "COLOR",
    "WORLD & CAR",
};

// Left Drawer & Top Prime Layout Constants (1920x1080 exact full-viewport coordinates, LayoutWithSafeZone=false)
constexpr float kPrimeCellPitch   = 60.0f;
constexpr float kDrawerX          = 96.0f;  // ~64px in 720p (v1 left placement!)
constexpr float kDrawerY          = 176.0f; // cleanly below vanilla HeaderSection rule (y ~ 152px)
constexpr float kDrawerW          = 664.0f; // ~443px in 720p (leaves right ~60% open for framing the car!)
constexpr float kDrawerPadY       = 16.0f;
constexpr float kDrawerRowH       = 54.0f;
constexpr float kDrawerRowPitch   = 60.0f;
constexpr float kDrawerFirstRowY  = kDrawerY + kDrawerPadY;
constexpr float kSliderTrackX     = 494.0f;
constexpr float kSliderTrackW     = 232.0f;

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
    uint8_t            fontTier = 0; // 0 = small (16pt), 1 = row (24-26pt), 2 = heading (26-32pt), 3 = title (40-45pt)
    bool               lastVisible = true;
    float              lastOffsetX = 0.0f;
    float              lastOffsetY = 0.0f;
    float              lastSizeX = 0.0f;
    float              lastSizeY = 0.0f;
    float              lastAnchorX = 0.0f;
    float              lastAnchorY = 0.0f;
    float              lastPosOffX = 0.0f;
    float              lastPosOffY = 0.0f;
    RgbColor           lastTint = kColorWhite;
    float              lastAlpha = 1.0f;
    char               nameBuf[32]{};
    char               textBuf[128]{};
};

// Reusable vanilla NFS Rivals 3-layer NineSlice panel (shadow + glass fill + crisp 1px white outline)
// Uses exact shipped MenuTextureMapping assets (frontend_shadow_*, frontend_fill_*, frontend_line_*)
struct RivalsPanelSlots {
    int shadow = -1;
    int bg     = -1;
    int line   = -1;
};

constexpr size_t kMaxUiSlots     = 256;
constexpr size_t kArenaStride    = 0x1A0; // >= sizeof(RaceUIElementNineSliceEntityData) (0x190), 16B aligned
constexpr size_t kArenaTotalSize = kMaxUiSlots * kArenaStride;

uint8_t*  g_elementArena = nullptr;
uintptr_t g_arenaBegin   = 0;
uintptr_t g_arenaEnd     = 0;

std::array<UiElementSlot, kMaxUiSlots> g_slots{};
size_t g_slotCount = 0;

// Structured indices into g_slots for all 5 native Frostbite layers
struct PhotoModeUiLayout {
    bool  built               = false;
    bool  hasMenuTextures     = false;
    bool  has360ButtonIcons   = false;
    bool  hasPcButtonIcons    = false;
    void* rootBlueprint       = nullptr;
    void* rootWidgetData      = nullptr;

    // Layer 1: Composition Guides
    int letterBox    = -1;
    int gridLines[4] = {-1, -1, -1, -1}; // V1, V2, H1, H2

    // Layer 2: Top Header Bar (Vanilla HeaderSection/HeaderEnd), Top-Center Prime Zoom Bar & Reticle
    int headerScrim     = -1;
    int headerRule      = -1; // RaceUIElementHorizontalThreeSliceEntityData ("HeaderSection" + "HeaderEnd")
    int headerRuleFall  = -1; // 1px hairline fallback if MenuTextureMapping absent
    int headerTitle     = -1; // "PHOTO MODE"
    int headerLbBg      = -1; // NineSlice white keycap pill (PC)
    int headerLbText    = -1; // "[" or "LB"
    int headerLbIcon    = -1; // 360 LB icon ("ID_CONTROL_ID_BUTTON_LEFT_1")
    int headerTabPips[static_cast<size_t>(PhotoModeTab::Count)] = {-1, -1, -1}; // "TabSquare" / "TabBox"
    int headerRbBg      = -1; // NineSlice white keycap pill (PC)
    int headerRbText    = -1; // "]" or "RB"
    int headerRbIcon    = -1; // 360 RB icon ("ID_CONTROL_ID_BUTTON_RIGHT_1")
    int headerTabLabel  = -1; // Active tab name ("CAMERA" / "COLOR" / "WORLD & CAR")

    RivalsPanelSlots primeBar{};
    int primeSelBg   = -1; // Sliding frosted white NineSlice highlight
    int primeSelLine = -1; // Sliding crisp white 1px NineSlice outline
    int primeTicks[PhotoModeUiViewModel::kPrimeCount]{};
    int primeLabels[PhotoModeUiViewModel::kPrimeCount]{};
    int telemetryText = -1; // Centered live optical telemetry directly underneath Prime Bar

    int statusBadgeBg   = -1;
    int statusBadgeLine = -1;
    int statusBadgeText = -1; // "PAUSED" / "LIVE" / "MULTIPLAYER"
    int statusModeText  = -1; // "ORBIT CAMERA" / "FREE-FLY CAMERA"

    int reticleBars[10] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

    // Layer 3: Left Frosted-Glass Effects Drawer (v1 Left Placement + Vanilla PC SETTINGS Styling)
    RivalsPanelSlots drawerPanel{};
    RivalsPanelSlots drawerSel{};       // Exact UIMenuButtonBackground fade-right NineSlice trio
    int drawerSelFlash      = -1;       // Additive white Flash sweep NineSlice (UIMenuSelectorButton Flash layer)
    int drawerSelLeftArrow  = -1;       // Native "arrow" bitmap (0 deg)
    int drawerSelRightArrow = -1;       // Native "arrow" bitmap (180 deg)
    int drawerScrollTrack   = -1;
    int drawerScrollThumb   = -1;
    struct DrawerRowSlots {
        int label     = -1;
        int value     = -1; // Tier 1 centered (Selector / Action)
        int sliderVal = -1; // Tier 0 right-aligned above slider track (Slider / BipolarSlider)
        int track     = -1;
        int fill      = -1;
        int notch     = -1;
        int zeroTick  = -1;
        int lockIcon  = -1; // Native "item_locked" bitmap for disabled/MP-locked rows
    };
    DrawerRowSlots drawerRows[PhotoModeUiViewModel::kMaxVisibleRows]{};

    // Layer 4: Right-Docked Controls Overlay Card
    static constexpr int kControlRowCount = 10;
    RivalsPanelSlots controlsPanel{};
    int controlsTitle   = -1;
    int controlsDivider = -1;
    int controlsKeyBg[kControlRowCount]{};
    int controlsKeyText[kControlRowCount]{};
    int controlsDescText[kControlRowCount]{};

    // Layer 5: Vanilla Bottom Footer Rule (HeaderSection/HeaderEnd), 7 Prompts, Top-Right Toast & Shutter Flash
    static constexpr int kPromptCount = 7;
    int footerScrim    = -1;
    int footerRule     = -1; // RaceUIElementHorizontalThreeSliceEntityData ("HeaderSection" + "HeaderEnd" FlipV/FlipBoth)
    int footerRuleFall = -1; // 1px hairline fallback
    int promptKeyBg[kPromptCount]{};
    int promptKeyText[kPromptCount]{};
    int promptKeyIcon[kPromptCount]{};
    int promptLabelText[kPromptCount]{};

    RivalsPanelSlots toastPanel{};
    int toastAccent  = -1;
    int toastText    = -1;
    int shutterFlash = -1;
};

PhotoModeUiLayout g_layout{};

// ============================================================================
// Smooth 60/165fps Vanilla Rivals Animation State (Render Thread Only, Zero TLS)
// ============================================================================

struct UiAnimState {
    int64_t lastQpc               = 0;
    bool    wasActive             = false;
    bool    wasHideAllForCapture  = false;
    bool    wasDrawerShown        = false;
    int     lastTab               = -1;
    int     lastSelectedRow       = -1;
    int     lastScrollTop         = -1;
    char    lastSelectedVal[64]{};

    float   hudProgress           = 0.0f; // 0..1 master HUD chrome open/hide transition
    float   drawerProgress        = 0.0f; // 0..1 left drawer slide-in/out transition
    float   controlsProgress      = 0.0f; // 0..1 right controls card slide-in/out transition
    float   tabCascadeElapsed     = 1.0f; // seconds since drawer open or tab switch (drives staggered row cascade)

    float   selSmoothY            = kDrawerFirstRowY;
    bool    selYInitialized       = false;
    float   selFlashAlpha         = 0.0f; // 0..1 signature Rivals white flash sweep on row/tab/value change

    float   primeSmoothX          = 0.0f;
    bool    primeXInitialized     = false;

    float   sliderSmoothVal[PhotoModeUiViewModel::kMaxVisibleRows]{};
    int     sliderBoundRowIdx[PhotoModeUiViewModel::kMaxVisibleRows]{};
    int     sliderBoundTab        = -1;

    float   shutterFlashAlpha     = 0.0f; // 0..1 camera shutter white flash decay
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
std::unordered_map<uintptr_t, uintptr_t> g_patchedHudBlueprints;

std::atomic<bool>        g_installed{false};
std::atomic<bool>        g_shuttingDown{false};
std::atomic<int32_t>     g_activeHookCalls{0};
std::atomic<bool>        g_uiActive{false};
std::atomic<bool>        g_currentHudIsCop{false};
std::atomic<bool>        g_pendingShutterFlash{false};
std::atomic<void*>       g_photoModeScreenEntity{nullptr};
std::atomic<const void*> g_photoModeScreenDataRacer{nullptr};
std::atomic<const void*> g_photoModeScreenDataCop{nullptr};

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
    float& outSlideProgress) noexcept {
    outBuf[0]        = '\0';
    outFadeAlpha     = 0.0f;
    outSlideProgress = 0.0f;
    if (g_toastExpireQpc <= 0 || nowQpc >= g_toastExpireQpc || g_toastText[0] == '\0' || g_qpcFreq <= 0) {
        return false;
    }
    const double freq      = static_cast<double>(g_qpcFreq);
    const double elapsedS  = std::max(0.0, static_cast<double>(nowQpc - g_toastStartQpc) / freq);
    const double remainSec = static_cast<double>(g_toastExpireQpc - nowQpc) / freq;
    const float enterEase  = EaseOutCubic(static_cast<float>(elapsedS / 0.22));
    const float exitFade   = (remainSec < 0.35) ? std::clamp(static_cast<float>(remainSec / 0.35), 0.0f, 1.0f) : 1.0f;
    outFadeAlpha           = enterEase * exitFade;
    outSlideProgress       = (remainSec < 0.35) ? EaseOutCubic(exitFade) : enterEase;
    std::snprintf(outBuf, sizeof(outBuf), "%s", g_toastText);
    return true;
}

void ClearAllLiveEntities() noexcept {
    for (size_t i = 0; i < g_slotCount && i < kMaxUiSlots; ++i) {
        g_slots[i].liveEntity.store(nullptr, std::memory_order_release);
    }
}

// ============================================================================
// Priority-Ranked Resident Font & TextureMapping Harvester (RacerHUD / CopHUD)
// ============================================================================

struct HarvestedHudResources {
    // 4 crisp font tiers harvested from resident HUD hierarchy:
    //   Tier 3 (Title, 40-45pt):   FrontEndTitle > NotificationTitle > EasyDrive_Header
    //   Tier 2 (Heading, 26-32pt): EasyDrive_Header > FrontEndSubtitle > SubObjective > FrontEndButtons
    //   Tier 1 (Row, 24-26pt):     FrontEndButtons > SubObjective > RacerFont24pt > NotificationMessage
    //   Tier 0 (Small, 16pt):      RacerFont16pt > HudUnits > FrontEndButtons
    void* fontTitle    = nullptr;
    int   rankTitle    = 99;
    void* fontHeading  = nullptr;
    int   rankHeading  = 99;
    void* fontRow      = nullptr;
    int   rankRow      = 99;
    void* fontSmall    = nullptr;
    int   rankSmall    = 99;
    void* fontFallback = nullptr;

    std::vector<void*> textureMappings;
    void* textureMappingsArr = nullptr;
    bool  hasMenuTextures    = false;
    bool  has360ButtonIcons  = false;
    bool  hasPcButtonIcons   = false;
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

    // Tier 3: Large condensed uppercase title (40-45pt)
    if (ContainsIgnoreCase(fontName, "FrontEndTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationTitle")) {
        tryRank(out.fontTitle, out.rankTitle, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontTitle, out.rankTitle, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "Title")) {
        tryRank(out.fontTitle, out.rankTitle, 3, fontPtr);
    }

    // Tier 2: Section heading / toast / status (26-32pt)
    if (ContainsIgnoreCase(fontName, "EasyDrive_Header")) {
        tryRank(out.fontHeading, out.rankHeading, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndSubtitle")) {
        tryRank(out.fontHeading, out.rankHeading, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontHeading, out.rankHeading, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontHeading, out.rankHeading, 3, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontHeading, out.rankHeading, 4, fontPtr);
    }

    // Tier 1: Menu rows, values, footer prompt labels (24-26pt)
    if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontRow, out.rankRow, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontRow, out.rankRow, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "RacerFont24pt")) {
        tryRank(out.fontRow, out.rankRow, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "NotificationMessage")) {
        tryRank(out.fontRow, out.rankRow, 3, fontPtr);
    }

    // Tier 0: Compact prime numerals, telemetry strip, keycap text (16pt)
    if (ContainsIgnoreCase(fontName, "RacerFont16pt")) {
        tryRank(out.fontSmall, out.rankSmall, 0, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "HudUnits")) {
        tryRank(out.fontSmall, out.rankSmall, 1, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "FrontEndButtons")) {
        tryRank(out.fontSmall, out.rankSmall, 2, fontPtr);
    } else if (ContainsIgnoreCase(fontName, "SubObjective")) {
        tryRank(out.fontSmall, out.rankSmall, 3, fontPtr);
    }
}

struct HarvestVtables {
    uintptr_t widgetRef    = 0;
    uintptr_t textField    = 0;
    uintptr_t squashText   = 0;
    uintptr_t scrollText   = 0;
    uintptr_t dynText      = 0;
    uintptr_t truncText    = 0;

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

    // Collect ALL unique resident UITextureMappingAsset* across the entire HUD widget hierarchy
    // Verified depth <= 3 in BOTH RacerHUD & CopHUD:
    //   - UI/Textures/Generic/AutoSphere/MenuTextureMapping (HeaderSection, HeaderEnd, TabSquare, TabBox, arrow,
    //     frontend_fill_*, frontend_line_*, frontend_shadow_*, item_locked)
    //   - UI/Textures/Generic/ControlIcons/360ButtonIconTextureMappingAsset (25 Xbox 360 icons)
    //   - UI/Textures/Generic/ControlIcons/PCButtonIconTextureMappingAsset (12 PC keycap textures)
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
    if (!res.fontRow)     res.fontRow     = res.fontHeading ? res.fontHeading : (res.fontSmall ? res.fontSmall : res.fontFallback);
    if (!res.fontSmall)   res.fontSmall   = res.fontRow ? res.fontRow : res.fontFallback;
    if (!res.fontHeading) res.fontHeading = res.fontRow ? res.fontRow : res.fontFallback;
    if (!res.fontTitle)   res.fontTitle   = res.fontHeading ? res.fontHeading : res.fontFallback;
    if (!res.textureMappings.empty()) {
        res.textureMappingsArr = AllocFbArray(res.textureMappings.data(), res.textureMappings.size());
    }
}

void* ResolveFontForTier(const HarvestedHudResources& res, uint8_t tier) noexcept {
    switch (tier) {
        case 3:  return res.fontTitle;
        case 2:  return res.fontHeading;
        case 1:  return res.fontRow;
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
    float rotZDeg = 0.0f) noexcept {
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
    InitRaceUIElementPart(addr, tint, alpha);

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
    *reinterpret_cast<int32_t*>(addr + 0x108)     = kTexOrientNormal;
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
// Supports both closed symmetrical panels (ButtonText / Drawer / PrimeBar / Toast)
// and right-fading vanilla selection highlights (UIMenuButtonBackground / Flash)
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
    float edgeW = 16.0f;
    float edgeH = 16.0f;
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
    *reinterpret_cast<float*>(addr + 0x118)       = spec.edgeW;
    *reinterpret_cast<int32_t*>(addr + 0x11C)     = kTexOrientNormal;
    *reinterpret_cast<const char**>(addr + 0x120) = texOrEmpty(spec.right);
    *reinterpret_cast<float*>(addr + 0x128)       = spec.edgeW;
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

// Preset NineSlice specs verified directly from shipped NFS Rivals MenuTextureMapping EBX
constexpr NineSliceSpec kSpecSolidFill = {
    "frontend_fill_center", "frontend_fill_left", "frontend_fill_left",
    "frontend_fill_top", "frontend_fill_top",
    "frontend_fill_corner", "frontend_fill_corner",
    "frontend_fill_corner", "frontend_fill_corner",
    16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecSolidLine = {
    "", "frontend_line_left", "frontend_line_left",
    "frontend_line_top", "frontend_line_top",
    "frontend_line_corner", "frontend_line_corner",
    "frontend_line_corner", "frontend_line_corner",
    16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecSolidShadow = {
    "", "frontend_shadow_left", "frontend_shadow_left",
    "frontend_shadow_top", "frontend_shadow_top",
    "frontend_shadow_corner", "frontend_shadow_corner",
    "frontend_shadow_corner", "frontend_shadow_corner",
    16.0f, 16.0f,
};
// Compact 8px corner NineSlice for small keycap pills & compact status/prime badges
constexpr NineSliceSpec kSpecPillFill = {
    "frontend_fill_center", "frontend_fill_left", "frontend_fill_left",
    "frontend_fill_top", "frontend_fill_top",
    "frontend_fill_corner", "frontend_fill_corner",
    "frontend_fill_corner", "frontend_fill_corner",
    8.0f, 8.0f,
};
constexpr NineSliceSpec kSpecPillLine = {
    "", "frontend_line_left", "frontend_line_left",
    "frontend_line_top", "frontend_line_top",
    "frontend_line_corner", "frontend_line_corner",
    "frontend_line_corner", "frontend_line_corner",
    8.0f, 8.0f,
};
// Exact UIMenuButtonBackground right-fading frosted white selection highlight specs
constexpr NineSliceSpec kSpecFadeFill = {
    "frontend_fill_center_fade", "frontend_fill_left", "",
    "frontend_fill_top_fade", "frontend_fill_top_fade",
    "frontend_fill_corner", "",
    "frontend_fill_corner", "",
    16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeLine = {
    "", "frontend_line_left", "",
    "frontend_line_top_fade", "frontend_line_top_fade",
    "frontend_line_corner", "",
    "frontend_line_corner", "",
    16.0f, 16.0f,
};
constexpr NineSliceSpec kSpecFadeShadow = {
    "", "frontend_shadow_left", "",
    "frontend_shadow_top_fade", "frontend_shadow_top_fade",
    "frontend_shadow_corner", "",
    "frontend_shadow_corner", "",
    16.0f, 16.0f,
};

RivalsPanelSlots CreateRivalsPanel(
    std::vector<void*>& layerElems,
    const char* prefix,
    bool fadeRight,
    float ox,
    float oy,
    float w,
    float h,
    RgbColor fillTint,
    float fillAlpha,
    RgbColor lineTint,
    float lineAlpha,
    float shadowAlpha,
    bool visible,
    float ax = 0.0f,
    float ay = 0.0f) noexcept {
    RivalsPanelSlots p{};
    char nm[32]{};
    const NineSliceSpec& shSpec = fadeRight ? kSpecFadeShadow : kSpecSolidShadow;
    const NineSliceSpec& bgSpec = fadeRight ? kSpecFadeFill   : kSpecSolidFill;
    const NineSliceSpec& lnSpec = fadeRight ? kSpecFadeLine   : kSpecSolidLine;

    std::snprintf(nm, sizeof(nm), "%s_sh", prefix);
    p.shadow = CreateNineSliceElement(
        layerElems, nm, shSpec, ox, oy, w, h, kColorShadowDark, shadowAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_bg", prefix);
    p.bg = CreateNineSliceElement(
        layerElems, nm, bgSpec, ox, oy, w, h, fillTint, fillAlpha, visible, ax, ay);
    std::snprintf(nm, sizeof(nm), "%s_ln", prefix);
    p.line = CreateNineSliceElement(
        layerElems, nm, lnSpec, ox, oy, w, h, lineTint, lineAlpha, visible, ax, ay);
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
    float anchorY = 0.0f) noexcept {
    void* fontStyle = ResolveFontForTier(res, fontTier);
    if (!fontStyle) {
        return -1; // Never instantiate a TextField with a null FontStyle!
    }
    void* ptr = nullptr;
    const int idx = AllocSlot(ElementKind::TextField, ptr);
    if (idx < 0 || !ptr) {
        return -1;
    }
    uintptr_t vft = fb_patch::FindVtableForClass("RaceUIElementTextFieldEntityData");
    if (vft == 0) vft = kVtableRaceUITextFieldData;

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
    g_layout.hasMenuTextures   = res.hasMenuTextures;
    g_layout.has360ButtonIcons = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons  = res.hasPcButtonIcons;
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
    g_slotCount                = 0;
    g_layout.hasMenuTextures   = res.hasMenuTextures;
    g_layout.has360ButtonIcons = res.has360ButtonIcons;
    g_layout.hasPcButtonIcons  = res.hasPcButtonIcons;

    // ------------------------------------------------------------------------
    // Layer 1: Composition Guides (Rule of Thirds, Golden Ratio, 2.39:1, 4:5)
    // ------------------------------------------------------------------------
    std::vector<void*> layer1Elems;
    g_layout.letterBox    = CreateLetterBoxElement(layer1Elems, "pm_letterbox");
    g_layout.gridLines[0] = CreateFillElement(layer1Elems, "pm_grid_v1", 0.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.34f, false, 1.0f / 3.0f, 0.0f);
    g_layout.gridLines[1] = CreateFillElement(layer1Elems, "pm_grid_v2", 0.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.34f, false, 2.0f / 3.0f, 0.0f);
    g_layout.gridLines[2] = CreateFillElement(layer1Elems, "pm_grid_h1", 0.0f, 0.0f, 3840.0f, 2.0f, kColorWhite, 0.34f, false, 0.5f, 1.0f / 3.0f);
    g_layout.gridLines[3] = CreateFillElement(layer1Elems, "pm_grid_h2", 0.0f, 0.0f, 3840.0f, 2.0f, kColorWhite, 0.34f, false, 0.5f, 2.0f / 3.0f);
    void* layer1 = CreateLayerData("PM_Layer_Guides", layer1Elems);

    // ------------------------------------------------------------------------
    // Layer 2: Top Header Bar (Vanilla HeaderSection/HeaderEnd with 45-deg wings),
    //          Top-Center Iconic 35mm Prime Focal Length Bar + Telemetry,
    //          Top-Right Status Badge & Dead-Center Viewfinder Reticle
    // ------------------------------------------------------------------------
    std::vector<void*> layer2Elems;

    // Subtle smoked top scrim + exact vanilla MenuOverlayBaseWidget header divider with 45-deg wings
    g_layout.headerScrim = CreateFillElement(
        layer2Elems, "pm_hdr_scrim", 0.0f, 0.0f, 3840.0f, 154.0f, kColorGlassDark, 0.36f, true, 0.5f, 0.0f);
    g_layout.headerRule = CreateHorizontalThreeSliceElement(
        layer2Elems, "pm_hdr_rule",
        "HeaderSection", "HeaderEnd", 104.0f, kTexOrientNormal,
        "HeaderEnd", 104.0f, kTexOrientFlipHorizontal,
        0.0f, 52.0f, 1784.0f, 104.0f, kColorWhite, 0.72f, true, 0.5f, 0.0f);
    g_layout.headerRuleFall = CreateFillElement(
        layer2Elems, "pm_hdr_divf", 0.0f, 148.0f, 1728.0f, 1.0f, kColorWhite, 0.65f, false, 0.5f, 0.0f);

    // Top-Left: "PHOTO MODE" title + vanilla pager strip ([LB] ■ □ □ [RB] CAMERA)
    g_layout.headerTitle = CreateTextElement(
        layer2Elems, res, 3, "pm_hdr_title", "PHOTO MODE",
        124.0f, 44.0f, 440.0f, 44.0f, kAlignLeft, kColorWhite, 0.98f, true, 0.0f, 0.0f);

    g_layout.headerLbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_lb_bg", kSpecPillFill,
        124.0f, 97.0f, 34.0f, 20.0f, kColorWhite, 0.90f, true, 0.0f, 0.0f);
    g_layout.headerLbText = CreateTextElement(
        layer2Elems, res, 0, "pm_hdr_lb_tx", "[",
        124.0f, 97.0f, 34.0f, 20.0f, kAlignCenter, kColorBadgeDark, 0.98f, true, 0.0f, 0.0f);
    g_layout.headerLbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_lb_ic", "ID_CONTROL_ID_BUTTON_LEFT_1",
        124.0f, 96.0f, 36.0f, 22.0f, kColorWhite, 0.96f, false, 0.0f, 0.0f);

    // 3 Native Vanilla MenuOverlayWidget Tab Pager Pips ("TabSquare" / "TabBox")
    for (size_t t = 0; t < static_cast<size_t>(PhotoModeTab::Count); ++t) {
        char nm[24]{};
        std::snprintf(nm, sizeof(nm), "pm_tpip_%zu", t);
        g_layout.headerTabPips[t] = CreateBitmapElement(
            layer2Elems, nm, (t == 0) ? "TabBox" : "TabSquare",
            168.0f + static_cast<float>(t) * 26.0f, 97.0f, 20.0f, 20.0f,
            kColorWhite, (t == 0) ? 0.98f : 0.56f, true, 0.0f, 0.0f);
    }

    g_layout.headerRbBg = CreateNineSliceElement(
        layer2Elems, "pm_hdr_rb_bg", kSpecPillFill,
        248.0f, 97.0f, 34.0f, 20.0f, kColorWhite, 0.90f, true, 0.0f, 0.0f);
    g_layout.headerRbText = CreateTextElement(
        layer2Elems, res, 0, "pm_hdr_rb_tx", "]",
        248.0f, 97.0f, 34.0f, 20.0f, kAlignCenter, kColorBadgeDark, 0.98f, true, 0.0f, 0.0f);
    g_layout.headerRbIcon = CreateBitmapElement(
        layer2Elems, "pm_hdr_rb_ic", "ID_CONTROL_ID_BUTTON_RIGHT_1",
        248.0f, 96.0f, 36.0f, 22.0f, kColorWhite, 0.96f, false, 0.0f, 0.0f);

    g_layout.headerTabLabel = CreateTextElement(
        layer2Elems, res, 1, "pm_hdr_tab", kTabDisplayNames[0],
        294.0f, 92.0f, 290.0f, 30.0f, kAlignLeft, kColorWhite, 0.94f, true, 0.0f, 0.0f);

    // Top-Center: Iconic 35mm Prime Focal Length Bar (Restored on TOP like v1, Rivals Frosted Glass Monochrome!)
    g_layout.primeBar = CreateRivalsPanel(
        layer2Elems, "pm_pbar", false,
        0.0f, 44.0f, 704.0f, 46.0f,
        kColorGlassDark, 0.64f, kColorWhite, 0.68f, 0.44f, true, 0.5f, 0.0f);

    // Sliding bright frosted-white active prime highlight pill (glides smoothly across 14..200mm via PositionOffset.x)
    g_layout.primeSelBg = CreateNineSliceElement(
        layer2Elems, "pm_psel_bg", kSpecPillFill,
        0.0f, 50.0f, 54.0f, 34.0f, kColorWhite, 0.28f, true, 0.5f, 0.0f);
    g_layout.primeSelLine = CreateNineSliceElement(
        layer2Elems, "pm_psel_ln", kSpecPillLine,
        0.0f, 50.0f, 54.0f, 34.0f, kColorWhite, 0.96f, true, 0.5f, 0.0f);

    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        const float relX = static_cast<float>(i - 5) * kPrimeCellPitch;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_ptick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_plbl_%d", i);
        g_layout.primeTicks[i] = CreateFillElement(
            layer2Elems, nTick, relX, 46.0f, 1.0f, 5.0f, kColorWhite, 0.44f, true, 0.5f, 0.0f);
        g_layout.primeLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kPrimeLabels[i],
            relX, 53.0f, 54.0f, 28.0f, kAlignCenter, kColorSoftWhite, 0.68f, true, 0.5f, 0.0f);
    }

    // Live optical telemetry strip directly underneath the Top-Center Prime Bar (Always-On Physical DoF!)
    g_layout.telemetryText = CreateTextElement(
        layer2Elems, res, 0, "pm_tel_bar", "35mm  |  ORBIT  |  f/5.6  |  AF 4.2m  |  +0.0 deg  |  +0.0 EV",
        0.0f, 96.0f, 760.0f, 28.0f, kAlignCenter, kColorSoftWhite, 0.90f, true, 0.5f, 0.0f);

    // Top-Right: Compact Status Badge ("PAUSED" / "LIVE" / "MULTIPLAYER") + Camera Mode subtitle
    g_layout.statusBadgeBg = CreateNineSliceElement(
        layer2Elems, "pm_st_bg", kSpecPillFill,
        -124.0f, 48.0f, 184.0f, 34.0f, kColorWhite, 0.22f, true, 1.0f, 0.0f);
    g_layout.statusBadgeLine = CreateNineSliceElement(
        layer2Elems, "pm_st_ln", kSpecPillLine,
        -124.0f, 48.0f, 184.0f, 34.0f, kColorWhite, 0.88f, true, 1.0f, 0.0f);
    g_layout.statusBadgeText = CreateTextElement(
        layer2Elems, res, 0, "pm_st_tx", "PAUSED",
        -124.0f, 48.0f, 184.0f, 34.0f, kAlignCenter, kColorWhite, 0.98f, true, 1.0f, 0.0f);
    g_layout.statusModeText = CreateTextElement(
        layer2Elems, res, 0, "pm_st_md", "ORBIT CAMERA",
        -124.0f, 92.0f, 260.0f, 26.0f, kAlignRight, kColorSoftWhite, 0.76f, true, 1.0f, 0.0f);

    // Dead-Center Subtle Viewfinder Brackets (Anchor=(0.5, 0.5))
    g_layout.reticleBars[0] = CreateFillElement(layer2Elems, "pm_ret_tl_h", -54.0f, -41.0f, 18.0f, 2.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[1] = CreateFillElement(layer2Elems, "pm_ret_tl_v", -62.0f, -33.0f, 2.0f, 18.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[2] = CreateFillElement(layer2Elems, "pm_ret_tr_h",  54.0f, -41.0f, 18.0f, 2.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[3] = CreateFillElement(layer2Elems, "pm_ret_tr_v",  62.0f, -33.0f, 2.0f, 18.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[4] = CreateFillElement(layer2Elems, "pm_ret_bl_h", -54.0f,  41.0f, 18.0f, 2.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[5] = CreateFillElement(layer2Elems, "pm_ret_bl_v", -62.0f,  33.0f, 2.0f, 18.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[6] = CreateFillElement(layer2Elems, "pm_ret_br_h",  54.0f,  41.0f, 18.0f, 2.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[7] = CreateFillElement(layer2Elems, "pm_ret_br_v",  62.0f,  33.0f, 2.0f, 18.0f, kColorWhite, 0.48f, true, 0.5f, 0.5f);
    g_layout.reticleBars[8] = CreateFillElement(layer2Elems, "pm_ret_c_h",    0.0f,   0.0f, 10.0f, 2.0f, kColorWhite, 0.36f, true, 0.5f, 0.5f);
    g_layout.reticleBars[9] = CreateFillElement(layer2Elems, "pm_ret_c_v",    0.0f,   0.0f,  2.0f, 10.0f, kColorWhite, 0.36f, true, 0.5f, 0.5f);

    void* layer2 = CreateLayerData("PM_Layer_Header_Prime", layer2Elems);

    // ------------------------------------------------------------------------
    // Layer 3: Left Frosted-Glass Effects Drawer (v1 Left Placement!)
    // Pixel-faithful to vanilla PC SETTINGS: frosted glass backdrop + right-fading
    // white-silver selection frame (UIMenuButtonBackground) + native "arrow" chevrons
    // ------------------------------------------------------------------------
    std::vector<void*> layer3Elems;

    g_layout.drawerPanel = CreateRivalsPanel(
        layer3Elems, "pm_drw", false,
        kDrawerX, kDrawerY, kDrawerW, 566.0f,
        kColorGlassDark, 0.62f, kColorWhite, 0.62f, 0.52f, true, 0.0f, 0.0f);

    // Exact vanilla UIMenuButtonBackground right-fading selection highlight (glides smoothly via PositionOffset)
    g_layout.drawerSel = CreateRivalsPanel(
        layer3Elems, "pm_dsel", true,
        kDrawerX + 12.0f, kDrawerFirstRowY, kDrawerW - 24.0f, kDrawerRowH,
        kColorWhite, 0.34f, kColorWhite, 0.96f, 0.36f, true, 0.0f, 0.0f);

    // Additive white Flash sweep overlay (matches UIMenuSelectorButton Flash layer)
    g_layout.drawerSelFlash = CreateNineSliceElement(
        layer3Elems, "pm_dsel_fl", kSpecFadeFill,
        kDrawerX + 12.0f, kDrawerFirstRowY, kDrawerW - 24.0f, kDrawerRowH,
        kColorWhite, 0.0f, false, 0.0f, 0.0f, kBlendAdditive);

    // Native vanilla triangle selector arrows ("arrow" bitmap, right arrow rotated 180 deg around center pivot)
    g_layout.drawerSelLeftArrow = CreateBitmapElement(
        layer3Elems, "pm_sarr_l", "arrow",
        452.0f, kDrawerFirstRowY + 18.0f, 18.0f, 18.0f, kColorWhite, 0.96f, false, 0.0f, 0.0f, 0.0f);
    g_layout.drawerSelRightArrow = CreateBitmapElement(
        layer3Elems, "pm_sarr_r", "arrow",
        716.0f, kDrawerFirstRowY + 18.0f, 18.0f, 18.0f, kColorWhite, 0.96f, false, 0.0f, 0.0f, 180.0f);

    for (int r = 0; r < PhotoModeUiViewModel::kMaxVisibleRows; ++r) {
        const float ry = kDrawerFirstRowY + static_cast<float>(r) * kDrawerRowPitch;
        char nLbl[32]{}, nVal[32]{}, nSVal[32]{}, nTrk[32]{}, nFil[32]{}, nNch[32]{}, nZro[32]{}, nLck[32]{};
        std::snprintf(nLbl,  sizeof(nLbl),  "pm_rlbl_%d", r);
        std::snprintf(nVal,  sizeof(nVal),  "pm_rval_%d", r);
        std::snprintf(nSVal, sizeof(nSVal), "pm_rsval_%d", r);
        std::snprintf(nTrk,  sizeof(nTrk),  "pm_rtrk_%d", r);
        std::snprintf(nFil,  sizeof(nFil),  "pm_rfil_%d", r);
        std::snprintf(nNch,  sizeof(nNch),  "pm_rnch_%d", r);
        std::snprintf(nZro,  sizeof(nZro),  "pm_rzro_%d", r);
        std::snprintf(nLck,  sizeof(nLck),  "pm_rlck_%d", r);

        auto& slot     = g_layout.drawerRows[r];
        slot.label     = CreateTextElement(layer3Elems, res, 1, nLbl, "", kDrawerX + 30.0f, ry, 316.0f, kDrawerRowH, kAlignLeft, kColorSoftWhite, 0.74f, false, 0.0f, 0.0f);
        slot.value     = CreateTextElement(layer3Elems, res, 1, nVal, "", 474.0f, ry, 238.0f, kDrawerRowH, kAlignCenter, kColorSoftWhite, 0.74f, false, 0.0f, 0.0f);
        slot.sliderVal = CreateTextElement(layer3Elems, res, 0, nSVal, "", 474.0f, ry + 4.0f, 252.0f, 26.0f, kAlignRight, kColorSoftWhite, 0.74f, false, 0.0f, 0.0f);
        slot.track     = CreateFillElement(layer3Elems, nTrk, kSliderTrackX, ry + 36.0f, kSliderTrackW, 5.0f, kColorWhite, 0.22f, false, 0.0f, 0.0f);
        slot.fill      = CreateFillElement(layer3Elems, nFil, kSliderTrackX, ry + 36.0f, 116.0f, 5.0f, kColorWhite, 0.88f, false, 0.0f, 0.0f);
        slot.notch     = CreateFillElement(layer3Elems, nNch, kSliderTrackX + 115.0f, ry + 32.0f, 3.0f, 13.0f, kColorWhite, 0.98f, false, 0.0f, 0.0f);
        slot.zeroTick  = CreateFillElement(layer3Elems, nZro, kSliderTrackX + kSliderTrackW * 0.5f - 1.0f, ry + 33.0f, 2.0f, 11.0f, kColorWhite, 0.65f, false, 0.0f, 0.0f);
        slot.lockIcon  = CreateBitmapElement(layer3Elems, nLck, "item_locked", 448.0f, ry + 18.0f, 18.0f, 18.0f, kColorDisabled, 0.48f, false, 0.0f, 0.0f);
    }

    g_layout.drawerScrollTrack = CreateFillElement(
        layer3Elems, "pm_scr_trk", kDrawerX + kDrawerW - 10.0f, kDrawerFirstRowY, 2.0f, 534.0f, kColorWhite, 0.18f, false, 0.0f, 0.0f);
    g_layout.drawerScrollThumb = CreateFillElement(
        layer3Elems, "pm_scr_thm", kDrawerX + kDrawerW - 10.0f, kDrawerFirstRowY, 2.0f, 220.0f, kColorWhite, 0.86f, false, 0.0f, 0.0f);
    void* layer3 = CreateLayerData("PM_Layer_Drawer", layer3Elems);

    // ------------------------------------------------------------------------
    // Layer 4: Controls Overlay Card (Right-Docked Frosted Glass, slides from right)
    // ------------------------------------------------------------------------
    std::vector<void*> layer4Elems;
    g_layout.controlsPanel = CreateRivalsPanel(
        layer4Elems, "pm_ctl", false,
        -96.0f, kDrawerY, 504.0f, 486.0f,
        kColorGlassDark, 0.62f, kColorWhite, 0.68f, 0.50f, false, 1.0f, 0.0f);
    g_layout.controlsTitle = CreateTextElement(
        layer4Elems, res, 2, "pm_ctl_title", "CONTROLS",
        -116.0f, kDrawerY + 12.0f, 464.0f, 34.0f, kAlignLeft, kColorWhite, 0.98f, false, 1.0f, 0.0f);
    g_layout.controlsDivider = CreateFillElement(
        layer4Elems, "pm_ctl_div", -116.0f, kDrawerY + 52.0f, 464.0f, 1.0f, kColorWhite, 0.55f, false, 1.0f, 0.0f);

    for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
        const float cy = kDrawerY + 64.0f + static_cast<float>(i) * 41.0f;
        char nKBg[32]{}, nKTxt[32]{}, nDTxt[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_ckbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_cktx_%d", i);
        std::snprintf(nDTxt, sizeof(nDTxt), "pm_cdtx_%d", i);
        g_layout.controlsKeyBg[i] = CreateNineSliceElement(
            layer4Elems, nKBg, kSpecPillFill,
            -416.0f, cy + 6.0f, 164.0f, 26.0f, kColorWhite, 0.90f, false, 1.0f, 0.0f);
        g_layout.controlsKeyText[i] = CreateTextElement(
            layer4Elems, res, 0, nKTxt, "",
            -416.0f, cy + 6.0f, 164.0f, 26.0f, kAlignCenter, kColorBadgeDark, 0.98f, false, 1.0f, 0.0f);
        g_layout.controlsDescText[i] = CreateTextElement(
            layer4Elems, res, 1, nDTxt, "",
            -116.0f, cy + 2.0f, 290.0f, 34.0f, kAlignLeft, kColorSoftWhite, 0.88f, false, 1.0f, 0.0f);
    }
    void* layer4 = CreateLayerData("PM_Layer_Controls", layer4Elems);

    // ------------------------------------------------------------------------
    // Layer 5: Vanilla Bottom Footer Rule (HeaderSection/HeaderEnd FlipV/FlipBoth),
    //          7 Prompts (Real 360 + PC Button Glyphs), Top-Right Toast & Shutter Flash
    // ------------------------------------------------------------------------
    std::vector<void*> layer5Elems;
    g_layout.footerScrim = CreateFillElement(
        layer5Elems, "pm_ftr_scrim", 0.0f, 0.0f, 3840.0f, 124.0f, kColorGlassDark, 0.36f, true, 0.5f, 1.0f);
    g_layout.footerRule = CreateHorizontalThreeSliceElement(
        layer5Elems, "pm_ftr_rule",
        "HeaderSection", "HeaderEnd", 104.0f, kTexOrientFlipVertical,
        "HeaderEnd", 104.0f, kTexOrientFlipBoth,
        0.0f, -52.0f, 1784.0f, 104.0f, kColorWhite, 0.72f, true, 0.5f, 1.0f);
    g_layout.footerRuleFall = CreateFillElement(
        layer5Elems, "pm_ftr_divf", 0.0f, -124.0f, 1728.0f, 1.0f, kColorWhite, 0.65f, false, 0.5f, 1.0f);

    constexpr const char* kPromptLabels[PhotoModeUiLayout::kPromptCount] = {
        "Snapshot",
        "Effects",
        "Controls",
        "Hide UI",
        "Pause / +1",
        "Reset Cam",
        "Close",
    };
    constexpr const char* kPrompt360Icons[PhotoModeUiLayout::kPromptCount] = {
        "ID_CONTROL_ID_BUTTON_PRIMARY",     // A
        "ID_CONTROL_ID_BUTTON_MODIFIER",    // Y
        "ID_CONTROL_ID_BUTTON_SELECT",      // View
        "ID_CONTROL_ID_BUTTON_TERTIARY",    // X
        "ID_CONTROL_ID_BUTTON_START",       // Start
        "ID_CONTROL_ID_BUTTON_RIGHT_CLICK", // RS (swapped live to LEFT_CLICK if R3 trigger mode)
        "ID_CONTROL_ID_BUTTON_SECONDARY",   // B
    };
    constexpr float kPromptIconW[PhotoModeUiLayout::kPromptCount] = {28.0f, 28.0f, 32.0f, 28.0f, 32.0f, 30.0f, 28.0f};
    constexpr float kPromptIconH[PhotoModeUiLayout::kPromptCount] = {28.0f, 28.0f, 24.0f, 28.0f, 24.0f, 30.0f, 28.0f};

    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        const float cellLeft = static_cast<float>(i - 3) * 244.0f - 122.0f;
        const float pillOx   = cellLeft + 38.0f;
        const float iconW    = kPromptIconW[i];
        const float iconH    = kPromptIconH[i];
        const float iconOx   = cellLeft + 52.0f;
        const float iconOy   = -78.0f + iconH * 0.5f; // comfortably centered at y ~ 988 on 1080p (zero cutoff!)
        const float lblOx    = cellLeft + 154.0f;

        char nKBg[32]{}, nKTxt[32]{}, nKIco[32]{}, nLbl[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_pkbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_pktx_%d", i);
        std::snprintf(nKIco, sizeof(nKIco), "pm_pkic_%d", i);
        std::snprintf(nLbl,  sizeof(nLbl),  "pm_plb_%d",  i);

        g_layout.promptKeyBg[i] = CreateNineSliceElement(
            layer5Elems, nKBg, kSpecPillFill,
            pillOx, -66.0f, 64.0f, 26.0f, kColorWhite, 0.90f, true, 0.5f, 1.0f);
        g_layout.promptKeyText[i] = CreateTextElement(
            layer5Elems, res, 0, nKTxt, "",
            pillOx, -66.0f, 64.0f, 26.0f, kAlignCenter, kColorBadgeDark, 0.98f, true, 0.5f, 1.0f);
        g_layout.promptKeyIcon[i] = CreateBitmapElement(
            layer5Elems, nKIco, kPrompt360Icons[i],
            iconOx, iconOy, iconW, iconH, kColorWhite, 0.96f, false, 0.5f, 1.0f);
        g_layout.promptLabelText[i] = CreateTextElement(
            layer5Elems, res, 1, nLbl, kPromptLabels[i],
            lblOx, -65.0f, 158.0f, 28.0f, kAlignLeft, kColorSoftWhite, 0.92f, true, 0.5f, 1.0f);
    }

    // Sleek Top-Right Animated Toast Banner (slides in from top-right, works during Quick Snapshot too!)
    g_layout.toastPanel = CreateRivalsPanel(
        layer5Elems, "pm_tst", false,
        -96.0f, kDrawerY, 540.0f, 48.0f,
        kColorGlassDark, 0.78f, kColorWhite, 0.88f, 0.55f, false, 1.0f, 0.0f);
    g_layout.toastAccent = CreateFillElement(
        layer5Elems, "pm_tst_acc", -623.0f, kDrawerY + 8.0f, 3.0f, 32.0f, kColorWhite, 0.98f, false, 1.0f, 0.0f);
    g_layout.toastText = CreateTextElement(
        layer5Elems, res, 1, "pm_tst_tx", "",
        -112.0f, kDrawerY, 504.0f, 48.0f, kAlignLeft, kColorWhite, 0.98f, false, 1.0f, 0.0f);

    // Full-screen Camera Shutter White Flash Overlay (drawn last, decays smoothly after capture!)
    g_layout.shutterFlash = CreateFillElement(
        layer5Elems, "pm_shutter", 0.0f, 0.0f, 3840.0f, 2160.0f, kColorWhite, 0.0f, false, 0.5f, 0.5f);

    void* layer5 = CreateLayerData("PM_Layer_Footer", layer5Elems);

    // ------------------------------------------------------------------------
    // Root RaceUIWidgetEntityData + UIWidgetBlueprint
    // ------------------------------------------------------------------------
    void* rootWidget = AllocPermanentAligned(0xB0, 16);
    void* rootBp     = AllocPermanentAligned(0x48, 16);
    if (!rootWidget || !rootBp || !layer1 || !layer2 || !layer3 || !layer4 || !layer5) {
        return nullptr;
    }

    void* allLayers[5]{layer1, layer2, layer3, layer4, layer5};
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
    *reinterpret_cast<void***>(wAddr + 0x20)      = AllocFbArray(allLayers, 5);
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
        "PhotoModeUI: built 100%% native Frostbite UIWidgetBlueprint (%zu/%zu slots, menuTex=%s, 360icons=%s, pcIcons=%s).",
        g_slotCount,
        kMaxUiSlots,
        res.hasMenuTextures ? "yes" : "no",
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

void SetRivalsPanelVisible(const RivalsPanelSlots& p, bool visible) noexcept {
    SetSlotVisible(p.shadow, visible);
    SetSlotVisible(p.bg, visible);
    SetSlotVisible(p.line, visible);
}

void SetRivalsPanelRect(const RivalsPanelSlots& p, float x, float y, float w, float h) noexcept {
    SetSlotRect(p.shadow, x, y, w, h);
    SetSlotRect(p.bg, x, y, w, h);
    SetSlotRect(p.line, x, y, w, h);
}

void SetRivalsPanelPositionOffset(const RivalsPanelSlots& p, float dx, float dy) noexcept {
    SetSlotPositionOffset(p.shadow, dx, dy);
    SetSlotPositionOffset(p.bg, dx, dy);
    SetSlotPositionOffset(p.line, dx, dy);
}

void SetRivalsPanelColor(
    const RivalsPanelSlots& p,
    RgbColor fillTint,
    float fillAlpha,
    RgbColor lineTint,
    float lineAlpha,
    float shadowAlpha) noexcept {
    SetSlotColor(p.shadow, kColorShadowDark, shadowAlpha);
    SetSlotColor(p.bg, fillTint, fillAlpha);
    SetSlotColor(p.line, lineTint, lineAlpha);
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
    // Layer 1
    SetLetterBoxMode(g_layout.letterBox, CompositionGuide::Off, false);
    for (int id : g_layout.gridLines) SetSlotVisible(id, false);
    // Layer 2
    SetSlotVisible(g_layout.headerScrim, false);
    SetSlotVisible(g_layout.headerRule, false);
    SetSlotVisible(g_layout.headerRuleFall, false);
    SetSlotVisible(g_layout.headerTitle, false);
    SetSlotVisible(g_layout.headerLbBg, false);
    SetSlotVisible(g_layout.headerLbText, false);
    SetSlotVisible(g_layout.headerLbIcon, false);
    for (int id : g_layout.headerTabPips) SetSlotVisible(id, false);
    SetSlotVisible(g_layout.headerRbBg, false);
    SetSlotVisible(g_layout.headerRbText, false);
    SetSlotVisible(g_layout.headerRbIcon, false);
    SetSlotVisible(g_layout.headerTabLabel, false);
    SetRivalsPanelVisible(g_layout.primeBar, false);
    SetSlotVisible(g_layout.primeSelBg, false);
    SetSlotVisible(g_layout.primeSelLine, false);
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.primeTicks[i], false);
        SetSlotVisible(g_layout.primeLabels[i], false);
    }
    SetSlotVisible(g_layout.telemetryText, false);
    SetSlotVisible(g_layout.statusBadgeBg, false);
    SetSlotVisible(g_layout.statusBadgeLine, false);
    SetSlotVisible(g_layout.statusBadgeText, false);
    SetSlotVisible(g_layout.statusModeText, false);
    for (int id : g_layout.reticleBars) SetSlotVisible(id, false);
    // Layer 3
    SetRivalsPanelVisible(g_layout.drawerPanel, false);
    SetRivalsPanelVisible(g_layout.drawerSel, false);
    SetSlotVisible(g_layout.drawerSelFlash, false);
    SetSlotVisible(g_layout.drawerSelLeftArrow, false);
    SetSlotVisible(g_layout.drawerSelRightArrow, false);
    SetSlotVisible(g_layout.drawerScrollTrack, false);
    SetSlotVisible(g_layout.drawerScrollThumb, false);
    for (const auto& r : g_layout.drawerRows) {
        SetSlotVisible(r.label, false);
        SetSlotVisible(r.value, false);
        SetSlotVisible(r.sliderVal, false);
        SetSlotVisible(r.track, false);
        SetSlotVisible(r.fill, false);
        SetSlotVisible(r.notch, false);
        SetSlotVisible(r.zeroTick, false);
        SetSlotVisible(r.lockIcon, false);
    }
    // Layer 4
    SetRivalsPanelVisible(g_layout.controlsPanel, false);
    SetSlotVisible(g_layout.controlsTitle, false);
    SetSlotVisible(g_layout.controlsDivider, false);
    for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
        SetSlotVisible(g_layout.controlsKeyBg[i], false);
        SetSlotVisible(g_layout.controlsKeyText[i], false);
        SetSlotVisible(g_layout.controlsDescText[i], false);
    }
    // Layer 5 footer
    SetSlotVisible(g_layout.footerScrim, false);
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
    float toastSlideProgress,
    bool controlsVisible,
    float shutterFlashAlpha) noexcept {
    // Sleek Top-Right Toast Banner (drops neatly below Controls card if Controls card is open)
    const bool showToast = (toastMsg != nullptr && toastMsg[0] != '\0' && toastAlpha > 0.01f);
    SetRivalsPanelVisible(g_layout.toastPanel, showToast);
    SetSlotVisible(g_layout.toastAccent, showToast);
    SetSlotVisible(g_layout.toastText, showToast);
    if (showToast) {
        const float slideX = (1.0f - std::clamp(toastSlideProgress, 0.0f, 1.0f)) * 52.0f;
        const float shiftY = controlsVisible ? 504.0f : 0.0f;
        SetRivalsPanelPositionOffset(g_layout.toastPanel, slideX, shiftY);
        SetSlotPositionOffset(g_layout.toastAccent, slideX, shiftY);
        SetSlotPositionOffset(g_layout.toastText, slideX, shiftY);
        SetRivalsPanelColor(
            g_layout.toastPanel,
            kColorGlassDark, 0.80f * toastAlpha,
            kColorWhite, 0.90f * toastAlpha,
            0.55f * toastAlpha);
        SetSlotColor(g_layout.toastAccent, kColorWhite, 0.98f * toastAlpha);
        SetSlotColor(g_layout.toastText, kColorWhite, 0.98f * toastAlpha);
        SetSlotText(g_layout.toastText, toastMsg);
    }

    // Camera Shutter White Flash Overlay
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
        g_anim.wasActive         = false;
        g_anim.hudProgress       = 0.0f;
        g_anim.drawerProgress    = 0.0f;
        g_anim.controlsProgress  = 0.0f;
        g_anim.selFlashAlpha     = 0.0f;
        g_anim.selYInitialized   = false;
        g_anim.primeXInitialized = false;
        g_anim.lastTab           = -1;
        g_anim.lastSelectedRow   = -1;
        g_anim.lastScrollTop     = -1;
        g_anim.wasDrawerShown    = false;
        return;
    }

    // Fresh Photo Mode entry -> trigger crisp open cascade
    const bool justEntered = !g_anim.wasActive;
    g_anim.wasActive = true;
    if (justEntered) {
        g_anim.hudProgress       = 0.0f;
        g_anim.drawerProgress    = 0.0f;
        g_anim.controlsProgress  = 0.0f;
        g_anim.tabCascadeElapsed = 0.0f;
        g_anim.selFlashAlpha     = 0.52f;
        g_anim.selYInitialized   = false;
        g_anim.primeXInitialized = false;
        g_anim.lastTab           = static_cast<int>(vm.activeTab);
        g_anim.lastSelectedRow   = vm.selectedRowIndex;
        g_anim.lastScrollTop     = -1;
        g_anim.lastSelectedVal[0] = '\0';
        g_anim.sliderBoundTab    = -1;
    }

    // Master HUD chrome fade/slide (180ms open, 140ms hide)
    const bool wantHud = !vm.hideUi;
    if (wantHud) {
        g_anim.hudProgress = std::min(1.0f, g_anim.hudProgress + dt / 0.18f);
    } else {
        g_anim.hudProgress = std::max(0.0f, g_anim.hudProgress - dt / 0.14f);
    }

    // Left drawer open/close transition (180ms open, 140ms close)
    const bool wantDrawer = wantHud && vm.showEffectsDrawer;
    if (wantDrawer && !g_anim.wasDrawerShown) {
        g_anim.tabCascadeElapsed = 0.0f;
        g_anim.selFlashAlpha     = 0.48f;
        g_anim.selYInitialized   = false;
    }
    g_anim.wasDrawerShown = wantDrawer;
    if (wantDrawer) {
        g_anim.drawerProgress = std::min(1.0f, g_anim.drawerProgress + dt / 0.18f);
    } else {
        g_anim.drawerProgress = std::max(0.0f, g_anim.drawerProgress - dt / 0.14f);
    }

    // Right controls overlay slide/fade (180ms open, 140ms close)
    const bool wantControls = wantHud && vm.showControlsOverlay;
    if (wantControls) {
        g_anim.controlsProgress = std::min(1.0f, g_anim.controlsProgress + dt / 0.18f);
    } else {
        g_anim.controlsProgress = std::max(0.0f, g_anim.controlsProgress - dt / 0.14f);
    }

    // Tab switch -> restart staggered row cascade & signature Rivals white flash sweep
    const int curTab = std::clamp(static_cast<int>(vm.activeTab), 0, static_cast<int>(PhotoModeTab::Count) - 1);
    if (curTab != g_anim.lastTab) {
        g_anim.lastTab           = curTab;
        g_anim.tabCascadeElapsed = 0.0f;
        g_anim.selFlashAlpha     = 0.52f;
        g_anim.selYInitialized   = false;
        g_anim.sliderBoundTab    = -1;
        g_anim.lastSelectedRow   = vm.selectedRowIndex;
        g_anim.lastSelectedVal[0] = '\0';
    }
    g_anim.tabCascadeElapsed = std::min(2.0f, g_anim.tabCascadeElapsed + dt);

    // Selection row change or value adjust -> crisp highlight pulse
    const int totalRows = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
    const int selIdx    = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : 0;
    if (selIdx != g_anim.lastSelectedRow) {
        g_anim.lastSelectedRow = selIdx;
        g_anim.selFlashAlpha   = std::max(g_anim.selFlashAlpha, 0.34f);
        if (totalRows > 0) {
            std::snprintf(g_anim.lastSelectedVal, sizeof(g_anim.lastSelectedVal), "%s", vm.rows[selIdx].valueText);
        }
    } else if (totalRows > 0 && std::strcmp(g_anim.lastSelectedVal, vm.rows[selIdx].valueText) != 0) {
        std::snprintf(g_anim.lastSelectedVal, sizeof(g_anim.lastSelectedVal), "%s", vm.rows[selIdx].valueText);
        g_anim.selFlashAlpha = std::max(g_anim.selFlashAlpha, 0.24f);
    }

    if (g_anim.selFlashAlpha > 0.001f) {
        g_anim.selFlashAlpha *= std::exp(-9.5f * dt);
        if (g_anim.selFlashAlpha < 0.004f) {
            g_anim.selFlashAlpha = 0.0f;
        }
    }

    // Smooth vertical selection highlight glide (exp(-22 * dt))
    int scrollTop = 0;
    if (totalRows > PhotoModeUiViewModel::kMaxVisibleRows) {
        const int maxTop = totalRows - PhotoModeUiViewModel::kMaxVisibleRows;
        scrollTop = std::clamp(selIdx - 4, 0, maxTop);
    }
    const int selVis    = std::clamp(selIdx - scrollTop, 0, PhotoModeUiViewModel::kMaxVisibleRows - 1);
    const float targetY = kDrawerFirstRowY + static_cast<float>(selVis) * kDrawerRowPitch;
    if (!g_anim.selYInitialized || scrollTop != g_anim.lastScrollTop) {
        g_anim.selSmoothY      = targetY;
        g_anim.selYInitialized = true;
        g_anim.lastScrollTop   = scrollTop;
    } else {
        g_anim.selSmoothY += (targetY - g_anim.selSmoothY) * ExpSmoothFactor(22.0f, dt);
        if (std::fabs(targetY - g_anim.selSmoothY) < 0.1f) {
            g_anim.selSmoothY = targetY;
        }
    }

    // Smooth horizontal 35mm Prime Zoom highlight glide (exp(-22 * dt))
    const int primeIdx  = std::clamp(vm.activePrimeIndex, 0, PhotoModeUiViewModel::kPrimeCount - 1);
    const float targetX = static_cast<float>(primeIdx - 5) * kPrimeCellPitch;
    if (!g_anim.primeXInitialized) {
        g_anim.primeSmoothX      = targetX;
        g_anim.primeXInitialized = true;
    } else {
        g_anim.primeSmoothX += (targetX - g_anim.primeSmoothX) * ExpSmoothFactor(22.0f, dt);
        if (std::fabs(targetX - g_anim.primeSmoothX) < 0.1f) {
            g_anim.primeSmoothX = targetX;
        }
    }
}

void ApplyLiveVisualsToEntities(
    const PhotoModeUiViewModel& vm,
    float dt,
    bool hasToast,
    const char* toastMsg,
    float toastFadeAlpha,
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
            toastSlideProgress,
            false,
            g_anim.shutterFlashAlpha);
        return;
    }

    // ------------------------------------------------------------------------
    // Layer 1: Composition Guides (stays visible on Hide UI unless capture hides all)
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

    const float hudEase      = EaseOutCubic(g_anim.hudProgress);
    const float drawerEase   = EaseOutCubic(g_anim.drawerProgress);
    const float controlsEase = EaseOutCubic(g_anim.controlsProgress);

    const bool showHudChrome  = (hudEase > 0.01f);
    const bool showDrawer     = (drawerEase > 0.01f);
    const bool showControls   = (controlsEase > 0.01f);
    const bool useMenuTex     = g_layout.hasMenuTextures;
    const bool use360Icons    = vm.usingController && g_layout.has360ButtonIcons;
    const bool usePcIcons     = !vm.usingController && g_layout.hasPcButtonIcons;

    const float headerSlideY   = (1.0f - hudEase) * -26.0f;
    const float footerSlideY   = (1.0f - hudEase) *  26.0f;
    const float drawerSlideX   = (1.0f - drawerEase) * -44.0f;
    const float controlsSlideX = (1.0f - controlsEase) * 40.0f;

    // ------------------------------------------------------------------------
    // Layer 2: Top Header Bar, Centered 35mm Prime Zoom Bar + Telemetry & Reticle
    // ------------------------------------------------------------------------
    SetSlotVisible(g_layout.headerScrim, showHudChrome);
    SetSlotVisible(g_layout.headerRule, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.headerRuleFall, showHudChrome && !useMenuTex);
    SetSlotVisible(g_layout.headerTitle, showHudChrome);
    SetSlotVisible(g_layout.telemetryText, showHudChrome);
    SetSlotVisible(g_layout.statusBadgeBg, showHudChrome);
    SetSlotVisible(g_layout.statusBadgeLine, showHudChrome);
    SetSlotVisible(g_layout.statusBadgeText, showHudChrome);
    SetSlotVisible(g_layout.statusModeText, showHudChrome);

    const int tabIdx = std::clamp(static_cast<int>(vm.activeTab), 0, static_cast<int>(PhotoModeTab::Count) - 1);
    const float pagerAlpha = hudEase * drawerEase;
    const bool showPager   = (pagerAlpha > 0.01f);
    SetSlotVisible(g_layout.headerLbIcon, showPager && use360Icons);
    SetSlotVisible(g_layout.headerLbBg,   showPager && !use360Icons);
    SetSlotVisible(g_layout.headerLbText, showPager && !use360Icons);
    SetSlotVisible(g_layout.headerRbIcon, showPager && use360Icons);
    SetSlotVisible(g_layout.headerRbBg,   showPager && !use360Icons);
    SetSlotVisible(g_layout.headerRbText, showPager && !use360Icons);
    SetSlotVisible(g_layout.headerTabLabel, showPager);
    for (int t = 0; t < static_cast<int>(PhotoModeTab::Count); ++t) {
        const bool isActiveTab = (t == tabIdx);
        SetSlotVisible(g_layout.headerTabPips[t], showPager);
        if (showPager) {
            SetSlotTextureId(g_layout.headerTabPips[t], isActiveTab ? "TabBox" : "TabSquare");
            SetSlotPositionOffset(g_layout.headerTabPips[t], 0.0f, headerSlideY);
            SetSlotColor(g_layout.headerTabPips[t], kColorWhite, (isActiveTab ? 0.98f : 0.56f) * pagerAlpha);
        }
    }

    for (int id : g_layout.reticleBars) {
        SetSlotVisible(id, showHudChrome);
    }

    SetRivalsPanelVisible(g_layout.primeBar, showHudChrome);
    SetSlotVisible(g_layout.primeSelBg, showHudChrome);
    SetSlotVisible(g_layout.primeSelLine, showHudChrome);

    const int primeIdx = std::clamp(vm.activePrimeIndex, 0, PhotoModeUiViewModel::kPrimeCount - 1);
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.primeTicks[i], showHudChrome);
        SetSlotVisible(g_layout.primeLabels[i], showHudChrome);
        if (showHudChrome) {
            const bool isSel = (i == primeIdx);
            SetSlotPositionOffset(g_layout.primeTicks[i], 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.primeLabels[i], 0.0f, headerSlideY);
            SetSlotColor(g_layout.primeTicks[i], kColorWhite, (isSel ? 0.96f : 0.42f) * hudEase);
            SetSlotColor(g_layout.primeLabels[i], isSel ? kColorWhite : kColorSoftWhite, (isSel ? 0.98f : 0.66f) * hudEase);
        }
    }

    if (showHudChrome) {
        SetSlotPositionOffset(g_layout.headerScrim, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerScrim, kColorGlassDark, 0.36f * hudEase);
        SetSlotPositionOffset(g_layout.headerRule, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerRule, kColorWhite, 0.72f * hudEase);
        SetSlotPositionOffset(g_layout.headerRuleFall, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerRuleFall, kColorWhite, 0.65f * hudEase);

        SetSlotPositionOffset(g_layout.headerTitle, 0.0f, headerSlideY);
        SetSlotColor(g_layout.headerTitle, kColorWhite, 0.98f * hudEase);

        if (showPager) {
            SetSlotPositionOffset(g_layout.headerLbIcon, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerLbBg,   0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerLbText, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbIcon, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbBg,   0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerRbText, 0.0f, headerSlideY);
            SetSlotPositionOffset(g_layout.headerTabLabel, 0.0f, headerSlideY);

            SetSlotColor(g_layout.headerLbIcon, kColorWhite, 0.96f * pagerAlpha);
            SetSlotColor(g_layout.headerLbBg,   kColorWhite, 0.90f * pagerAlpha);
            SetSlotColor(g_layout.headerLbText, kColorBadgeDark, 0.98f * pagerAlpha);
            SetSlotColor(g_layout.headerRbIcon, kColorWhite, 0.96f * pagerAlpha);
            SetSlotColor(g_layout.headerRbBg,   kColorWhite, 0.90f * pagerAlpha);
            SetSlotColor(g_layout.headerRbText, kColorBadgeDark, 0.98f * pagerAlpha);
            SetSlotColor(g_layout.headerTabLabel, kColorWhite, 0.94f * pagerAlpha);
            SetSlotText(g_layout.headerTabLabel, kTabDisplayNames[tabIdx]);

            if (!use360Icons) {
                SetSlotText(g_layout.headerLbText, vm.usingController ? "LB" : "[");
                SetSlotText(g_layout.headerRbText, vm.usingController ? "RB" : "]");
            }
        }

        // Top-Center Prime Bar + Animated Sliding Pill
        SetRivalsPanelPositionOffset(g_layout.primeBar, 0.0f, headerSlideY);
        SetRivalsPanelColor(
            g_layout.primeBar,
            kColorGlassDark, 0.64f * hudEase,
            kColorWhite, 0.68f * hudEase,
            0.44f * hudEase);
        SetSlotPositionOffset(g_layout.primeSelBg,   g_anim.primeSmoothX, headerSlideY);
        SetSlotPositionOffset(g_layout.primeSelLine, g_anim.primeSmoothX, headerSlideY);
        SetSlotColor(g_layout.primeSelBg,   kColorWhite, 0.28f * hudEase);
        SetSlotColor(g_layout.primeSelLine, kColorWhite, 0.96f * hudEase);

        // Always-On Physical DoF Telemetry Strip (shared contract with fix-fx-camera: NEVER "DOF OFF"!)
        const float activeFStop = (vm.fStop > 0.0f) ? vm.fStop : 5.6f;
        char apBuf[24]{};
        if (activeFStop >= 10.0f) {
            std::snprintf(apBuf, sizeof(apBuf), "f/%.0f", activeFStop);
        } else {
            std::snprintf(apBuf, sizeof(apBuf), "f/%.1f", activeFStop);
        }
        char telBuf[128]{};
        std::snprintf(
            telBuf, sizeof(telBuf),
            "%.0fmm  |  %s  |  %s  |  %s %.1fm  |  %+.1f deg  |  %+.1f EV",
            vm.focalLengthMm,
            vm.isFreeFlyMode ? "FREE-FLY" : "ORBIT",
            apBuf,
            vm.autoFocus ? "AF" : "MF",
            std::max(0.1f, vm.focusDistanceMeters),
            vm.rollDegrees,
            vm.exposureEv);
        SetSlotPositionOffset(g_layout.telemetryText, 0.0f, headerSlideY);
        SetSlotColor(g_layout.telemetryText, kColorSoftWhite, 0.90f * hudEase);
        SetSlotText(g_layout.telemetryText, telBuf);

        // Top-Right Compact Status Badge
        const bool isOnline     = vm.isLiveOnlineSession;
        const bool pausedVisual = vm.isWorldPaused && !isOnline;
        const char* badgeStr    = isOnline ? "MULTIPLAYER" : (pausedVisual ? "PAUSED" : "LIVE");
        const RgbColor badgeTint = isOnline ? kColorOnlinePill : kColorWhite;
        const float badgeFillA   = pausedVisual ? 0.26f : (isOnline ? 0.22f : 0.12f);

        SetSlotPositionOffset(g_layout.statusBadgeBg,   0.0f, headerSlideY);
        SetSlotPositionOffset(g_layout.statusBadgeLine, 0.0f, headerSlideY);
        SetSlotPositionOffset(g_layout.statusBadgeText, 0.0f, headerSlideY);
        SetSlotPositionOffset(g_layout.statusModeText,  0.0f, headerSlideY);

        SetSlotColor(g_layout.statusBadgeBg,   badgeTint, badgeFillA * hudEase);
        SetSlotColor(g_layout.statusBadgeLine, badgeTint, 0.88f * hudEase);
        SetSlotColor(g_layout.statusBadgeText, badgeTint, 0.98f * hudEase);
        SetSlotText(g_layout.statusBadgeText, badgeStr);

        SetSlotColor(g_layout.statusModeText, kColorSoftWhite, 0.76f * hudEase);
        SetSlotText(g_layout.statusModeText, vm.isFreeFlyMode ? "FREE-FLY CAMERA" : "ORBIT CAMERA");

        // Reticle opacity tracks hudEase smoothly
        for (int i = 0; i < 10; ++i) {
            const float baseA = (i < 8) ? 0.48f : 0.36f;
            SetSlotColor(g_layout.reticleBars[i], kColorWhite, baseA * hudEase);
        }
    }

    // ------------------------------------------------------------------------
    // Layer 3: Left Frosted-Glass Effects Drawer (Dynamic Height + Staggered Cascade)
    // ------------------------------------------------------------------------
    if (showDrawer) {
        const int totalRows = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
        const int visCount  = std::clamp(totalRows, 1, PhotoModeUiViewModel::kMaxVisibleRows);
        const int selIdx    = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : 0;

        const float drawerH = 2.0f * kDrawerPadY + static_cast<float>(visCount - 1) * kDrawerRowPitch + kDrawerRowH;
        const float drawerAlpha = hudEase * drawerEase;

        SetRivalsPanelRect(g_layout.drawerPanel, kDrawerX, kDrawerY, kDrawerW, drawerH);
        SetRivalsPanelPositionOffset(g_layout.drawerPanel, drawerSlideX, 0.0f);
        SetRivalsPanelColor(
            g_layout.drawerPanel,
            kColorGlassDark, 0.62f * drawerAlpha,
            kColorWhite, 0.62f * drawerAlpha,
            0.52f * drawerAlpha);
        SetRivalsPanelVisible(g_layout.drawerPanel, true);

        // Smooth viewport scroll window across kMaxVisibleRows (9)
        int scrollTop = 0;
        if (totalRows > PhotoModeUiViewModel::kMaxVisibleRows) {
            const int maxTop = totalRows - PhotoModeUiViewModel::kMaxVisibleRows;
            scrollTop = std::clamp(selIdx - 4, 0, maxTop);
        }

        const bool showScroll = totalRows > PhotoModeUiViewModel::kMaxVisibleRows;
        SetSlotVisible(g_layout.drawerScrollTrack, showScroll);
        SetSlotVisible(g_layout.drawerScrollThumb, showScroll);
        if (showScroll) {
            const float trackY = kDrawerFirstRowY;
            const float trackH = drawerH - 2.0f * kDrawerPadY;
            const float thumbH = std::max(44.0f, trackH * (static_cast<float>(PhotoModeUiViewModel::kMaxVisibleRows) / static_cast<float>(totalRows)));
            const float maxTop = static_cast<float>(totalRows - PhotoModeUiViewModel::kMaxVisibleRows);
            const float thumbY = trackY + (trackH - thumbH) * (static_cast<float>(scrollTop) / maxTop);
            SetSlotRect(g_layout.drawerScrollTrack, kDrawerX + kDrawerW - 10.0f, trackY, 2.0f, trackH);
            SetSlotRect(g_layout.drawerScrollThumb, kDrawerX + kDrawerW - 10.0f, thumbY, 2.0f, thumbH);
            SetSlotPositionOffset(g_layout.drawerScrollTrack, drawerSlideX, 0.0f);
            SetSlotPositionOffset(g_layout.drawerScrollThumb, drawerSlideX, 0.0f);
            SetSlotColor(g_layout.drawerScrollTrack, kColorWhite, 0.18f * drawerAlpha);
            SetSlotColor(g_layout.drawerScrollThumb, kColorWhite, 0.86f * drawerAlpha);
        }

        // Gliding Vanilla Rivals Frosted-White Selection Highlight (UIMenuButtonBackground)
        const int selVis     = selIdx - scrollTop;
        const bool hasSelVis = (totalRows > 0 && selVis >= 0 && selVis < PhotoModeUiViewModel::kMaxVisibleRows);
        const float selDy    = g_anim.selSmoothY - kDrawerFirstRowY;

        SetRivalsPanelVisible(g_layout.drawerSel, hasSelVis);
        SetSlotVisible(g_layout.drawerSelFlash, hasSelVis && g_anim.selFlashAlpha > 0.005f);

        bool showLeftArrow  = false;
        bool showRightArrow = false;
        if (hasSelVis) {
            const PhotoModeUiRow& selRow = vm.rows[selIdx];
            const bool selDisabled       = selRow.disabled || !selRow.enabled;
            const float flashBoost       = g_anim.selFlashAlpha * 0.28f;

            SetRivalsPanelPositionOffset(g_layout.drawerSel, drawerSlideX, selDy);
            SetRivalsPanelColor(
                g_layout.drawerSel,
                kColorWhite, (selDisabled ? 0.14f : (0.34f + flashBoost)) * drawerAlpha,
                kColorWhite, (selDisabled ? 0.45f : 0.96f) * drawerAlpha,
                0.34f * drawerAlpha);

            if (g_anim.selFlashAlpha > 0.005f) {
                SetSlotPositionOffset(g_layout.drawerSelFlash, drawerSlideX, selDy);
                SetSlotColor(g_layout.drawerSelFlash, kColorWhite, g_anim.selFlashAlpha * drawerAlpha);
            }

            if (selRow.kind == UiRowKind::Selector && !selDisabled && useMenuTex) {
                showLeftArrow  = selRow.canPrev;
                showRightArrow = selRow.canNext;
            }
        }

        SetSlotVisible(g_layout.drawerSelLeftArrow, showLeftArrow);
        SetSlotVisible(g_layout.drawerSelRightArrow, showRightArrow);
        if (showLeftArrow) {
            SetSlotPositionOffset(g_layout.drawerSelLeftArrow, drawerSlideX, selDy);
            SetSlotColor(g_layout.drawerSelLeftArrow, kColorWhite, 0.96f * drawerAlpha);
        }
        if (showRightArrow) {
            SetSlotPositionOffset(g_layout.drawerSelRightArrow, drawerSlideX, selDy);
            SetSlotColor(g_layout.drawerSelRightArrow, kColorWhite, 0.96f * drawerAlpha);
        }

        // Bind & interpolate all 9 visible rows with staggered Rivals entrance cascade
        const bool tabChangedForSliders = (g_anim.sliderBoundTab != tabIdx);
        g_anim.sliderBoundTab = tabIdx;

        for (int vis = 0; vis < PhotoModeUiViewModel::kMaxVisibleRows; ++vis) {
            const auto& slot = g_layout.drawerRows[vis];
            const int rowIdx = scrollTop + vis;
            if (rowIdx >= totalRows) {
                SetSlotVisible(slot.label, false);
                SetSlotVisible(slot.value, false);
                SetSlotVisible(slot.sliderVal, false);
                SetSlotVisible(slot.track, false);
                SetSlotVisible(slot.fill, false);
                SetSlotVisible(slot.notch, false);
                SetSlotVisible(slot.zeroTick, false);
                SetSlotVisible(slot.lockIcon, false);
                g_anim.sliderBoundRowIdx[vis] = -1;
                continue;
            }

            const PhotoModeUiRow& row = vm.rows[rowIdx];
            const bool isSel      = (rowIdx == selIdx);
            const bool isDisabled = row.disabled || !row.enabled;
            const float ry        = kDrawerFirstRowY + static_cast<float>(vis) * kDrawerRowPitch;

            // Signature Rivals staggered row cascade (24ms stagger per row, 160ms ease-out slide + fade)
            const float rowDelay   = static_cast<float>(vis) * 0.024f;
            const float rowCascade = EaseOutCubic((g_anim.tabCascadeElapsed - rowDelay) / 0.16f);
            const float rowSlideX  = drawerSlideX + (1.0f - rowCascade) * -26.0f;
            const float rowAlpha   = drawerAlpha * rowCascade;

            const RgbColor textCol = isDisabled ? kColorDisabled : (isSel ? kColorWhite : kColorSoftWhite);
            const float textAlpha  = (isDisabled ? 0.36f : (isSel ? 0.98f : 0.74f)) * rowAlpha;

            SetSlotVisible(slot.label, true);
            SetSlotPositionOffset(slot.label, rowSlideX, 0.0f);
            SetSlotColor(slot.label, textCol, textAlpha);
            SetSlotText(slot.label, row.label);

            const bool isSlider  = (row.kind == UiRowKind::Slider || row.kind == UiRowKind::BipolarSlider);
            const bool isBipolar = (row.kind == UiRowKind::BipolarSlider);

            // Native lock icon on disabled rows
            const bool showLock = isDisabled && useMenuTex;
            SetSlotVisible(slot.lockIcon, showLock);
            if (showLock) {
                SetSlotPositionOffset(slot.lockIcon, rowSlideX, 0.0f);
                SetSlotColor(slot.lockIcon, kColorDisabled, 0.48f * rowAlpha);
            }

            char valBuf[80]{};
            if (isSlider) {
                std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText);
                SetSlotVisible(slot.value, false);
                SetSlotVisible(slot.sliderVal, true);
                SetSlotPositionOffset(slot.sliderVal, rowSlideX, 0.0f);
                SetSlotColor(slot.sliderVal, textCol, textAlpha);
                SetSlotText(slot.sliderVal, valBuf);
            } else {
                if (row.kind == UiRowKind::Selector) {
                    if (!useMenuTex && !isDisabled && isSel) {
                        const char* la = row.canPrev ? "< " : "  ";
                        const char* ra = row.canNext ? " >" : "  ";
                        std::snprintf(valBuf, sizeof(valBuf), "%s%s%s", la, row.valueText, ra);
                    } else {
                        std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText);
                    }
                } else {
                    std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText[0] ? row.valueText : "Press Enter");
                }
                SetSlotVisible(slot.sliderVal, false);
                SetSlotVisible(slot.value, true);
                SetSlotPositionOffset(slot.value, rowSlideX, 0.0f);
                SetSlotColor(slot.value, textCol, textAlpha);
                SetSlotText(slot.value, valBuf);
            }

            SetSlotVisible(slot.track, isSlider);
            SetSlotVisible(slot.fill, isSlider);
            SetSlotVisible(slot.notch, isSlider && !isDisabled);
            SetSlotVisible(slot.zeroTick, isBipolar);

            if (isSlider) {
                const float targetNorm = isBipolar
                                             ? std::clamp(row.normalizedValue, -1.0f, 1.0f)
                                             : std::clamp(row.normalizedValue, 0.0f, 1.0f);
                if (tabChangedForSliders || g_anim.sliderBoundRowIdx[vis] != rowIdx) {
                    g_anim.sliderSmoothVal[vis]   = targetNorm;
                    g_anim.sliderBoundRowIdx[vis] = rowIdx;
                } else {
                    g_anim.sliderSmoothVal[vis] +=
                        (targetNorm - g_anim.sliderSmoothVal[vis]) * ExpSmoothFactor(24.0f, dt);
                }
                const float smoothed = g_anim.sliderSmoothVal[vis];
                const float barY     = ry + 36.0f;
                float notchX         = kSliderTrackX;

                if (isBipolar) {
                    const float halfW   = kSliderTrackW * 0.5f;
                    const float centerX = kSliderTrackX + halfW;
                    const float fillW   = std::max(2.0f, std::fabs(smoothed) * halfW);
                    const float fillX   = (smoothed >= 0.0f) ? centerX : (centerX - fillW);
                    notchX              = centerX + smoothed * halfW - 1.5f;
                    SetSlotRect(slot.fill, fillX, barY, fillW, 5.0f);
                } else {
                    const float fillW = std::max(2.0f, smoothed * kSliderTrackW);
                    notchX            = kSliderTrackX + smoothed * kSliderTrackW - 1.5f;
                    SetSlotRect(slot.fill, kSliderTrackX, barY, fillW, 5.0f);
                }
                notchX = std::clamp(notchX, kSliderTrackX - 1.0f, kSliderTrackX + kSliderTrackW - 2.0f);
                SetSlotRect(slot.notch, notchX, barY - 4.0f, 3.0f, 13.0f);

                SetSlotPositionOffset(slot.track, rowSlideX, 0.0f);
                SetSlotPositionOffset(slot.fill, rowSlideX, 0.0f);
                SetSlotPositionOffset(slot.notch, rowSlideX, 0.0f);
                SetSlotColor(slot.track, kColorWhite, (isDisabled ? 0.14f : (isSel ? 0.30f : 0.20f)) * rowAlpha);
                SetSlotColor(slot.fill,  kColorWhite, (isDisabled ? 0.28f : (isSel ? 0.98f : 0.74f)) * rowAlpha);
                if (!isDisabled) {
                    SetSlotColor(slot.notch, kColorWhite, (isSel ? 1.00f : 0.78f) * rowAlpha);
                }
                if (isBipolar) {
                    SetSlotPositionOffset(slot.zeroTick, rowSlideX, 0.0f);
                    SetSlotColor(slot.zeroTick, kColorWhite, (isDisabled ? 0.22f : (isSel ? 0.88f : 0.56f)) * rowAlpha);
                }
            } else {
                g_anim.sliderBoundRowIdx[vis] = -1;
            }
        }
    } else {
        SetRivalsPanelVisible(g_layout.drawerPanel, false);
        SetRivalsPanelVisible(g_layout.drawerSel, false);
        SetSlotVisible(g_layout.drawerSelFlash, false);
        SetSlotVisible(g_layout.drawerSelLeftArrow, false);
        SetSlotVisible(g_layout.drawerSelRightArrow, false);
        SetSlotVisible(g_layout.drawerScrollTrack, false);
        SetSlotVisible(g_layout.drawerScrollThumb, false);
        for (const auto& slot : g_layout.drawerRows) {
            SetSlotVisible(slot.label, false);
            SetSlotVisible(slot.value, false);
            SetSlotVisible(slot.sliderVal, false);
            SetSlotVisible(slot.track, false);
            SetSlotVisible(slot.fill, false);
            SetSlotVisible(slot.notch, false);
            SetSlotVisible(slot.zeroTick, false);
            SetSlotVisible(slot.lockIcon, false);
        }
    }

    // ------------------------------------------------------------------------
    // Layer 4: Right-Docked Controls Overlay Card (Smooth Slide + Fade)
    // ------------------------------------------------------------------------
    SetRivalsPanelVisible(g_layout.controlsPanel, showControls);
    SetSlotVisible(g_layout.controlsTitle, showControls);
    SetSlotVisible(g_layout.controlsDivider, showControls);

    if (showControls) {
        const float ctrlAlpha = hudEase * controlsEase;
        SetRivalsPanelPositionOffset(g_layout.controlsPanel, controlsSlideX, 0.0f);
        SetRivalsPanelColor(
            g_layout.controlsPanel,
            kColorGlassDark, 0.64f * ctrlAlpha,
            kColorWhite, 0.68f * ctrlAlpha,
            0.50f * ctrlAlpha);
        SetSlotPositionOffset(g_layout.controlsTitle, controlsSlideX, 0.0f);
        SetSlotColor(g_layout.controlsTitle, kColorWhite, 0.98f * ctrlAlpha);
        SetSlotPositionOffset(g_layout.controlsDivider, controlsSlideX, 0.0f);
        SetSlotColor(g_layout.controlsDivider, kColorWhite, 0.55f * ctrlAlpha);

        struct BindingLine {
            const char* key;
            const char* desc;
        };
        const char* stickTrigger  = (vm.controllerButtonMode == 1) ? "R3" : ((vm.controllerButtonMode == 2) ? "F2" : "L3");
        const char* resetStickKey = (vm.controllerButtonMode == 1) ? "LS / B" : "RS / B";
        char entryKey[32]{};
        std::snprintf(entryKey, sizeof(entryKey), "%s HOLD / TAP", stickTrigger);

        const BindingLine kPadBindings[PhotoModeUiLayout::kControlRowCount] = {
            {"LEFT STICK",      "Move / Orbit Camera"},
            {"RIGHT STICK",     "Look / Rotate Camera"},
            {"LT / RT",         "Camera Down / Up"},
            {"LB / RB",         "Switch Tabs / Roll"},
            {"D-PAD L / R",     "Prime Zoom / Adjust"},
            {"D-PAD U / D",     "Navigate Settings"},
            {"A / Y",           "Snapshot / Effects"},
            {"X / VIEW",        "Hide UI / Controls"},
            {resetStickKey,     "Reset Camera / Close"},
            {entryKey,          "Photo Mode / Quick Snap"},
        };
        const BindingLine kKbBindings[PhotoModeUiLayout::kControlRowCount] = {
            {"W A S D",         "Move / Orbit Camera"},
            {"MOUSE / ARROWS",  "Look / Rotate Camera"},
            {"Q / E",           "Camera Down / Up"},
            {"Z / C",           "Dutch Roll Left / Right"},
            {"WHEEL / - +",     "Optical Prime Zoom (mm)"},
            {"SHIFT / CTRL",    "Fast / Precision Move"},
            {"SPACE / TAB",     "Snapshot / Effects"},
            {"V / H",           "Hide UI / Controls"},
            {"P / T",           "Pause World / +1 Tick"},
            {"F2 / ESC",        "Quick Snap / Close"},
        };

        const BindingLine* activeSet = vm.usingController ? kPadBindings : kKbBindings;
        for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
            SetSlotVisible(g_layout.controlsKeyBg[i], true);
            SetSlotVisible(g_layout.controlsKeyText[i], true);
            SetSlotVisible(g_layout.controlsDescText[i], true);
            SetSlotPositionOffset(g_layout.controlsKeyBg[i], controlsSlideX, 0.0f);
            SetSlotPositionOffset(g_layout.controlsKeyText[i], controlsSlideX, 0.0f);
            SetSlotPositionOffset(g_layout.controlsDescText[i], controlsSlideX, 0.0f);
            SetSlotColor(g_layout.controlsKeyBg[i], kColorWhite, 0.90f * ctrlAlpha);
            SetSlotColor(g_layout.controlsKeyText[i], kColorBadgeDark, 0.98f * ctrlAlpha);
            SetSlotColor(g_layout.controlsDescText[i], kColorSoftWhite, 0.88f * ctrlAlpha);
            SetSlotText(g_layout.controlsKeyText[i], activeSet[i].key);
            SetSlotText(g_layout.controlsDescText[i], activeSet[i].desc);
        }
    } else {
        for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
            SetSlotVisible(g_layout.controlsKeyBg[i], false);
            SetSlotVisible(g_layout.controlsKeyText[i], false);
            SetSlotVisible(g_layout.controlsDescText[i], false);
        }
    }

    // ------------------------------------------------------------------------
    // Layer 5: Vanilla Bottom Footer Rule (HeaderSection/HeaderEnd) + 7 Prompts
    // ------------------------------------------------------------------------
    SetSlotVisible(g_layout.footerScrim, showHudChrome);
    SetSlotVisible(g_layout.footerRule, showHudChrome && useMenuTex);
    SetSlotVisible(g_layout.footerRuleFall, showHudChrome && !useMenuTex);

    if (showHudChrome) {
        SetSlotPositionOffset(g_layout.footerScrim, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerScrim, kColorGlassDark, 0.36f * hudEase);
        SetSlotPositionOffset(g_layout.footerRule, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerRule, kColorWhite, 0.72f * hudEase);
        SetSlotPositionOffset(g_layout.footerRuleFall, 0.0f, footerSlideY);
        SetSlotColor(g_layout.footerRuleFall, kColorWhite, 0.65f * hudEase);
    }

    const char* padPromptKeys[PhotoModeUiLayout::kPromptCount] = {
        "A", "Y", "VIEW", "X", "START", (vm.controllerButtonMode == 1) ? "LS" : "RS", "B",
    };
    constexpr const char* kKbPromptKeys[PhotoModeUiLayout::kPromptCount] = {
        "SPACE", "TAB", "H", "V", "P", "R", "ESC",
    };
    constexpr const char* kPrompt360IconIds[PhotoModeUiLayout::kPromptCount] = {
        "ID_CONTROL_ID_BUTTON_PRIMARY",
        "ID_CONTROL_ID_BUTTON_MODIFIER",
        "ID_CONTROL_ID_BUTTON_SELECT",
        "ID_CONTROL_ID_BUTTON_TERTIARY",
        "ID_CONTROL_ID_BUTTON_START",
        "ID_CONTROL_ID_BUTTON_RIGHT_CLICK",
        "ID_CONTROL_ID_BUTTON_SECONDARY",
    };
    // Shipped PCButtonIconTextureMappingAsset textures for Space & Tab (indices 0 & 1)
    constexpr const char* kPromptPcIconIds[PhotoModeUiLayout::kPromptCount] = {
        "btn_PC_Space",
        "btn_PC_Tab",
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
    };
    constexpr float kPrompt360W[PhotoModeUiLayout::kPromptCount] = {28.0f, 28.0f, 32.0f, 28.0f, 32.0f, 30.0f, 28.0f};
    constexpr float kPrompt360H[PhotoModeUiLayout::kPromptCount] = {28.0f, 28.0f, 24.0f, 28.0f, 24.0f, 30.0f, 28.0f};
    constexpr float kPromptPcW[PhotoModeUiLayout::kPromptCount]  = {64.0f, 52.0f, 28.0f, 28.0f, 28.0f, 28.0f, 28.0f};
    constexpr float kPromptPcH[PhotoModeUiLayout::kPromptCount]  = {26.0f, 26.0f, 26.0f, 26.0f, 26.0f, 26.0f, 26.0f};

    const char* const* promptKeys = vm.usingController ? padPromptKeys : kKbPromptKeys;

    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        const bool useNativeIcon =
            showHudChrome && (use360Icons || (usePcIcons && kPromptPcIconIds[i] != nullptr));
        const bool useKeyPill = showHudChrome && !useNativeIcon;

        SetSlotVisible(g_layout.promptKeyIcon[i], useNativeIcon);
        SetSlotVisible(g_layout.promptKeyBg[i],   useKeyPill);
        SetSlotVisible(g_layout.promptKeyText[i], useKeyPill);
        SetSlotVisible(g_layout.promptLabelText[i], showHudChrome);

        if (showHudChrome) {
            const float cellLeft = static_cast<float>(i - 3) * 244.0f - 122.0f;
            SetSlotPositionOffset(g_layout.promptLabelText[i], 0.0f, footerSlideY);
            SetSlotColor(g_layout.promptLabelText[i], kColorSoftWhite, 0.92f * hudEase);

            if (useNativeIcon) {
                if (use360Icons) {
                    const char* texId = (i == 5)
                                            ? ((vm.controllerButtonMode == 1)
                                                   ? "ID_CONTROL_ID_BUTTON_LEFT_CLICK"
                                                   : "ID_CONTROL_ID_BUTTON_RIGHT_CLICK")
                                            : kPrompt360IconIds[i];
                    const float iw = kPrompt360W[i];
                    const float ih = kPrompt360H[i];
                    SetSlotTextureId(g_layout.promptKeyIcon[i], texId);
                    SetSlotRect(g_layout.promptKeyIcon[i], cellLeft + 52.0f, -78.0f + ih * 0.5f, iw, ih);
                } else {
                    const float iw = kPromptPcW[i];
                    const float ih = kPromptPcH[i];
                    SetSlotTextureId(g_layout.promptKeyIcon[i], kPromptPcIconIds[i]);
                    SetSlotRect(g_layout.promptKeyIcon[i], cellLeft + 38.0f, -66.0f, iw, ih);
                }
                SetSlotPositionOffset(g_layout.promptKeyIcon[i], 0.0f, footerSlideY);
                SetSlotColor(g_layout.promptKeyIcon[i], kColorWhite, 0.96f * hudEase);
            } else {
                SetSlotPositionOffset(g_layout.promptKeyBg[i],   0.0f, footerSlideY);
                SetSlotPositionOffset(g_layout.promptKeyText[i], 0.0f, footerSlideY);
                SetSlotColor(g_layout.promptKeyBg[i],   kColorWhite, 0.90f * hudEase);
                SetSlotColor(g_layout.promptKeyText[i], kColorBadgeDark, 0.98f * hudEase);
                SetSlotText(g_layout.promptKeyText[i], promptKeys[i]);
            }
        }
    }

    ApplyToastAndShutterFlash(
        hasToast ? toastMsg : "",
        toastFadeAlpha,
        toastSlideProgress,
        showControls,
        g_anim.shutterFlashAlpha);
}

// ============================================================================
// Blueprint Injection into RacerHUD & CopHUD (100% Driving Residency)
// ============================================================================

void PatchDrivingHudBlueprint(uintptr_t bpAddr, bool isCopHud) {
    uintptr_t liveObjectsArr = 0;
    (void)SafeReadPtr(bpAddr + 0x40, liveObjectsArr);

    AcquireSRWLockExclusive(&g_blueprintLock);
    const auto it = g_patchedHudBlueprints.find(bpAddr);
    const bool alreadyPatched =
        (it != g_patchedHudBlueprints.end() && liveObjectsArr != 0 && it->second == liveObjectsArr);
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
        g_patchedHudBlueprints[bpAddr] = liveObjectsArr;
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
        g_patchedHudBlueprints[bpAddr] = postObjectsArr;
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

void OnPreInstantiateBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (g_shuttingDown.load(std::memory_order_acquire) || !dataBusPtr || !rawAssetName) {
        return;
    }
    const bool isRacerHud = MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Racer/RacerHUD");
    const bool isCopHud   = !isRacerHud && MatchSuffixIgnoreCase(rawAssetName, "UI/Hud/Cop/CopHUD");
    if (!isRacerHud && !isCopHud) {
        return;
    }
    PatchDrivingHudBlueprint(reinterpret_cast<uintptr_t>(dataBusPtr), isCopHud);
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
        float toastSlideProgress = 0.0f;
        const int64_t nowQpc     = QueryNowQpc();
        bool hasToast            = false;

        AcquireSRWLockShared(&g_stateLock);
        snap     = g_viewModel;
        hasToast = HasActiveToastLocked(nowQpc, toastBuf, toastAlpha, toastSlideProgress);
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

        ApplyLiveVisualsToEntities(snap, dt, hasToast, toastBuf, toastAlpha, toastSlideProgress);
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

    log::Info("PhotoModeUI active (%zu/4 inline Frostbite UI hooks + RacerHUD/CopHUD native screen injector).", hooked);
}

void ShutdownPhotoModeUI() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_uiActive.store(false, std::memory_order_release);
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
}

void SyncPhotoModeUI(const PhotoModeUiViewModel& vm) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    g_viewModel = vm;
    ReleaseSRWLockExclusive(&g_stateLock);
    g_uiActive.store(vm.active, std::memory_order_release);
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
