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

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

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

// Verified Frostbite DataContainer Vtable Fallbacks (also resolved via BlueprintPatcher)
constexpr uintptr_t kVtableUIWidgetBlueprint        = 0x1414AB278ULL;
constexpr uintptr_t kVtableUIScreenRenderEntityData = 0x1414AB838ULL;
constexpr uintptr_t kVtableUIElementLayerEntityData = 0x1414AB528ULL;
constexpr uintptr_t kVtableWidgetRefEntityData      = 0x1414AB7D8ULL;
constexpr uintptr_t kVtableRaceUIWidgetEntityData   = 0x1415C4820ULL;
constexpr uintptr_t kVtableRaceUIFillEntityData     = 0x1415C4A18ULL;
constexpr uintptr_t kVtableRaceUIBitmapEntityData   = 0x1415C4B78ULL;
constexpr uintptr_t kVtableRaceUITextFieldData      = 0x1415C4FF8ULL;
constexpr uintptr_t kVtableRaceUILetterBoxData      = 0x1415C4A88ULL;

constexpr const char* kPhotoModeBlueprintName = "UI/PhotoMode/PhotoModeRootWidget";

// Frostbite UIElementAlignment
constexpr int32_t kAlignLeft   = 0;
constexpr int32_t kAlignRight  = 1;
constexpr int32_t kAlignCenter = 2;

// Frostbite UIElementBlendType
constexpr int32_t kBlendAlpha = 1;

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

constexpr RgbColor kAccentRacer     = {0.93f, 0.16f, 0.14f}; // NFS Rivals Racer Red
constexpr RgbColor kAccentCop       = {0.09f, 0.72f, 0.96f}; // NFS Rivals Cop Cyan
constexpr RgbColor kAccentLiveAmber = {0.94f, 0.60f, 0.12f}; // Online Live Badge Amber
constexpr RgbColor kColorWhite      = {1.00f, 1.00f, 1.00f};
constexpr RgbColor kColorLightGrey  = {0.78f, 0.82f, 0.86f};
constexpr RgbColor kColorMutedGrey  = {0.48f, 0.52f, 0.58f};
constexpr RgbColor kColorDimGrey    = {0.32f, 0.35f, 0.40f};
constexpr RgbColor kColorPanelBg    = {0.04f, 0.05f, 0.07f};
constexpr RgbColor kColorScrimBg    = {0.02f, 0.03f, 0.04f};
constexpr RgbColor kColorRowIdle    = {0.08f, 0.09f, 0.12f};
constexpr RgbColor kColorRowFocus   = {0.18f, 0.21f, 0.26f};
constexpr RgbColor kColorTrackBg    = {0.20f, 0.23f, 0.28f};
constexpr RgbColor kColorKeycapBg   = {0.14f, 0.16f, 0.21f};

constexpr const char* kPrimeLabels[PhotoModeUiViewModel::kPrimeCount] = {
    "14", "18", "24", "28", "35", "50", "55", "85", "105", "135", "200",
};

constexpr const char* kTabLabels[static_cast<size_t>(PhotoModeTab::Count)] = {
    "ID_RU_PHOTO_MODE_TAB_FILTERS",
    "ID_RU_PHOTO_MODE_TAB_CAMERA",
    "ID_RU_PHOTO_MODE_TAB_COLOR",
    "ID_RU_PHOTO_MODE_TAB_WORLD",
};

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

// Frostbite 3 fb::Array<T> / fb::RefArray<T> NEVER allows nullptr: every empty array MUST
// point to a 16B-aligned buffer whose preceding int32_t ([-1]) == 0 (matching NFS14.exe's
// global empty sentinel at 0x141CA6E18).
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
    None      = 0,
    Fill      = 1,
    Bitmap    = 2,
    TextField = 3,
    LetterBox = 4,
};

struct UiElementSlot {
    void*              dataPtr = nullptr;
    std::atomic<void*> liveEntity{nullptr};
    ElementKind        kind = ElementKind::None;
    uint8_t            fontTier = 0; // 0 = body, 1 = subtitle/button, 2 = title
    bool               lastVisible = true;
    float              lastOffsetX = 0.0f;
    float              lastOffsetY = 0.0f;
    float              lastSizeX = 0.0f;
    float              lastSizeY = 0.0f;
    float              lastPosOffX = 0.0f;
    float              lastPosOffY = 0.0f;
    RgbColor           lastTint = kColorWhite;
    float              lastAlpha = 1.0f;
    char               nameBuf[32]{};
    char               textBuf[128]{};
};

constexpr size_t kMaxUiSlots     = 256;
constexpr size_t kArenaStride    = 0x140; // >= sizeof(RaceUIElementTextFieldEntityData) (0x130), 16B aligned
constexpr size_t kArenaTotalSize = kMaxUiSlots * kArenaStride;

uint8_t* g_elementArena = nullptr;
uintptr_t g_arenaBegin  = 0;
uintptr_t g_arenaEnd    = 0;

std::array<UiElementSlot, kMaxUiSlots> g_slots{};
size_t g_slotCount = 0;

// Structured indices into g_slots for all 5 native Frostbite layers
struct PhotoModeUiLayout {
    bool built = false;
    void* rootBlueprint = nullptr;
    void* rootWidgetData = nullptr;

    // Layer 1: Composition Guides
    int letterBox = -1;
    int gridLines[4] = {-1, -1, -1, -1}; // V1, V2, H1, H2

    // Layer 2: Center Target Reticle & Optical Prime Zoom Bar
    int reticleBars[10] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1}; // 4x2 corner L-brackets + 2 center pip
    int primeBarBg = -1;
    int primeBarAccent = -1;
    int primeBarDivider = -1;
    int primeTicks[PhotoModeUiViewModel::kPrimeCount]{};
    int primeLabels[PhotoModeUiViewModel::kPrimeCount]{};
    int primeHighlight = -1;
    int telemetryBg = -1;
    int telemetryFocal = -1;
    int telemetryAperture = -1;
    int telemetryFocus = -1;
    int telemetryRollEv = -1;
    int pauseBadgeBg = -1;
    int pauseBadgeText = -1;

    // Layer 3: 4-Tab Effects Drawer
    int drawerBg = -1;
    int drawerAccent = -1;
    int drawerTitle = -1;
    int drawerTabText[static_cast<size_t>(PhotoModeTab::Count)]{};
    int drawerTabDivider = -1;
    int drawerTabIndicator = -1;
    int drawerScrollTrack = -1;
    int drawerScrollThumb = -1;
    struct DrawerRowSlots {
        int bg = -1;
        int accentBar = -1;
        int label = -1;
        int value = -1;
        int track = -1;
        int fill = -1;
        int zeroTick = -1;
    };
    DrawerRowSlots drawerRows[PhotoModeUiViewModel::kMaxVisibleRows]{};

    // Layer 4: Controls Overlay
    static constexpr int kControlRowCount = 10;
    int controlsBg = -1;
    int controlsAccent = -1;
    int controlsTitle = -1;
    int controlsDivider = -1;
    int controlsKeyBg[kControlRowCount]{};
    int controlsKeyText[kControlRowCount]{};
    int controlsDescText[kControlRowCount]{};

    // Layer 5: Bottom Prompt Bar & Timed Toast Banner
    static constexpr int kPromptCount = 7;
    int promptBarBg = -1;
    int promptBarLine = -1;
    int promptKeyBg[kPromptCount]{};
    int promptKeyText[kPromptCount]{};
    int promptLabelText[kPromptCount]{};
    int toastBg = -1;
    int toastAccent = -1;
    int toastText = -1;
};

PhotoModeUiLayout g_layout{};

// ============================================================================
// Runtime Synchronization & Hook State (Zero thread_local!)
// ============================================================================

SRWLOCK g_stateLock = SRWLOCK_INIT;
PhotoModeUiViewModel g_viewModel{};
char g_toastText[128]{};
int64_t g_toastExpireQpc = 0;
int64_t g_qpcFreq = 0;

SRWLOCK g_blueprintLock = SRWLOCK_INIT;
std::unordered_map<uintptr_t, uintptr_t> g_patchedHudBlueprints;

std::atomic<bool> g_installed{false};
std::atomic<bool> g_shuttingDown{false};
std::atomic<int32_t> g_activeHookCalls{0};
std::atomic<bool> g_uiActive{false};
std::atomic<bool> g_currentHudIsCop{false};
std::atomic<void*> g_photoModeScreenEntity{nullptr};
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

bool HasActiveToastLocked(int64_t nowQpc, char (&outBuf)[128], float& outFadeAlpha) noexcept {
    outBuf[0] = '\0';
    outFadeAlpha = 0.0f;
    if (g_toastExpireQpc <= 0 || nowQpc >= g_toastExpireQpc || g_toastText[0] == '\0' || g_qpcFreq <= 0) {
        return false;
    }
    const double remainSec = static_cast<double>(g_toastExpireQpc - nowQpc) / static_cast<double>(g_qpcFreq);
    outFadeAlpha = (remainSec < 0.35) ? std::clamp(static_cast<float>(remainSec / 0.35), 0.0f, 1.0f) : 1.0f;
    std::snprintf(outBuf, sizeof(outBuf), "%s", g_toastText);
    return true;
}

void ClearAllLiveEntities() noexcept {
    for (size_t i = 0; i < g_slotCount && i < kMaxUiSlots; ++i) {
        g_slots[i].liveEntity.store(nullptr, std::memory_order_release);
    }
}

// ============================================================================
// Resident Font & Texture Mapping Harvester (From RacerHUD / CopHUD)
// ============================================================================

struct HarvestedHudResources {
    void* fontTitle    = nullptr;
    void* fontSubtitle = nullptr;
    void* fontBody     = nullptr;
    void* fontFallback = nullptr;
    void* textureMappingsArr = nullptr; // Direct pointer to resident fb::RefArray<UITextureMappingAsset>
};

void HarvestFontsRecursive(
    uintptr_t widgetBpAddr,
    uintptr_t widgetRefVft,
    uintptr_t textFieldVft,
    int depth,
    std::unordered_set<uintptr_t>& visited,
    HarvestedHudResources& out) {
    if (depth > 4 || !IsPlausibleAddr(widgetBpAddr) || !visited.insert(widgetBpAddr).second) {
        return;
    }

    uintptr_t rootObj = 0;
    if (!SafeReadPtr(widgetBpAddr + 0x40, rootObj) || !IsPlausibleAddr(rootObj)) {
        return;
    }

    // Grab resident TextureMappings array from the root HUD widget (or first child with mappings)
    if (!out.textureMappingsArr) {
        uintptr_t mappingsPtr = 0;
        int32_t mappingCount = 0;
        if (SafeReadPtr(rootObj + 0x28, mappingsPtr) && IsPlausibleAddr(mappingsPtr) &&
            SafeReadI32(mappingsPtr - sizeof(int32_t), mappingCount) &&
            mappingCount > 0 && mappingCount < 128) {
            out.textureMappingsArr = reinterpret_cast<void*>(mappingsPtr);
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

            if (elemVft == widgetRefVft) {
                uintptr_t childBp = 0;
                if (SafeReadPtr(elemAddr + 0x18, childBp) && IsPlausibleAddr(childBp)) {
                    HarvestFontsRecursive(childBp, widgetRefVft, textFieldVft, depth + 1, visited, out);
                }
                continue;
            }

            if (elemVft == textFieldVft) {
                uintptr_t fontPtr = 0;
                const char* fontName = nullptr;
                if (SafeReadPtr(elemAddr + 0x100, fontPtr) && IsPlausibleAddr(fontPtr) &&
                    SafeReadCStr(fontPtr + 0x10, fontName) && fontName && fontName[0] != '\0') {
                    void* f = reinterpret_cast<void*>(fontPtr);
                    if (!out.fontFallback) {
                        out.fontFallback = f;
                    }
                    if (!out.fontTitle &&
                        (ContainsIgnoreCase(fontName, "FrontEndTitle") ||
                         ContainsIgnoreCase(fontName, "Title"))) {
                        out.fontTitle = f;
                    }
                    if (!out.fontSubtitle &&
                        (ContainsIgnoreCase(fontName, "FrontEndSubtitle") ||
                         ContainsIgnoreCase(fontName, "FrontEndButtons") ||
                         ContainsIgnoreCase(fontName, "SubTitle"))) {
                        out.fontSubtitle = f;
                    }
                    if (!out.fontBody &&
                        (ContainsIgnoreCase(fontName, "FrontEndButtons") ||
                         ContainsIgnoreCase(fontName, "Body") ||
                         ContainsIgnoreCase(fontName, "Small") ||
                         ContainsIgnoreCase(fontName, "Units"))) {
                        out.fontBody = f;
                    }
                }
            }
        }
    }
}

void FinalizeHarvestedFonts(HarvestedHudResources& res) noexcept {
    if (!res.fontBody) {
        res.fontBody = res.fontSubtitle ? res.fontSubtitle : (res.fontTitle ? res.fontTitle : res.fontFallback);
    }
    if (!res.fontSubtitle) {
        res.fontSubtitle = res.fontBody ? res.fontBody : res.fontFallback;
    }
    if (!res.fontTitle) {
        res.fontTitle = res.fontSubtitle ? res.fontSubtitle : res.fontFallback;
    }
}

void* ResolveFontForTier(const HarvestedHudResources& res, uint8_t tier) noexcept {
    if (tier == 2) return res.fontTitle;
    if (tier == 1) return res.fontSubtitle;
    return res.fontBody;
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
    bool visible) noexcept {
    const char* const emptyStr = GetEmptyFbCString();
    *reinterpret_cast<uintptr_t*>(addr + 0x00) = vft;
    PinDataContainerRefCount(reinterpret_cast<void*>(addr));
    *reinterpret_cast<uint32_t*>(addr + 0x10) = 0x02000000U; // EntityData::Flags
    *reinterpret_cast<const char**>(addr + 0x18) = (instName && instName[0] != '\0') ? instName : emptyStr;
    // UIElementTransform: Rotation=(0,0,0), RotationPivot=(0.5, 0.0, 0.5), Z=0, PropertyName=""
    *reinterpret_cast<float*>(addr + 0x30) = 0.5f;
    *reinterpret_cast<float*>(addr + 0x38) = 0.5f;
    *reinterpret_cast<const char**>(addr + 0x48) = emptyStr;
    // UIElementColor: white (1,1,1,1), PropertyName=""
    *reinterpret_cast<float*>(addr + 0x50) = 1.0f;
    *reinterpret_cast<float*>(addr + 0x54) = 1.0f;
    *reinterpret_cast<float*>(addr + 0x58) = 1.0f;
    *reinterpret_cast<float*>(addr + 0x60) = 1.0f;
    *reinterpret_cast<const char**>(addr + 0x68) = emptyStr;
    // InstanceNameHash, Size, LayoutMode(AnchorOffset=0), Offset, Anchor(0,0)
    *reinterpret_cast<uint32_t*>(addr + 0x90) = Fnv1Hash32(instName);
    *reinterpret_cast<float*>(addr + 0x94) = w;
    *reinterpret_cast<float*>(addr + 0x98) = h;
    *reinterpret_cast<int32_t*>(addr + 0x9C) = 0; // UILayoutMode_AnchorOffset
    *reinterpret_cast<float*>(addr + 0xA0) = x;
    *reinterpret_cast<float*>(addr + 0xA4) = y;
    *reinterpret_cast<float*>(addr + 0xA8) = 0.0f;
    *reinterpret_cast<float*>(addr + 0xAC) = 0.0f;
    *reinterpret_cast<uint8_t*>(addr + 0xC8) = visible ? 1 : 0;
}

void InitRaceUIElementPart(uintptr_t addr, RgbColor tint, float alpha) noexcept {
    // Tint (+0xD0), Scale (+0xE0 = {1,1,1}), Alpha (+0xF0), BlendMode (+0xF4 = AlphaBlend)
    *reinterpret_cast<float*>(addr + 0xD0) = tint.r;
    *reinterpret_cast<float*>(addr + 0xD4) = tint.g;
    *reinterpret_cast<float*>(addr + 0xD8) = tint.b;
    *reinterpret_cast<float*>(addr + 0xE0) = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE4) = 1.0f;
    *reinterpret_cast<float*>(addr + 0xE8) = 1.0f;
    *reinterpret_cast<float*>(addr + 0xF0) = alpha;
    *reinterpret_cast<int32_t*>(addr + 0xF4) = kBlendAlpha;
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
    g_slots[idx].kind = kind;
    g_slots[idx].textBuf[0] = '\0';
    outDataPtr = ptr;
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
    bool visible = true) noexcept {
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
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible);
    InitRaceUIElementPart(addr, tint, alpha);

    s.lastVisible = visible;
    s.lastOffsetX = x;
    s.lastOffsetY = y;
    s.lastSizeX   = w;
    s.lastSizeY   = h;
    s.lastTint    = tint;
    s.lastAlpha   = alpha;
    layerElems.push_back(ptr);
    return idx;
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
    bool visible = true) noexcept {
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
    InitUIElementBase(addr, vft, s.nameBuf, x, y, w, h, visible);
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
    InitUIElementBase(addr, vft, s.nameBuf, 0.0f, 138.0f, 1920.0f, 804.0f, false);
    // LetterBox reads UIElementEntityData::Color (+0x50..+0x60) directly -> dark cinema bars
    *reinterpret_cast<float*>(addr + 0x50) = 0.0f;
    *reinterpret_cast<float*>(addr + 0x54) = 0.0f;
    *reinterpret_cast<float*>(addr + 0x58) = 0.0f;
    *reinterpret_cast<float*>(addr + 0x60) = 0.94f;
    // RaceUIElementLetterBoxEntityData: PortionToDraw (+0xD0), DrawSides (+0xD4)
    *reinterpret_cast<float*>(addr + 0xD0) = 0.0f;
    *reinterpret_cast<uint8_t*>(addr + 0xD4) = 0;

    s.lastVisible = false;
    s.lastOffsetX = 0.0f;
    s.lastOffsetY = 138.0f;
    s.lastSizeX   = 1920.0f;
    s.lastSizeY   = 804.0f;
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
    // UIElementInclusionSettings (+0x28): CustomInclusionCritera MUST be valid empty fb::Array, not nullptr
    *reinterpret_cast<void**>(addr + 0x28)       = GetEmptyFbArray();
    *reinterpret_cast<uint32_t*>(addr + 0x30)    = 0x01010101U; // SP, MP, Win32, Xenon
    *reinterpret_cast<uint32_t*>(addr + 0x34)    = 0x01010101U; // Ps3, Gen4a, Gen4b, SD
    *reinterpret_cast<uint8_t*>(addr + 0x38)     = 1;           // HD
    *reinterpret_cast<const char**>(addr + 0x50) = emptyStr;
    *reinterpret_cast<const char**>(addr + 0x58) = emptyStr;
    *reinterpret_cast<uint8_t*>(addr + 0x60)     = 1; // Visible
    return layer;
}

// Updates resident FontStyle* & TextureMappings* pointers if HUD compartment reloaded
void RefreshBlueprintResources(const HarvestedHudResources& res) noexcept {
    if (!g_layout.built) {
        return;
    }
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
    g_slotCount = 0;

    // ------------------------------------------------------------------------
    // Layer 1: Composition Guides (Rule of Thirds, Golden Ratio, 2.39:1, 4:5)
    // ------------------------------------------------------------------------
    std::vector<void*> layer1Elems;
    g_layout.letterBox    = CreateLetterBoxElement(layer1Elems, "pm_letterbox");
    g_layout.gridLines[0] = CreateFillElement(layer1Elems, "pm_grid_v1", 640.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.36f, false);
    g_layout.gridLines[1] = CreateFillElement(layer1Elems, "pm_grid_v2", 1280.0f, 0.0f, 2.0f, 1080.0f, kColorWhite, 0.36f, false);
    g_layout.gridLines[2] = CreateFillElement(layer1Elems, "pm_grid_h1", 0.0f, 360.0f, 1920.0f, 2.0f, kColorWhite, 0.36f, false);
    g_layout.gridLines[3] = CreateFillElement(layer1Elems, "pm_grid_h2", 0.0f, 720.0f, 1920.0f, 2.0f, kColorWhite, 0.36f, false);
    void* layer1 = CreateLayerData("PM_Layer_Guides", layer1Elems);

    // ------------------------------------------------------------------------
    // Layer 2: Center Target Reticle & Optical Prime Zoom Bar
    // ------------------------------------------------------------------------
    std::vector<void*> layer2Elems;
    // Crisp viewfinder corner brackets around (960, 540)
    g_layout.reticleBars[0] = CreateFillElement(layer2Elems, "pm_ret_tl_h", 890.0f, 496.0f, 22.0f, 2.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[1] = CreateFillElement(layer2Elems, "pm_ret_tl_v", 890.0f, 496.0f, 2.0f, 22.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[2] = CreateFillElement(layer2Elems, "pm_ret_tr_h", 1008.0f, 496.0f, 22.0f, 2.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[3] = CreateFillElement(layer2Elems, "pm_ret_tr_v", 1028.0f, 496.0f, 2.0f, 22.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[4] = CreateFillElement(layer2Elems, "pm_ret_bl_h", 890.0f, 582.0f, 22.0f, 2.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[5] = CreateFillElement(layer2Elems, "pm_ret_bl_v", 890.0f, 562.0f, 2.0f, 22.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[6] = CreateFillElement(layer2Elems, "pm_ret_br_h", 1008.0f, 582.0f, 22.0f, 2.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[7] = CreateFillElement(layer2Elems, "pm_ret_br_v", 1028.0f, 562.0f, 2.0f, 22.0f, kColorWhite, 0.72f, true);
    g_layout.reticleBars[8] = CreateFillElement(layer2Elems, "pm_ret_c_h",  954.0f, 539.0f, 12.0f, 2.0f, kColorWhite, 0.55f, true);
    g_layout.reticleBars[9] = CreateFillElement(layer2Elems, "pm_ret_c_v",  959.0f, 534.0f, 2.0f, 12.0f, kColorWhite, 0.55f, true);

    // Top-center optical prime scale bar (520..1400, width 880)
    g_layout.primeBarBg      = CreateFillElement(layer2Elems, "pm_prime_bg", 520.0f, 34.0f, 880.0f, 58.0f, kColorPanelBg, 0.80f, true);
    g_layout.primeBarAccent  = CreateFillElement(layer2Elems, "pm_prime_accent", 520.0f, 34.0f, 880.0f, 3.0f, kAccentRacer, 0.96f, true);
    g_layout.primeBarDivider = CreateFillElement(layer2Elems, "pm_prime_div", 520.0f, 92.0f, 880.0f, 1.0f, kColorWhite, 0.16f, true);

    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        const float cx = 564.0f + static_cast<float>(i) * 72.0f + 36.0f;
        char nTick[32]{};
        char nLbl[32]{};
        std::snprintf(nTick, sizeof(nTick), "pm_ptick_%d", i);
        std::snprintf(nLbl, sizeof(nLbl), "pm_plbl_%d", i);
        g_layout.primeTicks[i] = CreateFillElement(
            layer2Elems, nTick, cx - 1.0f, 44.0f, 2.0f, 8.0f, kColorMutedGrey, 0.75f, true);
        g_layout.primeLabels[i] = CreateTextElement(
            layer2Elems, res, 0, nLbl, kPrimeLabels[i],
            cx - 32.0f, 54.0f, 64.0f, 28.0f, kAlignCenter, kColorMutedGrey, 0.88f, true);
    }
    // Sliding active prime indicator (base at index 0; shifted live via entity+0x60 PositionOffset.x)
    g_layout.primeHighlight = CreateFillElement(
        layer2Elems, "pm_prime_hl", 572.0f, 86.0f, 56.0f, 4.0f, kAccentRacer, 1.0f, true);

    // Live telemetry strip below prime bar (y = 94, h = 36)
    g_layout.telemetryBg       = CreateFillElement(layer2Elems, "pm_tel_bg", 520.0f, 94.0f, 880.0f, 36.0f, kColorScrimBg, 0.72f, true);
    g_layout.telemetryFocal    = CreateTextElement(layer2Elems, res, 1, "pm_tel_focal", "35mm  |  ORBIT", 536.0f, 94.0f, 210.0f, 36.0f, kAlignLeft, kColorWhite, 0.96f, true);
    g_layout.telemetryAperture = CreateTextElement(layer2Elems, res, 0, "pm_tel_ap", "DOF OFF", 756.0f, 94.0f, 140.0f, 36.0f, kAlignCenter, kColorLightGrey, 0.92f, true);
    g_layout.telemetryFocus    = CreateTextElement(layer2Elems, res, 0, "pm_tel_foc", "AF 4.2m", 906.0f, 94.0f, 160.0f, 36.0f, kAlignCenter, kColorLightGrey, 0.92f, true);
    g_layout.telemetryRollEv   = CreateTextElement(layer2Elems, res, 0, "pm_tel_ev", "0.0 deg  0.0 EV", 1072.0f, 94.0f, 200.0f, 36.0f, kAlignCenter, kColorLightGrey, 0.92f, true);
    g_layout.pauseBadgeBg      = CreateFillElement(layer2Elems, "pm_badge_bg", 1282.0f, 99.0f, 106.0f, 26.0f, kAccentRacer, 0.92f, true);
    g_layout.pauseBadgeText    = CreateTextElement(layer2Elems, res, 0, "pm_badge_txt", "ID_RU_PHOTO_MODE_BADGE_PAUSED", 1282.0f, 99.0f, 106.0f, 26.0f, kAlignCenter, kColorWhite, 1.0f, true);
    void* layer2 = CreateLayerData("PM_Layer_Reticle", layer2Elems);

    // ------------------------------------------------------------------------
    // Layer 3: 4-Tab Effects Drawer (Rivals 778x64 row geometry)
    // ------------------------------------------------------------------------
    std::vector<void*> layer3Elems;
    g_layout.drawerBg     = CreateFillElement(layer3Elems, "pm_drw_bg", 52.0f, 148.0f, 780.0f, 768.0f, kColorPanelBg, 0.85f, true);
    g_layout.drawerAccent = CreateFillElement(layer3Elems, "pm_drw_acc", 52.0f, 148.0f, 780.0f, 3.0f, kAccentRacer, 1.0f, true);
    g_layout.drawerTitle  = CreateTextElement(layer3Elems, res, 2, "pm_drw_title", "ID_RU_PHOTO_MODE", 76.0f, 158.0f, 420.0f, 36.0f, kAlignLeft, kColorWhite, 0.98f, true);

    for (size_t t = 0; t < static_cast<size_t>(PhotoModeTab::Count); ++t) {
        char nTab[32]{};
        std::snprintf(nTab, sizeof(nTab), "pm_tab_%zu", t);
        g_layout.drawerTabText[t] = CreateTextElement(
            layer3Elems, res, 1, nTab, kTabLabels[t],
            52.0f + static_cast<float>(t) * 195.0f, 198.0f, 195.0f, 42.0f,
            kAlignCenter, (t == 0) ? kColorWhite : kColorMutedGrey, 0.95f, true);
    }
    g_layout.drawerTabDivider   = CreateFillElement(layer3Elems, "pm_tab_div", 52.0f, 242.0f, 780.0f, 1.0f, kColorWhite, 0.18f, true);
    g_layout.drawerTabIndicator = CreateFillElement(layer3Elems, "pm_tab_ind", 52.0f, 240.0f, 195.0f, 3.0f, kAccentRacer, 1.0f, true);

    for (int r = 0; r < PhotoModeUiViewModel::kMaxVisibleRows; ++r) {
        const float ry = 256.0f + static_cast<float>(r) * 72.0f;
        char nBg[32]{}, nAcc[32]{}, nLbl[32]{}, nVal[32]{}, nTrk[32]{}, nFil[32]{}, nZro[32]{};
        std::snprintf(nBg,  sizeof(nBg),  "pm_rbg_%d",  r);
        std::snprintf(nAcc, sizeof(nAcc), "pm_racc_%d", r);
        std::snprintf(nLbl, sizeof(nLbl), "pm_rlbl_%d", r);
        std::snprintf(nVal, sizeof(nVal), "pm_rval_%d", r);
        std::snprintf(nTrk, sizeof(nTrk), "pm_rtrk_%d", r);
        std::snprintf(nFil, sizeof(nFil), "pm_rfil_%d", r);
        std::snprintf(nZro, sizeof(nZro), "pm_rzro_%d", r);

        auto& slot = g_layout.drawerRows[r];
        slot.bg        = CreateFillElement(layer3Elems, nBg, 53.0f, ry, 770.0f, 64.0f, kColorRowIdle, 0.55f, false);
        slot.accentBar = CreateFillElement(layer3Elems, nAcc, 53.0f, ry, 5.0f, 64.0f, kAccentRacer, 1.0f, false);
        slot.label     = CreateTextElement(layer3Elems, res, 1, nLbl, "", 76.0f, ry, 420.0f, 64.0f, kAlignLeft, kColorLightGrey, 0.95f, false);
        slot.value     = CreateTextElement(layer3Elems, res, 0, nVal, "", 512.0f, ry + 2.0f, 292.0f, 40.0f, kAlignRight, kColorWhite, 0.95f, false);
        slot.track     = CreateFillElement(layer3Elems, nTrk, 580.0f, ry + 48.0f, 224.0f, 6.0f, kColorTrackBg, 0.85f, false);
        slot.fill      = CreateFillElement(layer3Elems, nFil, 580.0f, ry + 48.0f, 112.0f, 6.0f, kAccentRacer, 0.98f, false);
        slot.zeroTick  = CreateFillElement(layer3Elems, nZro, 691.0f, ry + 44.0f, 2.0f, 14.0f, kColorWhite, 0.65f, false);
    }

    g_layout.drawerScrollTrack = CreateFillElement(layer3Elems, "pm_scr_trk", 826.0f, 256.0f, 4.0f, 640.0f, kColorTrackBg, 0.55f, false);
    g_layout.drawerScrollThumb = CreateFillElement(layer3Elems, "pm_scr_thm", 826.0f, 256.0f, 4.0f, 240.0f, kAccentRacer, 0.95f, false);
    void* layer3 = CreateLayerData("PM_Layer_Drawer", layer3Elems);

    // ------------------------------------------------------------------------
    // Layer 4: Controls Overlay Card (Right-Docked)
    // ------------------------------------------------------------------------
    std::vector<void*> layer4Elems;
    g_layout.controlsBg      = CreateFillElement(layer4Elems, "pm_ctl_bg", 1280.0f, 148.0f, 588.0f, 584.0f, kColorPanelBg, 0.85f, false);
    g_layout.controlsAccent  = CreateFillElement(layer4Elems, "pm_ctl_acc", 1280.0f, 148.0f, 588.0f, 3.0f, kAccentRacer, 1.0f, false);
    g_layout.controlsTitle   = CreateTextElement(layer4Elems, res, 1, "pm_ctl_title", "ID_RU_PHOTO_MODE_CTRL_TITLE", 1304.0f, 160.0f, 540.0f, 38.0f, kAlignLeft, kColorWhite, 0.96f, false);
    g_layout.controlsDivider = CreateFillElement(layer4Elems, "pm_ctl_div", 1304.0f, 204.0f, 540.0f, 1.0f, kColorWhite, 0.18f, false);

    for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
        const float cy = 216.0f + static_cast<float>(i) * 50.0f;
        char nKBg[32]{}, nKTxt[32]{}, nDTxt[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_ckbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_cktx_%d", i);
        std::snprintf(nDTxt, sizeof(nDTxt), "pm_cdtx_%d", i);
        g_layout.controlsKeyBg[i]    = CreateFillElement(layer4Elems, nKBg, 1304.0f, cy + 6.0f, 188.0f, 30.0f, kColorKeycapBg, 0.88f, false);
        g_layout.controlsKeyText[i]  = CreateTextElement(layer4Elems, res, 0, nKTxt, "", 1304.0f, cy, 188.0f, 42.0f, kAlignCenter, kColorWhite, 0.96f, false);
        g_layout.controlsDescText[i] = CreateTextElement(layer4Elems, res, 0, nDTxt, "", 1506.0f, cy, 342.0f, 42.0f, kAlignLeft, kColorLightGrey, 0.92f, false);
    }
    void* layer4 = CreateLayerData("PM_Layer_Controls", layer4Elems);

    // ------------------------------------------------------------------------
    // Layer 5: Bottom Button Prompt Bar & Timed Toast Banner
    // ------------------------------------------------------------------------
    std::vector<void*> layer5Elems;
    g_layout.promptBarBg   = CreateFillElement(layer5Elems, "pm_prm_bg", 0.0f, 1004.0f, 1920.0f, 76.0f, kColorScrimBg, 0.84f, true);
    g_layout.promptBarLine = CreateFillElement(layer5Elems, "pm_prm_ln", 0.0f, 1004.0f, 1920.0f, 1.0f, kColorWhite, 0.16f, true);

    constexpr const char* kPromptSids[PhotoModeUiLayout::kPromptCount] = {
        "ID_RU_PHOTO_MODE_PROMPT_SNAP",
        "ID_RU_PHOTO_MODE_PROMPT_EFFECTS",
        "ID_RU_PHOTO_MODE_PROMPT_CONTROLS",
        "ID_RU_PHOTO_MODE_PROMPT_HIDE_UI",
        "ID_RU_PHOTO_MODE_PROMPT_PAUSE",
        "ID_RU_PHOTO_MODE_PROMPT_RESET",
        "ID_RU_PHOTO_MODE_PROMPT_EXIT",
    };
    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        const float px = 44.0f + static_cast<float>(i) * 264.0f;
        char nKBg[32]{}, nKTxt[32]{}, nLbl[32]{};
        std::snprintf(nKBg,  sizeof(nKBg),  "pm_pkbg_%d", i);
        std::snprintf(nKTxt, sizeof(nKTxt), "pm_pktx_%d", i);
        std::snprintf(nLbl,  sizeof(nLbl),  "pm_plb_%d",  i);
        g_layout.promptKeyBg[i]     = CreateFillElement(layer5Elems, nKBg, px, 1025.0f, 68.0f, 32.0f, (i == 0) ? kAccentRacer : kColorKeycapBg, 0.92f, true);
        g_layout.promptKeyText[i]   = CreateTextElement(layer5Elems, res, 0, nKTxt, "", px, 1025.0f, 68.0f, 32.0f, kAlignCenter, kColorWhite, 0.98f, true);
        g_layout.promptLabelText[i] = CreateTextElement(layer5Elems, res, 0, nLbl, kPromptSids[i], px + 76.0f, 1025.0f, 180.0f, 32.0f, kAlignLeft, kColorLightGrey, 0.94f, true);
    }

    // Toast banner (centered above bottom prompt bar; visible independently for Quick Snapshot)
    g_layout.toastBg     = CreateFillElement(layer5Elems, "pm_tst_bg", 640.0f, 934.0f, 640.0f, 52.0f, kColorPanelBg, 0.90f, false);
    g_layout.toastAccent = CreateFillElement(layer5Elems, "pm_tst_ac", 640.0f, 934.0f, 5.0f, 52.0f, kAccentRacer, 1.0f, false);
    g_layout.toastText   = CreateTextElement(layer5Elems, res, 1, "pm_tst_tx", "", 660.0f, 934.0f, 604.0f, 52.0f, kAlignCenter, kColorWhite, 0.98f, false);
    void* layer5 = CreateLayerData("PM_Layer_Prompts", layer5Elems);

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

    log::Info("PhotoModeUI: built 100%% native Frostbite UIWidgetBlueprint (%zu RaceUIElement slots across 5 layers).", g_slotCount);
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
    if (s.lastOffsetX == x && s.lastOffsetY == y && s.lastSizeX == w && s.lastSizeY == h) {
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
    if (s.lastPosOffX != dx || s.lastPosOffY != dy) {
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
    const bool changed =
        (std::fabs(s.lastTint.r - tint.r) > 0.002f) ||
        (std::fabs(s.lastTint.g - tint.g) > 0.002f) ||
        (std::fabs(s.lastTint.b - tint.b) > 0.002f) ||
        (std::fabs(s.lastAlpha - alpha) > 0.002f);
    if (!changed) {
        return;
    }
    const auto dAddr = reinterpret_cast<uintptr_t>(s.dataPtr);
    *reinterpret_cast<float*>(dAddr + 0xD0) = tint.r;
    *reinterpret_cast<float*>(dAddr + 0xD4) = tint.g;
    *reinterpret_cast<float*>(dAddr + 0xD8) = tint.b;
    *reinterpret_cast<float*>(dAddr + 0xF0) = alpha;
    s.lastTint  = tint;
    s.lastAlpha = alpha;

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
        *reinterpret_cast<float*>(dAddr + 0xD0) = 0.0f;
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;
        SetSlotVisible(slotIdx, false);
        return;
    }
    if (guide == CompositionGuide::Cinemascope239) {
        // 2.39:1 on 1920x1080 -> active inner height 804px (138px bars top & bottom)
        SetSlotRect(slotIdx, 0.0f, 138.0f, 1920.0f, 804.0f);
        *reinterpret_cast<float*>(dAddr + 0xD0) = 1.0f; // PortionToDraw
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 0;  // DrawSides = false
    } else {
        // 4:5 vertical on 1920x1080 -> active inner width 864px (528px bars left & right)
        SetSlotRect(slotIdx, 528.0f, 0.0f, 864.0f, 1080.0f);
        *reinterpret_cast<float*>(dAddr + 0xD0) = 1.0f; // PortionToDraw
        *reinterpret_cast<uint8_t*>(dAddr + 0xD4) = 1;  // DrawSides = true
    }
    SetSlotVisible(slotIdx, true);
}

void HideAllPhotoModeLayersExceptToast() noexcept {
    // Layer 1
    SetLetterBoxMode(g_layout.letterBox, CompositionGuide::Off, false);
    for (int id : g_layout.gridLines) SetSlotVisible(id, false);
    // Layer 2
    for (int id : g_layout.reticleBars) SetSlotVisible(id, false);
    SetSlotVisible(g_layout.primeBarBg, false);
    SetSlotVisible(g_layout.primeBarAccent, false);
    SetSlotVisible(g_layout.primeBarDivider, false);
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.primeTicks[i], false);
        SetSlotVisible(g_layout.primeLabels[i], false);
    }
    SetSlotVisible(g_layout.primeHighlight, false);
    SetSlotVisible(g_layout.telemetryBg, false);
    SetSlotVisible(g_layout.telemetryFocal, false);
    SetSlotVisible(g_layout.telemetryAperture, false);
    SetSlotVisible(g_layout.telemetryFocus, false);
    SetSlotVisible(g_layout.telemetryRollEv, false);
    SetSlotVisible(g_layout.pauseBadgeBg, false);
    SetSlotVisible(g_layout.pauseBadgeText, false);
    // Layer 3
    SetSlotVisible(g_layout.drawerBg, false);
    SetSlotVisible(g_layout.drawerAccent, false);
    SetSlotVisible(g_layout.drawerTitle, false);
    for (int id : g_layout.drawerTabText) SetSlotVisible(id, false);
    SetSlotVisible(g_layout.drawerTabDivider, false);
    SetSlotVisible(g_layout.drawerTabIndicator, false);
    SetSlotVisible(g_layout.drawerScrollTrack, false);
    SetSlotVisible(g_layout.drawerScrollThumb, false);
    for (const auto& r : g_layout.drawerRows) {
        SetSlotVisible(r.bg, false);
        SetSlotVisible(r.accentBar, false);
        SetSlotVisible(r.label, false);
        SetSlotVisible(r.value, false);
        SetSlotVisible(r.track, false);
        SetSlotVisible(r.fill, false);
        SetSlotVisible(r.zeroTick, false);
    }
    // Layer 4
    SetSlotVisible(g_layout.controlsBg, false);
    SetSlotVisible(g_layout.controlsAccent, false);
    SetSlotVisible(g_layout.controlsTitle, false);
    SetSlotVisible(g_layout.controlsDivider, false);
    for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
        SetSlotVisible(g_layout.controlsKeyBg[i], false);
        SetSlotVisible(g_layout.controlsKeyText[i], false);
        SetSlotVisible(g_layout.controlsDescText[i], false);
    }
    // Layer 5 prompts
    SetSlotVisible(g_layout.promptBarBg, false);
    SetSlotVisible(g_layout.promptBarLine, false);
    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        SetSlotVisible(g_layout.promptKeyBg[i], false);
        SetSlotVisible(g_layout.promptKeyText[i], false);
        SetSlotVisible(g_layout.promptLabelText[i], false);
    }
}

void ApplyToastOnly(const char* toastMsg, float fadeAlpha, RgbColor accent) noexcept {
    const bool show = (toastMsg != nullptr && toastMsg[0] != '\0' && fadeAlpha > 0.01f);
    SetSlotVisible(g_layout.toastBg, show);
    SetSlotVisible(g_layout.toastAccent, show);
    SetSlotVisible(g_layout.toastText, show);
    if (show) {
        SetSlotColor(g_layout.toastBg, kColorPanelBg, 0.90f * fadeAlpha);
        SetSlotColor(g_layout.toastAccent, accent, fadeAlpha);
        SetSlotColor(g_layout.toastText, kColorWhite, fadeAlpha);
        SetSlotText(g_layout.toastText, toastMsg);
    }
}

void ApplyLiveVisualsToEntities(
    const PhotoModeUiViewModel& vm,
    bool hasToast,
    const char* toastMsg,
    float toastFadeAlpha) noexcept {
    if (!g_layout.built) {
        return;
    }

    const RgbColor accent = vm.isCopFaction ? kAccentCop : kAccentRacer;

    if (!vm.active) {
        HideAllPhotoModeLayersExceptToast();
        ApplyToastOnly(hasToast ? toastMsg : "", toastFadeAlpha, accent);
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
        SetSlotRect(g_layout.gridLines[0], std::round(1920.0f * ratioA), 0.0f, 2.0f, 1080.0f);
        SetSlotRect(g_layout.gridLines[1], std::round(1920.0f * ratioB), 0.0f, 2.0f, 1080.0f);
        SetSlotRect(g_layout.gridLines[2], 0.0f, std::round(1080.0f * ratioA), 1920.0f, 2.0f);
        SetSlotRect(g_layout.gridLines[3], 0.0f, std::round(1080.0f * ratioB), 1920.0f, 2.0f);
    }
    for (int id : g_layout.gridLines) {
        SetSlotVisible(id, showGrid);
    }

    const bool showHudChrome = !vm.hideUi;

    // ------------------------------------------------------------------------
    // Layer 2: Center Target Reticle & Optical Prime Zoom Bar
    // ------------------------------------------------------------------------
    for (int id : g_layout.reticleBars) {
        SetSlotVisible(id, showHudChrome);
    }
    SetSlotVisible(g_layout.primeBarBg, showHudChrome);
    SetSlotVisible(g_layout.primeBarAccent, showHudChrome);
    SetSlotVisible(g_layout.primeBarDivider, showHudChrome);
    SetSlotVisible(g_layout.primeHighlight, showHudChrome);
    SetSlotVisible(g_layout.telemetryBg, showHudChrome);
    SetSlotVisible(g_layout.telemetryFocal, showHudChrome);
    SetSlotVisible(g_layout.telemetryAperture, showHudChrome);
    SetSlotVisible(g_layout.telemetryFocus, showHudChrome);
    SetSlotVisible(g_layout.telemetryRollEv, showHudChrome);
    SetSlotVisible(g_layout.pauseBadgeBg, showHudChrome);
    SetSlotVisible(g_layout.pauseBadgeText, showHudChrome);

    const int primeIdx = std::clamp(vm.activePrimeIndex, 0, PhotoModeUiViewModel::kPrimeCount - 1);
    for (int i = 0; i < PhotoModeUiViewModel::kPrimeCount; ++i) {
        SetSlotVisible(g_layout.primeTicks[i], showHudChrome);
        SetSlotVisible(g_layout.primeLabels[i], showHudChrome);
        if (showHudChrome) {
            const bool isSel = (i == primeIdx);
            SetSlotColor(g_layout.primeTicks[i], isSel ? accent : kColorMutedGrey, isSel ? 1.0f : 0.65f);
            SetSlotColor(g_layout.primeLabels[i], isSel ? kColorWhite : kColorMutedGrey, isSel ? 1.0f : 0.72f);
        }
    }

    if (showHudChrome) {
        SetSlotColor(g_layout.primeBarAccent, accent, 0.96f);
        SetSlotColor(g_layout.primeHighlight, accent, 1.0f);
        SetSlotPositionOffset(g_layout.primeHighlight, static_cast<float>(primeIdx) * 72.0f, 0.0f);

        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%.0fmm  |  %s", vm.focalLengthMm, vm.isFreeFlyMode ? "FREE-FLY" : "ORBIT");
        SetSlotText(g_layout.telemetryFocal, buf);

        if (vm.dofEnabled && vm.fStop > 0.0f) {
            if (vm.fStop >= 10.0f) {
                std::snprintf(buf, sizeof(buf), "f/%.0f", vm.fStop);
            } else {
                std::snprintf(buf, sizeof(buf), "f/%.1f", vm.fStop);
            }
            SetSlotText(g_layout.telemetryAperture, buf);
            SetSlotColor(g_layout.telemetryAperture, kColorWhite, 0.96f);
        } else {
            SetSlotText(g_layout.telemetryAperture, "DOF OFF");
            SetSlotColor(g_layout.telemetryAperture, kColorMutedGrey, 0.85f);
        }

        std::snprintf(buf, sizeof(buf), "%s %.1fm", vm.autoFocus ? "AF" : "MF", std::max(0.1f, vm.focusDistanceMeters));
        SetSlotText(g_layout.telemetryFocus, buf);

        std::snprintf(buf, sizeof(buf), "%+.1f deg   %+.1f EV", vm.rollDegrees, vm.exposureEv);
        SetSlotText(g_layout.telemetryRollEv, buf);

        const bool pausedVisual = vm.isWorldPaused && !vm.isLiveOnlineSession;
        SetSlotColor(g_layout.pauseBadgeBg, pausedVisual ? accent : kAccentLiveAmber, 0.94f);
        SetSlotText(
            g_layout.pauseBadgeText,
            pausedVisual ? "ID_RU_PHOTO_MODE_BADGE_PAUSED" : "ID_RU_PHOTO_MODE_BADGE_LIVE");
    }

    // ------------------------------------------------------------------------
    // Layer 3: 4-Tab Effects Drawer
    // ------------------------------------------------------------------------
    const bool showDrawer = showHudChrome && vm.showEffectsDrawer;
    SetSlotVisible(g_layout.drawerBg, showDrawer);
    SetSlotVisible(g_layout.drawerAccent, showDrawer);
    SetSlotVisible(g_layout.drawerTitle, showDrawer);
    SetSlotVisible(g_layout.drawerTabDivider, showDrawer);
    SetSlotVisible(g_layout.drawerTabIndicator, showDrawer);

    const int tabIdx = std::clamp(static_cast<int>(vm.activeTab), 0, static_cast<int>(PhotoModeTab::Count) - 1);
    for (int t = 0; t < static_cast<int>(PhotoModeTab::Count); ++t) {
        SetSlotVisible(g_layout.drawerTabText[t], showDrawer);
        if (showDrawer) {
            SetSlotColor(g_layout.drawerTabText[t], (t == tabIdx) ? kColorWhite : kColorMutedGrey, (t == tabIdx) ? 1.0f : 0.78f);
        }
    }

    if (showDrawer) {
        SetSlotColor(g_layout.drawerAccent, accent, 1.0f);
        SetSlotColor(g_layout.drawerTabIndicator, accent, 1.0f);
        SetSlotPositionOffset(g_layout.drawerTabIndicator, static_cast<float>(tabIdx) * 195.0f, 0.0f);

        const int totalRows = std::clamp(vm.totalRowCount, 0, PhotoModeUiViewModel::kMaxRowsPerTab);
        const int selIdx    = (totalRows > 0) ? std::clamp(vm.selectedRowIndex, 0, totalRows - 1) : 0;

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
            const float trackH = 640.0f;
            const float thumbH = std::max(48.0f, trackH * (static_cast<float>(PhotoModeUiViewModel::kMaxVisibleRows) / static_cast<float>(totalRows)));
            const float maxTop = static_cast<float>(totalRows - PhotoModeUiViewModel::kMaxVisibleRows);
            const float thumbY = 256.0f + (trackH - thumbH) * (static_cast<float>(scrollTop) / maxTop);
            SetSlotRect(g_layout.drawerScrollThumb, 826.0f, thumbY, 4.0f, thumbH);
            SetSlotColor(g_layout.drawerScrollThumb, accent, 0.95f);
        }

        for (int vis = 0; vis < PhotoModeUiViewModel::kMaxVisibleRows; ++vis) {
            const auto& slot = g_layout.drawerRows[vis];
            const int rowIdx = scrollTop + vis;
            if (rowIdx >= totalRows) {
                SetSlotVisible(slot.bg, false);
                SetSlotVisible(slot.accentBar, false);
                SetSlotVisible(slot.label, false);
                SetSlotVisible(slot.value, false);
                SetSlotVisible(slot.track, false);
                SetSlotVisible(slot.fill, false);
                SetSlotVisible(slot.zeroTick, false);
                continue;
            }

            const PhotoModeUiRow& row = vm.rows[rowIdx];
            const bool isSel      = (rowIdx == selIdx);
            const bool isDisabled = row.disabled || !row.enabled;
            const float ry = 256.0f + static_cast<float>(vis) * 72.0f;

            SetSlotVisible(slot.bg, true);
            SetSlotColor(
                slot.bg,
                isDisabled ? (isSel ? kColorRowIdle : kColorPanelBg) : (isSel ? kColorRowFocus : kColorRowIdle),
                isDisabled ? (isSel ? 0.52f : 0.34f) : (isSel ? 0.90f : 0.52f));

            SetSlotVisible(slot.accentBar, isSel);
            if (isSel) {
                SetSlotColor(slot.accentBar, isDisabled ? kColorDimGrey : accent, isDisabled ? 0.45f : 1.0f);
            }

            const RgbColor textCol = isDisabled ? kColorDimGrey : (isSel ? kColorWhite : kColorLightGrey);
            const float textAlpha  = isDisabled ? 0.45f : 0.96f;
            SetSlotVisible(slot.label, true);
            SetSlotColor(slot.label, textCol, textAlpha);
            SetSlotText(slot.label, row.label);

            const bool isSlider  = (row.kind == UiRowKind::Slider || row.kind == UiRowKind::BipolarSlider);
            const bool isBipolar = (row.kind == UiRowKind::BipolarSlider);

            char valBuf[80]{};
            if (row.kind == UiRowKind::Selector) {
                if (isDisabled) {
                    // Never show active < > selector arrows on disabled rows, even when highlighted
                    std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText);
                } else {
                    const char* leftArrow  = row.canPrev ? "< " : "  ";
                    const char* rightArrow = row.canNext ? " >" : "  ";
                    std::snprintf(valBuf, sizeof(valBuf), "%s%s%s", leftArrow, row.valueText, rightArrow);
                }
                SetSlotRect(slot.value, 512.0f, ry, 292.0f, 64.0f);
            } else if (row.kind == UiRowKind::Action) {
                std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText[0] ? row.valueText : "[ENTER]");
                SetSlotRect(slot.value, 512.0f, ry, 292.0f, 64.0f);
            } else {
                std::snprintf(valBuf, sizeof(valBuf), "%s", row.valueText);
                SetSlotRect(slot.value, 512.0f, ry + 4.0f, 292.0f, 36.0f);
            }
            SetSlotVisible(slot.value, true);
            SetSlotColor(slot.value, textCol, textAlpha);
            SetSlotText(slot.value, valBuf);

            SetSlotVisible(slot.track, isSlider);
            SetSlotVisible(slot.fill, isSlider);
            SetSlotVisible(slot.zeroTick, isBipolar);

            if (isSlider) {
                constexpr float kTrackX = 580.0f;
                constexpr float kTrackW = 224.0f;
                const float barY = ry + 48.0f;
                if (isBipolar) {
                    const float t = std::clamp(row.normalizedValue, -1.0f, 1.0f);
                    const float halfW = kTrackW * 0.5f;
                    const float centerX = kTrackX + halfW;
                    const float fillW = std::max(2.0f, std::fabs(t) * halfW);
                    const float fillX = (t >= 0.0f) ? centerX : (centerX - fillW);
                    SetSlotRect(slot.fill, fillX, barY, fillW, 6.0f);
                } else {
                    const float t = std::clamp(row.normalizedValue, 0.0f, 1.0f);
                    const float fillW = std::max(2.0f, t * kTrackW);
                    SetSlotRect(slot.fill, kTrackX, barY, fillW, 6.0f);
                }
                SetSlotColor(slot.track, isDisabled ? kColorDimGrey : kColorTrackBg, isDisabled ? 0.35f : 0.85f);
                SetSlotColor(
                    slot.fill,
                    isDisabled ? kColorDimGrey : (isSel ? accent : kColorLightGrey),
                    isDisabled ? 0.35f : 0.98f);
                if (isBipolar) {
                    SetSlotColor(slot.zeroTick, isDisabled ? kColorDimGrey : kColorWhite, isDisabled ? 0.30f : 0.65f);
                }
            }
        }
    } else {
        SetSlotVisible(g_layout.drawerScrollTrack, false);
        SetSlotVisible(g_layout.drawerScrollThumb, false);
        for (const auto& slot : g_layout.drawerRows) {
            SetSlotVisible(slot.bg, false);
            SetSlotVisible(slot.accentBar, false);
            SetSlotVisible(slot.label, false);
            SetSlotVisible(slot.value, false);
            SetSlotVisible(slot.track, false);
            SetSlotVisible(slot.fill, false);
            SetSlotVisible(slot.zeroTick, false);
        }
    }

    // ------------------------------------------------------------------------
    // Layer 4: Controls Overlay Card (Adapts live for Controller vs KB+M)
    // ------------------------------------------------------------------------
    const bool showControls = showHudChrome && vm.showControlsOverlay;
    SetSlotVisible(g_layout.controlsBg, showControls);
    SetSlotVisible(g_layout.controlsAccent, showControls);
    SetSlotVisible(g_layout.controlsTitle, showControls);
    SetSlotVisible(g_layout.controlsDivider, showControls);

    if (showControls) {
        SetSlotColor(g_layout.controlsAccent, accent, 1.0f);

        struct BindingLine {
            const char* key;
            const char* desc;
        };
        const char* stickTrigger = (vm.controllerButtonMode == 1) ? "R3" : ((vm.controllerButtonMode == 2) ? "F2" : "L3");
        const char* resetStickKey = (vm.controllerButtonMode == 1) ? "LS CLICK / B" : "RS CLICK / B";
        char entryKey[32]{};
        std::snprintf(entryKey, sizeof(entryKey), "%s HOLD / TAP", stickTrigger);

        const BindingLine kPadBindings[PhotoModeUiLayout::kControlRowCount] = {
            {"LEFT STICK",      "Move / Orbit Camera"},
            {"RIGHT STICK",     "Look / Rotate Camera"},
            {"LT / RT",         "Camera Down / Up"},
            {"LB / RB",         "Roll Left / Right"},
            {"D-PAD L / R",     "Optical Prime / Adjust"},
            {"D-PAD U / D",     "Navigate Drawer Rows"},
            {"A / Y",           "Take Snapshot / Effects"},
            {"X / VIEW",        "Hide UI / Controls"},
            {resetStickKey,     "Reset Camera / Exit"},
            {entryKey,          "Photo Mode / Quick Snap"},
        };
        const BindingLine kKbBindings[PhotoModeUiLayout::kControlRowCount] = {
            {"W A S D",         "Move / Orbit Camera"},
            {"MOUSE / ARROWS",  "Look / Rotate Camera"},
            {"Q / E",           "Camera Down / Up"},
            {"Z / C",           "Dutch Roll Left / Right"},
            {"WHEEL / - +",     "Optical Prime Zoom (mm)"},
            {"SHIFT / CTRL",    "Fast / Precision Camera"},
            {"SPACE / TAB",     "Take Snapshot / Effects"},
            {"V / H",           "Hide UI / Controls"},
            {"P / T",           "Pause World / +1 Tick"},
            {"F2 / ESC",        "Quick Snap / Exit"},
        };

        const BindingLine* activeSet = vm.usingController ? kPadBindings : kKbBindings;
        for (int i = 0; i < PhotoModeUiLayout::kControlRowCount; ++i) {
            SetSlotVisible(g_layout.controlsKeyBg[i], true);
            SetSlotVisible(g_layout.controlsKeyText[i], true);
            SetSlotVisible(g_layout.controlsDescText[i], true);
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
    // Layer 5: Bottom Button Prompt Bar & Timed Toast Banner
    // ------------------------------------------------------------------------
    SetSlotVisible(g_layout.promptBarBg, showHudChrome);
    SetSlotVisible(g_layout.promptBarLine, showHudChrome);

    const char* padPromptKeys[PhotoModeUiLayout::kPromptCount] = {
        "A", "Y", "VIEW", "X", "START", (vm.controllerButtonMode == 1) ? "LS" : "RS", "B",
    };
    constexpr const char* kKbPromptKeys[PhotoModeUiLayout::kPromptCount] = {
        "SPACE", "TAB", "H", "V", "P", "R", "ESC",
    };
    const char* const* promptKeys = vm.usingController ? padPromptKeys : kKbPromptKeys;

    for (int i = 0; i < PhotoModeUiLayout::kPromptCount; ++i) {
        SetSlotVisible(g_layout.promptKeyBg[i], showHudChrome);
        SetSlotVisible(g_layout.promptKeyText[i], showHudChrome);
        SetSlotVisible(g_layout.promptLabelText[i], showHudChrome);
        if (showHudChrome) {
            SetSlotColor(g_layout.promptKeyBg[i], (i == 0) ? accent : kColorKeycapBg, 0.94f);
            SetSlotText(g_layout.promptKeyText[i], promptKeys[i]);
        }
    }

    ApplyToastOnly(hasToast ? toastMsg : "", toastFadeAlpha, accent);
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
    uintptr_t hudWidgetBp = 0;
    bool alreadyHasPhotoScreen = false;
    for (size_t i = 0; i < objCount; ++i) {
        if (!origObjects[i]) {
            continue;
        }
        const auto objAddr = reinterpret_cast<uintptr_t>(origObjects[i]);
        uintptr_t vft = 0;
        uintptr_t childBp = 0;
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
    // (always refresh even when alreadyPatched so cross-faction Racer <-> Cop switches never hold stale fonts)
    uintptr_t widgetRefVft = fb_patch::FindVtableForClass("UIElementWidgetReferenceEntityData");
    if (widgetRefVft == 0) widgetRefVft = kVtableWidgetRefEntityData;
    uintptr_t textFieldVft = fb_patch::FindVtableForClass("RaceUIElementTextFieldEntityData");
    if (textFieldVft == 0) textFieldVft = kVtableRaceUITextFieldData;

    HarvestedHudResources res{};
    std::unordered_set<uintptr_t> visited;
    HarvestFontsRecursive(hudWidgetBp, widgetRefVft, textFieldVft, 0, visited, res);
    FinalizeHarvestedFonts(res);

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

    // Clone sibling UIScreenRenderEntityData (size 0x100) keeping ScreenData = UI/Hud/HudScreen (1920x1080)
    void* photoScreenData = CloneDataContainer(hudScreenData, 0x100);
    if (!photoScreenData) {
        return;
    }
    const auto psAddr = reinterpret_cast<uintptr_t>(photoScreenData);
    *reinterpret_cast<void**>(psAddr + 0x18)    = photoModeBp;     // Blueprint
    *reinterpret_cast<uint8_t*>(psAddr + 0x74)  = 0;               // Excluded = false
    *reinterpret_cast<int32_t*>(psAddr + 0x9C)  = kProjDefault;    // ProjectionMode = Default (2D)
    *reinterpret_cast<int32_t*>(psAddr + 0xA0)  = kPassAboveFlash; // RenderPass = AboveFlash
    *reinterpret_cast<int32_t*>(psAddr + 0xA8)  = 0;               // RenderToRootView = 0
    // Clear dynamic property/event lists using valid empty fb::Array sentinel (NEVER nullptr!
    // ClientUIScreenRenderEntity::initMembers 0x14038A1E8 & property helpers read [ptr - 4] unguarded).
    void* const emptyArr = GetEmptyFbArray();
    *reinterpret_cast<void**>(psAddr + 0xB0)    = emptyArr; // InputEvents
    *reinterpret_cast<void**>(psAddr + 0xB8)    = emptyArr; // OutputEvents
    *reinterpret_cast<void**>(psAddr + 0xC0)    = emptyArr; // InputFloatProperties
    *reinterpret_cast<void**>(psAddr + 0xC8)    = emptyArr; // InputIntProperties
    *reinterpret_cast<void**>(psAddr + 0xD0)    = emptyArr; // InputBoolProperties
    *reinterpret_cast<void**>(psAddr + 0xD8)    = emptyArr; // InputStringProperties
    *reinterpret_cast<void**>(psAddr + 0xE0)    = emptyArr; // InputTransformProperties
    *reinterpret_cast<void**>(psAddr + 0xE8)    = emptyArr; // InputVec3Properties
    *reinterpret_cast<void**>(psAddr + 0xF0)    = emptyArr; // InputVec4Properties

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
                dup.target = static_cast<fb::DataContainer*>(photoScreenData);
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
        "PhotoModeUI: injected native PhotoModeRootWidget sibling screen into %s (fonts=%s).",
        isCopHud ? "UI/Hud/Cop/CopHUD" : "UI/Hud/Racer/RacerHUD",
        res.fontBody ? "harvested" : "fallback-none");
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
    uintptr_t bpPtr = 0;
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
        float toastAlpha = 0.0f;
        const int64_t nowQpc = QueryNowQpc();
        bool hasToast = false;

        AcquireSRWLockShared(&g_stateLock);
        snap = g_viewModel;
        hasToast = HasActiveToastLocked(nowQpc, toastBuf, toastAlpha);
        ReleaseSRWLockShared(&g_stateLock);

        if (snap.hideAllForCapture) {
            return; // Completely hidden during Shutter Capture
        }
        if (!snap.active && !hasToast) {
            return; // Idle zero-cost skip during normal driving
        }
        if (snap.active && snap.hideUi && snap.guide == CompositionGuide::Off && !hasToast) {
            return; // Hide UI active with no guide or toast -> skip entire screen draw!
        }

        ApplyLiveVisualsToEntities(snap, hasToast, toastBuf, toastAlpha);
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
        // When [self + 0x49] (inRender) == 0, destroyScreen synchronously destroys m_screen (+0x40)
        // and all 182 child UIElement entities (e.g. Pause Menu Release event, Hideout/Garage, restart).
        // Evict all live entity pointers BEFORE teardown so no dangling writes can ever occur!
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
    const int64_t expire = QueryNowQpc() + static_cast<int64_t>(static_cast<double>(clampedSec) * static_cast<double>(g_qpcFreq));

    AcquireSRWLockExclusive(&g_stateLock);
    std::snprintf(g_toastText, sizeof(g_toastText), "%s", text);
    g_toastExpireQpc = expire;
    ReleaseSRWLockExclusive(&g_stateLock);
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
