// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuMod.h"
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "display/DisplayAndInputFix.h"
#include "display/Tonemapper.h"
#include "display/UnleashedShadows.h"
#include "display/Vbao.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"
#include "gameplay/DiscordRichPresence.h"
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
#include <cstring>
#include <type_traits>

namespace ru::ui::detail {

// Shared state externs declared in SettingsMenuInternal.h
SRWLOCK g_uiLock = SRWLOCK_INIT;
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::array<const void*, kSelectorKindCount> g_selectorIfaceDataPtrs{};
std::atomic<void*> g_resScaleIfaceData{nullptr};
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

// Allocator & shared scale helpers declared in SettingsMenuInternal.h
void* AllocPermanentAligned(size_t size, size_t alignment) noexcept {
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


float ScalePercentToNormalized(int scalePercent) noexcept {
    const int clamped = std::clamp(scalePercent, 50, 150);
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

float StickDeadzoneToSliderNorm(int deadzonePercent) noexcept {
    const int clamped = std::clamp(deadzonePercent, 0, 30);
    return static_cast<float>(clamped) / 30.0f;
}

namespace {

// ============================================================================
// Hooked Targets, Vtable Verification & Prologues (SettingsMenuMod-only)
// ============================================================================

constexpr uintptr_t kAddrUpdateMasterPatchParams        = 0x14075C560ULL; // .pdata 0x14075C560..0x14075C5A6
constexpr uintptr_t kAddrMasterPatchSpeakerChunkBegin   = 0x14075C5BAULL; // .pdata 0x14075C5BA..0x14075C65F
constexpr uintptr_t kAddrMasterPatchSpeakerChunkEnd     = 0x14075C65FULL;
constexpr uintptr_t kAddrMasterPatchSpeakerHook         = 0x14075C654ULL; // mov rcx, rbx; call [rax+0x18]; movaps xmm6, [rsp+0x30]
constexpr uintptr_t kAddrSpeakerCountToDacMode          = 0x141A464B8ULL; // uint32_t[9]: SpeakerCount -> Dac mode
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

// Gamepad diagram live-refresh & Keyboard virtual-row hooks (NFS14.exe v1.4.0.0)
constexpr uintptr_t kAddrRaceTextFieldDraw          = 0x140913B20ULL; // vt[24] .pdata 0x140913B20..0x140913C61
constexpr uintptr_t kAddrRaceTextFieldDrawEnd       = 0x140913C61ULL;
constexpr uintptr_t kAddrKbGetRowCount              = 0x1409A9F30ULL; // vt[45] LEAF (45B before 0xCC)
constexpr uintptr_t kAddrKbGetRowLabelSid           = 0x1409AA050ULL; // vt[62] LEAF (18B before 0xCC)
constexpr uintptr_t kAddrKbGetRowKeyName            = 0x1409AA090ULL; // helper .pdata 0x1409AA090..0x1409AA0F3
constexpr uintptr_t kAddrKbGetRowKeyNameEnd         = 0x1409AA0F3ULL;
constexpr uintptr_t kAddrKbOnSelect                 = 0x1409AF250ULL; // vt[53] .pdata 0x1409AF250..0x1409AF28F
constexpr uintptr_t kAddrKbOnSelectEnd              = 0x1409AF28FULL;
constexpr uintptr_t kAddrKbApplyCapturedKey         = 0x1409A6E00ULL; // helper .pdata 0x1409A6E00..0x1409A7097
constexpr uintptr_t kAddrKbApplyCapturedKeyEnd      = 0x1409A7097ULL;
constexpr uintptr_t kAddrCustomInputProxyOnEvent    = 0x1409A9010ULL; // vt[5]  .pdata 0x1409A9010..0x1409A905B
constexpr uintptr_t kAddrCustomInputProxyOnEventEnd = 0x1409A905BULL;
constexpr uintptr_t kAddrEntityBusLinkHandleCtor    = 0x14020FCF0ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleGet     = 0x140214830ULL;
constexpr uintptr_t kAddrEntityBusLinkHandleDtor    = 0x140210E50ULL;
constexpr uintptr_t kAddrButtonListRefreshList      = 0x1409C6E90ULL;
constexpr uintptr_t kAddrKeybindingListenerLinkType = 0x141C82140ULL;
constexpr uintptr_t kAddrKeybindingListenerTarget   = 0x141FE97C0ULL;
constexpr uintptr_t kAddrKeyboardActionTypeIdMin    = 0x141F6AA28ULL;
constexpr uintptr_t kAddrKeyboardActionTypeIdMax    = 0x141F6AA2AULL;
constexpr uint32_t  kLinkHashKeybindingListener     = 0x3552B20DU;
constexpr uint32_t  kEventIdCustomInputSave         = 0xED753C7DU;
constexpr uint32_t  kEventIdCustomInputResetDefault = 0x618E96C9U;
constexpr uintptr_t kAddrInputKeyGetDisplayName     = 0x14028C690ULL; // direct .pdata 0x14028C690..0x14028C790
constexpr uintptr_t kAddrInputKeyGetDisplayNameEnd  = 0x14028C790ULL;
constexpr uint32_t  kDikPhotoModeDefault            = 0x3CU;          // DirectInput8 DIK_F2 / IDK_F2

// Runtime Entity Vtables & EBX DataContainer Vtable Fallbacks
constexpr uintptr_t kVtableProfileOptionEntityBool  = 0x14159E2F0ULL;
constexpr uintptr_t kVtableProfileOptionEntityEnum  = 0x14159E3B0ULL;
constexpr uintptr_t kVtableProfileOptionEntityRes   = 0x14159E470ULL;
constexpr uintptr_t kVtableSelectorWidget           = 0x1415BEDD0ULL;
constexpr uintptr_t kVtableSliderWidget             = 0x1415BF0E0ULL;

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
constexpr uint8_t kExpectedMasterPatchSpeakerBytes[11] = {
    0x48, 0x8B, 0xCB,       // mov rcx, rbx
    0xFF, 0x50, 0x18,       // call qword ptr [rax + 0x18]
    0x0F, 0x28, 0x74, 0x24, 0x30, // movaps xmm6, [rsp + 0x30]
};
constexpr uint8_t kPrologRaceTextFieldDraw[16] = {
    0x40, 0x53, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x90,
    0x00, 0x00, 0x00, 0x48, 0x8B, 0x05, 0x4E, 0x56,
};
constexpr uint8_t kPrologKbGetRowCount[16] = {
    0x48, 0x8B, 0xC1, 0x48, 0x8B, 0x89, 0x00, 0x03,
    0x00, 0x00, 0x48, 0x2B, 0x88, 0xF8, 0x02, 0x00,
};
constexpr uint8_t kPrologKbGetRowLabelSid[16] = {
    0x48, 0x8B, 0x81, 0xF8, 0x02, 0x00, 0x00, 0x8B,
    0xD2, 0x48, 0x6B, 0xD2, 0x68, 0x48, 0x8B, 0x04,
};
constexpr uint8_t kPrologKbGetRowKeyName[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B,
    0x89, 0xF8, 0x02, 0x00, 0x00, 0x48, 0x8B, 0xDA,
};
constexpr uint8_t kPrologKbOnSelect[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0xE8, 0x12, 0xE9, 0x03, 0x00, 0x80, 0xBB,
};
constexpr uint8_t kPrologKbApplyCapturedKey[16] = {
    0x4C, 0x8B, 0xDC, 0x56, 0x57, 0x41, 0x54, 0x41,
    0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x00,
};
constexpr uint8_t kPrologCustomInputProxyOnEvent[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9,
};
constexpr uint8_t kPrologInputKeyGetDisplayName[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0x70,
    0x0C, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x30,
};


// ============================================================================
// Direct Engine Call Wrappers (SEH-Guarded)
// ============================================================================

using FnNotifyPropChanged      = void(__fastcall*)(void*, uint8_t);
using FnEntityFireEvent        = void(__fastcall*)(void*, void*, const void*, uint32_t);
using FnCategoryGetBoolDefault      = bool(__fastcall*)(void*, const char*, int32_t);
using FnCategoryFindOptionData      = void*(__fastcall*)(void*, const char*);
using FnCategoryGetEnumIndexDefault = int32_t(__fastcall*)(void*, const char*, int32_t);
using FnCategorySetBool        = void(__fastcall*)(void*, const char*, uint8_t);
using FnCategorySetFloat       = void(__fastcall*)(void*, const char*, float);
using FnCategorySetEnumIndex   = void(__fastcall*)(void*, const char*, int32_t);
using FnResolutionGetModes     = void(__fastcall*)(void**, uint32_t*);
using FnSoundGetMasterPatch    = void*(__fastcall*)(void*);
using FnPatchSetParamFloat     = void(__fastcall*)(void*, uint32_t, float);
using FnWidgetAction           = void(__fastcall*)(void*);
using FnInputKeyGetDisplayName = void*(__fastcall*)(void*, uint32_t);
using FnLinkHandleCtor         = void*(__fastcall*)(void*, const void*, const void*, const void*, void*);
using FnLinkHandleGet          = void*(__fastcall*)(void*, uint8_t);
using FnLinkHandleDtor         = void(__fastcall*)(void*);
using FnGetTypeInfo            = const void*(__fastcall*)(const void*);

ru::seh::FaultSite g_uiMemFault{"SettingsMenuMod::UiMemory"};
using FnButtonListRefreshList  = void(__fastcall*)(void*, uint32_t, uint32_t);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

std::atomic<uint32_t> g_lastSyncedL3State{0xFFFFFFFFU};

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
ru::NoDestruct<SafetyHookMid>    g_masterPatchSpeakerHook{};
ru::NoDestruct<SafetyHookInline> g_raceTextFieldDrawHook{};
ru::NoDestruct<SafetyHookInline> g_kbGetRowCountHook{};
ru::NoDestruct<SafetyHookInline> g_kbGetRowLabelSidHook{};
ru::NoDestruct<SafetyHookInline> g_kbGetRowKeyNameHook{};
ru::NoDestruct<SafetyHookInline> g_kbOnSelectHook{};
ru::NoDestruct<SafetyHookInline> g_kbApplyCapturedKeyHook{};
ru::NoDestruct<SafetyHookInline> g_customInputProxyOnEventHook{};

uint32_t GetConfiguredPhotoModeDik() noexcept {
    const int key = Config::Get().photoModeKeyboardKey;
    if (key >= 2 && key <= 0xFE) {
        return static_cast<uint32_t>(key);
    }
    return kDikPhotoModeDefault;
}

struct KeybindingListenerLinkSpec {
    const void* sourceData;
    uint32_t    linkHash;
    uint32_t    pad;
};

bool TryReadCapturedKeyboardDikSeh(void* kbWidget, uint32_t& outDik) noexcept {
    outDik = 0u;
    if (!kbWidget) {
        return false;
    }
    __try {
        const auto base = reinterpret_cast<uintptr_t>(kbWidget);
        void* bus = *reinterpret_cast<void* const*>(base + 0x20ULL);
        const void* data = *reinterpret_cast<const void* const*>(base + 0x28ULL);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(bus)) ||
            !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(data))) {
            return false;
        }

        alignas(16) uint8_t linkHandleBuf[0x50]{};
        KeybindingListenerLinkSpec spec{data, kLinkHashKeybindingListener, 0u};

        const auto fnCtor = reinterpret_cast<FnLinkHandleCtor>(kAddrEntityBusLinkHandleCtor);
        const auto fnGet  = reinterpret_cast<FnLinkHandleGet>(kAddrEntityBusLinkHandleGet);
        const auto fnDtor = reinterpret_cast<FnLinkHandleDtor>(kAddrEntityBusLinkHandleDtor);

        fnCtor(
            linkHandleBuf,
            reinterpret_cast<const void*>(kAddrKeybindingListenerLinkType),
            &spec,
            reinterpret_cast<const void*>(kAddrKeybindingListenerTarget),
            bus);

        bool captured = false;
        void* listener = fnGet(linkHandleBuf, 0u);
        if (IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(listener))) {
            const void* action = *reinterpret_cast<const void* const*>(
                reinterpret_cast<uintptr_t>(listener) + 0x40ULL);
            if (IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(action))) {
                const uintptr_t actionVft = *reinterpret_cast<const uintptr_t*>(action);
                if (mem::IsRangeWithin(actionVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                    const auto fnGetType = *reinterpret_cast<FnGetTypeInfo const*>(actionVft);
                    const void* typeInfo = fnGetType ? fnGetType(action) : nullptr;
                    if (IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(typeInfo))) {
                        const uint16_t typeId = *reinterpret_cast<const uint16_t*>(
                            reinterpret_cast<uintptr_t>(typeInfo) + 0x28ULL);
                        const uint16_t minId = *reinterpret_cast<const uint16_t*>(kAddrKeyboardActionTypeIdMin);
                        const uint16_t maxId = *reinterpret_cast<const uint16_t*>(kAddrKeyboardActionTypeIdMax);
                        if (static_cast<uint32_t>(typeId - minId) <= static_cast<uint32_t>(maxId - minId)) {
                            outDik = *reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<uintptr_t>(action) + 0x18ULL);
                            captured = true;
                        }
                    }
                }
            }
        }

        fnDtor(linkHandleBuf);
        return captured;
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        outDik = 0u;
        return false;
    }
}

void RefreshKeyboardButtonListSeh(void* kbWidget, uint32_t totalRows, uint32_t selectedIndex) noexcept {
    if (!kbWidget) {
        return;
    }
    __try {
        const auto base = reinterpret_cast<uintptr_t>(kbWidget);
        void* buttonList = *reinterpret_cast<void* const*>(base + 0x2E8ULL);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(buttonList))) {
            return;
        }
        const auto fnRefresh = reinterpret_cast<FnButtonListRefreshList>(kAddrButtonListRefreshList);
        fnRefresh(buttonList, totalRows, selectedIndex);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
    }
}

void* CallInputKeyGetDisplayNameSeh(void* outEastlStr, uint32_t dikCode) noexcept {
    if (!outEastlStr) {
        return nullptr;
    }
    __try {
        const auto fn = reinterpret_cast<FnInputKeyGetDisplayName>(kAddrInputKeyGetDisplayName);
        return fn(outEastlStr, dikCode);
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return nullptr;
    }
}

void* InitEmptyEastlStringSeh(void* outEastlStr) noexcept {
    if (!outEastlStr) {
        return nullptr;
    }
    static constexpr char kEmptyStr[1] = {'\0'};
    __try {
        auto* q = reinterpret_cast<uintptr_t*>(outEastlStr);
        const auto emptyAddr = reinterpret_cast<uintptr_t>(kEmptyStr);
        q[0] = emptyAddr; // mpBegin (non-null empty NUL-terminated string)
        q[1] = emptyAddr; // mpEnd
        q[2] = emptyAddr; // mpCap (mpCap - mpBegin == 0 <= 1 -> dtor skips heap free)
        q[3] = 0;         // allocator
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
    }
    return outEastlStr;
}

// Reads vanilla eastl::vector<KeyboardBindingRow> count at [kbWidget + 0x2F8..0x300] (stride 0x68).
// Avoids cross-hook trampoline dependency on g_kbGetRowCountHook during install/shutdown races.
int64_t ReadKeyboardVanillaRowCountSeh(const void* kbWidget) noexcept {
    if (!kbWidget) {
        return 0;
    }
    constexpr uintptr_t kRowStride = 0x68ULL;
    const auto base = reinterpret_cast<uintptr_t>(kbWidget);
    uintptr_t mpBegin = 0;
    uintptr_t mpEnd   = 0;
    if (!SafeReadPtr(base + 0x2F8ULL, mpBegin) || !SafeReadPtr(base + 0x300ULL, mpEnd) ||
        mpEnd < mpBegin) {
        return 0;
    }
    return static_cast<int64_t>((mpEnd - mpBegin) / kRowStride);
}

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

void SetProfileFloatSeh(int categoryIndex, const char* uniqueId, float value) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(categoryIndex);
    if (!cat || !uniqueId) {
        return;
    }
    const auto fn = reinterpret_cast<FnCategorySetFloat>(kAddrCategorySetFloat);
    fn(cat, uniqueId, value);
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
    if (SafeReadPtr(kAddrAudioSettingsGlobal, audioSettings) && IsPlausibleUserPtr(audioSettings)) {
        __try {
            *reinterpret_cast<float*>(audioSettings + 0x6C) = norm;
        } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        }
    }
    SetProfileFloatSeh(0, "Volume", norm);
}

void ApplyAudioSpeakersLiveSeh(AudioSpeakersMode mode) noexcept {
    const float speakerCountFloat = ResolveSpeakerCountFloatForMode(mode);
    uintptr_t soundSys = 0;
    uint8_t ready = 0;
    if (!SafeReadPtr(kAddrSoundSystemGlobal, soundSys) || !IsPlausibleUserPtr(soundSys) ||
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
        if (!IsPlausibleUserPtr(patchAddr)) {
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
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}


void SetRenderProfileBoolSeh(const char* uniqueId, bool enabled) noexcept {
    void* cat = GetProfileOptionsCategoryPtr(1);
    if (!cat || !uniqueId) {
        return;
    }
    const auto fn = reinterpret_cast<FnCategorySetBool>(kAddrCategorySetBool);
    fn(cat, uniqueId, enabled ? uint8_t{1} : uint8_t{0});
}


void WritePropertyWriterFloatSeh(uintptr_t propWriterFieldAddr, float value) noexcept {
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
        *reinterpret_cast<float*>(storage) = value;
        const auto notifyFn = reinterpret_cast<FnNotifyPropChanged>(kAddrNotifyPropertyChanged);
        notifyFn(reinterpret_cast<void*>(pw), static_cast<uint8_t>((~hdr) & uintptr_t{1}));
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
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
    AntiAliasingMode mode = AntiAliasingMode::SMAA;
    const char* stringId = "ID_RU_AA_SMAA";
};

struct StagedDisplayState {
    WindowMode windowMode = WindowMode::Borderless;
    bool vsyncOn = true;
    int configVsync = -1;
    int maxFps = -1;
    int fpsIndex = 0;
    bool antiLag2 = true;
    ReflexMode nvidiaReflex = ReflexMode::On;
    int resolutionScale = 100;
    AntiAliasingMode antiAliasing = AntiAliasingMode::SMAA;
    int aaIndex = 2;
    AmbientOcclusionMode ambientOcclusion = AmbientOcclusionMode::Default;
    LightingQualityMode lightingQuality = LightingQualityMode::Default;
    ReflectionQualityMode reflectionQuality = ReflectionQualityMode::Default;
    TonemapperMode tonemapper = TonemapperMode::Default;
};

constexpr size_t kMaxFpsChoices = 8;
constexpr size_t kMaxAaChoices  = 6;
constexpr size_t kMaxEnumSelectorBindings = 32;
constexpr size_t kMaxTrackedRenderEntities = 24;
constexpr size_t kMaxTrackedRenderBoolEntities = 8;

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

std::array<std::array<void*, kMaxTrackedWidgetSlots>, kSelectorKindCount> g_activeSelectorWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeResScaleSliderWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeMasterVolSliderWidgets{};
std::array<void*, kMaxTrackedWidgetSlots> g_activeStickDeadzoneSliderWidgets{};

std::atomic<void*> g_activeResolutionEntity{nullptr};
std::array<void*, kMaxTrackedWidgetSlots> g_activeScreenResWidgets{};
std::array<void*, kMaxTrackedRenderEntities> g_activeRenderEnumEntities{};
std::array<void*, kMaxTrackedRenderBoolEntities> g_activeRenderBoolEntities{};
std::atomic<bool> g_applyingGraphicsPreset{false};
std::atomic<bool> g_aoPromotedToProfile{false};
std::atomic<bool> g_shadowPromotedToProfile{false};
std::atomic<bool> g_reflectionPromotedToProfile{false};


int ClampResolutionScaleStep(int rawScale) noexcept {
    return std::clamp(rawScale, 50, 150);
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
    if (std::strcmp(sid, "ID_RU_DISCORD_RP") == 0) {
        outKind = CustomSelectorKind::DiscordRichPresence;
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
    if (std::strcmp(sid, "ID_RU_ANTILAG2") == 0) {
        outKind = CustomSelectorKind::AntiLag2;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_NVIDIA_REFLEX") == 0) {
        outKind = CustomSelectorKind::NvidiaReflex;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_ANTIALIASING") == 0) {
        outKind = CustomSelectorKind::AntiAliasing;
        return true;
    }
    if (std::strcmp(sid, "ID_RU_TONEMAPPER") == 0) {
        outKind = CustomSelectorKind::Tonemapper;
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
        !SafeReadPtr(wAddr + 0x1D8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr) ||
        !SafeReadPtr(ifaceAddr + 0x28, ifaceData) || !IsPlausibleUserPtr(ifaceData)) {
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
        !SafeReadPtr(wAddr + 0x1D8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr) ||
        !SafeReadPtr(ifaceAddr + 0x28, ifaceData) || !IsPlausibleUserPtr(ifaceData)) {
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

bool IsCustomStickDeadzoneSliderWidgetSeh(const void* sliderWidget, uintptr_t* outIfaceData = nullptr) noexcept {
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
    const void* cachedIfaceData = g_stickDeadzoneIfaceData.load(std::memory_order_acquire);
    if (cachedIfaceData != nullptr && reinterpret_cast<const void*>(ifaceData) == cachedIfaceData) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    const char* sid = nullptr;
    if (SafeReadCStr(ifaceData + 0x18, sid) && sid &&
        std::strcmp(sid, "ID_RU_STICK_DEADZONE") == 0) {
        if (outIfaceData) {
            *outIfaceData = ifaceData;
        }
        return true;
    }
    return false;
}

void SyncStickDeadzoneSliderWidgetVisuals(void* sliderWidget, int deadzonePercent) noexcept {
    uintptr_t liveIfaceData = 0;
    if (!IsCustomStickDeadzoneSliderWidgetSeh(sliderWidget, &liveIfaceData)) {
        return;
    }
    const float norm = StickDeadzoneToSliderNorm(deadzonePercent);
    if (liveIfaceData != 0) {
        WriteFieldSafe<float>(liveIfaceData + 0x30, norm);
    }
    if (void* cached = g_stickDeadzoneIfaceData.load(std::memory_order_acquire);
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
            !SafeReadPtr(wAddr + 0x1C8, ifaceAddr) || !IsPlausibleUserPtr(ifaceAddr)) {
            continue;
        }
        CustomSelectorKind liveKind{};
        if (!TryFindCustomSelectorKindSeh(reinterpret_cast<const void*>(ifaceAddr), liveKind) || liveKind != kind) {
            continue;
        }
        InvokeSelectorWidgetRefreshSeh(widget);
    }
}

// Returns 0 = Low, 1 = Medium, 2 = High, 3 = Ultra, 4 = Unleashed, 5 = Custom.
// Matches Frostbite DefaultValues.lua general quality tiers + Rivals Unleashed defaults & Unleashed preset.
int DetectCurrentGraphicsPreset() noexcept {
    AntiAliasingMode curAa = AntiAliasingMode::SMAA;
    TonemapperMode curTonemap = TonemapperMode::Default;
    AcquireSRWLockShared(&g_uiLock);
    curAa = g_stagedDisplay.antiAliasing;
    curTonemap = g_stagedDisplay.tonemapper;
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
    return 5;
}

void ApplyGraphicsPreset(int presetIdx) noexcept {
    const int clampedPreset = std::clamp(presetIdx, 0, 4);
    const bool isUnleashed = (clampedPreset == 4);
    const AntiAliasingMode targetAa =
        isUnleashed            ? AntiAliasingMode::SmaaT2x
      : (clampedPreset == 0)   ? AntiAliasingMode::None
      : (clampedPreset == 3)   ? AntiAliasingMode::SMAA
                               : AntiAliasingMode::FXAA;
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
    g_stagedDisplay.antiAliasing      = targetAa;
    g_stagedDisplay.ambientOcclusion  = isUnleashed ? AmbientOcclusionMode::Vbao : AmbientOcclusionMode::Default;
    g_stagedDisplay.lightingQuality   = isUnleashed ? LightingQualityMode::Unleashed : LightingQualityMode::Default;
    g_stagedDisplay.reflectionQuality = isUnleashed ? ReflectionQualityMode::Unleashed : ReflectionQualityMode::Default;
    g_stagedDisplay.tonemapper        = targetTonemap;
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
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::AntiAliasing);
    RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::Tonemapper);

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


void CommitDisplayStateLive(const StagedDisplayState& state, bool forceWindowApply) noexcept {
    const Config prevCfg = Config::Get();
    const int targetVsync = state.configVsync;
    const bool windowOrVsyncChanged =
        (prevCfg.windowMode != state.windowMode) || (prevCfg.vsync != targetVsync);

    Config cfg = prevCfg;
    cfg.windowMode = state.windowMode;
    cfg.vsync = targetVsync;
    cfg.maxFps = state.maxFps;
    cfg.antiLag2 = state.antiLag2;
    cfg.nvidiaReflex = state.nvidiaReflex;
    cfg.resolutionScale = ClampResolutionScaleStep(state.resolutionScale);
    cfg.antiAliasing = state.antiAliasing;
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
    if (kind == CustomSelectorKind::DiscordRichPresence) {
        Config cfg = Config::Get();
        const int curIdx = cfg.enableDiscordRichPresence ? 0 : 1;
        const int nextIdx = std::clamp(curIdx + delta, 0, 1);
        const bool enabled = (nextIdx == 0);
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
    case CustomSelectorKind::AntiLag2: {
        const int cur = g_stagedDisplay.antiLag2 ? 0 : 1;
        const int nxt = std::clamp(cur + delta, 0, 1);
        g_stagedDisplay.antiLag2 = (nxt == 0);
        break;
    }
    case CustomSelectorKind::NvidiaReflex: {
        const int cur = std::clamp(static_cast<int>(g_stagedDisplay.nvidiaReflex), 0, 2);
        const int nxt = std::clamp(cur + delta, 0, 2);
        g_stagedDisplay.nvidiaReflex = static_cast<ReflexMode>(nxt);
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
    case CustomSelectorKind::Tonemapper: {
        const int cur = std::clamp(static_cast<int>(g_stagedDisplay.tonemapper), 0, 2);
        const int nxt = std::clamp(cur + delta, 0, 2);
        g_stagedDisplay.tonemapper = static_cast<TonemapperMode>(nxt);
        break;
    }
    default:
        break;
    }
    ReleaseSRWLockExclusive(&g_uiLock);

    if (kind == CustomSelectorKind::AntiAliasing || kind == CustomSelectorKind::Tonemapper) {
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
    case CustomSelectorKind::DiscordRichPresence:
    case CustomSelectorKind::VSync:
    case CustomSelectorKind::AntiLag2:
        LocalizeSidToBuffer(
            idx == 0 ? "ID_MENU_CONTENT_SETTINGS_ON" : "ID_MENU_CONTENT_SETTINGS_OFF",
            outBuf,
            kBufCap);
        return outBuf;

    case CustomSelectorKind::NvidiaReflex: {
        const char* sid = "ID_MENU_CONTENT_SETTINGS_ON";
        if (idx == 0) {
            sid = "ID_MENU_CONTENT_SETTINGS_OFF";
        } else if (idx == 2) {
            sid = "ID_RU_REFLEX_ON_BOOST";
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

    case CustomSelectorKind::Tonemapper: {
        const char* sid = "ID_RU_TONEMAPPER_DEFAULT";
        if (idx == 1) {
            sid = "ID_RU_TONEMAPPER_AGX";
        } else if (idx == 2) {
            sid = "ID_RU_TONEMAPPER_GT7";
        }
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
        case 4: sid = "ID_RU_UNLEASHED";                 break;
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
    const bool isExtendedShadow = (curShadow == 4);
    if (isExtendedShadow) {
        Config cfg = Config::Get();
        if (cfg.lightingQuality != LightingQualityMode::Unleashed) {
            cfg.lightingQuality = LightingQualityMode::Unleashed;
            Config::Update(cfg);
        }
        display::SetUnleashedShadowsEnabled(true);
        // Clamp to stock-valid Ultra (3) while Frostbite synchronously serializes
        // PROFILEOPTIONS_profile so disabling the mod never crashes stock NFS14.exe.
        SetProfileEnumIndexSeh(1, "ShadowQuality", 3);
    } else if (curShadow == 0 || curShadow == 1 || curShadow == 2 ||
               (curShadow == 3 && g_shadowPromotedToProfile.load(std::memory_order_acquire))) {
        Config cfg = Config::Get();
        if (cfg.lightingQuality != LightingQualityMode::Default) {
            cfg.lightingQuality = LightingQualityMode::Default;
            Config::Update(cfg);
            display::SetUnleashedShadowsEnabled(false);
        }
    }

    const int32_t curRefl = GetProfileEnumIndexSeh(1, "ReflectionQuality", -1);
    const bool isExtendedRefl = (curRefl == 4);
    if (isExtendedRefl) {
        Config cfg = Config::Get();
        if (cfg.reflectionQuality != ReflectionQualityMode::Unleashed) {
            cfg.reflectionQuality = ReflectionQualityMode::Unleashed;
            Config::Update(cfg);
        }
        // Clamp to stock-valid Ultra (3) while Frostbite synchronously serializes
        // PROFILEOPTIONS_profile so disabling the mod never crashes stock NFS14.exe.
        SetProfileEnumIndexSeh(1, "ReflectionQuality", 3);
    } else if (curRefl == 0 || curRefl == 1 || curRefl == 2 ||
               (curRefl == 3 && g_reflectionPromotedToProfile.load(std::memory_order_acquire))) {
        Config cfg = Config::Get();
        if (cfg.reflectionQuality != ReflectionQualityMode::Default) {
            cfg.reflectionQuality = ReflectionQualityMode::Default;
            Config::Update(cfg);
        }
    }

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

void OnMasterPatchSetSpeakerCount(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (static_cast<uint32_t>(ctx.rdx) == kParam_MasterPatchSpeakerCount) {
        ctx.xmm2.f32[0] = ResolveSpeakerCountFloatForMode(Config::Get().speakers);
    }
}

void __fastcall Hooked_UpdateMasterPatchParams(float paramXmm0) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    g_updateMasterPatchHook->call<void>(paramXmm0);
    ApplyMasterVolumeLiveSeh(Config::Get().masterVolume);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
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
    if (void* dzIface = g_stickDeadzoneIfaceData.load(std::memory_order_acquire); dzIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(dzIface) + 0x30,
            StickDeadzoneToSliderNorm(Config::Get().stickDeadzone));
    }

    g_sliderWidgetOnInitHook->call<void>(widget);

    if (IsCustomMasterVolSliderWidgetSeh(widget)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterWidgetSlotLocked(g_activeMasterVolSliderWidgets, widget, kVtableSliderWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncMasterVolSliderWidgetVisuals(widget, Config::Get().masterVolume);
        return;
    }

    if (IsCustomStickDeadzoneSliderWidgetSeh(widget)) {
        AcquireSRWLockExclusive(&g_uiLock);
        RegisterWidgetSlotLocked(g_activeStickDeadzoneSliderWidgets, widget, kVtableSliderWidget);
        ReleaseSRWLockExclusive(&g_uiLock);

        SyncStickDeadzoneSliderWidgetVisuals(widget, Config::Get().stickDeadzone);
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
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const bool isMasterVol     = IsCustomMasterVolSliderWidgetSeh(widget);
    const bool isStickDeadzone = !isMasterVol && IsCustomStickDeadzoneSliderWidgetSeh(widget);
    const bool isResScale      = !isMasterVol && !isStickDeadzone && IsCustomResScaleSliderWidgetSeh(widget);
    if (!isMasterVol && !isStickDeadzone && !isResScale) {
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

    if (isStickDeadzone) {
        Config cfg = Config::Get();
        const int curDz = std::clamp(cfg.stickDeadzone, 0, 30);
        int newDz = curDz;
        if (action == decAction) {
            if (curDz > 0) {
                newDz = std::max(0, ((curDz - 1) / 2) * 2);
            }
        } else if (action == incAction) {
            if (curDz < 30) {
                newDz = std::min(30, ((curDz + 2) / 2) * 2);
            }
        }
        if (newDz != curDz) {
            cfg.stickDeadzone = newDz;
            Config::Update(cfg);
            engine::RequestImmediateSettingsSync();
            SyncStickDeadzoneSliderWidgetVisuals(widget, newDz);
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
        if (IsPlausibleUserPtr(ifaceAddr) && firedEventId != 0) {
            FireEntityEventOnSelfSeh(reinterpret_cast<void*>(ifaceAddr), firedEventId);
        }
    }
    return true;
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
    const bool isGameplayAnchor =
        (gpAnchorData != nullptr && reinterpret_cast<const void*>(selfData) == gpAnchorData) ||
        (gpAnchorOpt != nullptr && optPtr != 0 && reinterpret_cast<const void*>(optPtr) == gpAnchorOpt);
    if (isGameplayAnchor) {
        if (evId == kEvent_RestoreDefault) {
            const Config shipped = Config::GetShippedDefaults();
            Config cfg = Config::Get();
            cfg.enableImpulseTriggers = shipped.enableImpulseTriggers;
            cfg.stickDeadzone = shipped.stickDeadzone;
            cfg.skipIntro = shipped.skipIntro;
            cfg.singlePlayerPause = shipped.singlePlayerPause;
            cfg.enableDiscordRichPresence = shipped.enableDiscordRichPresence;
            Config::Update(cfg);

            input::SetImpulseTriggersEnabled(shipped.enableImpulseTriggers);
            engine::RequestImmediateSettingsSync();
            gameplay::SetSkipIntroEnabled(shipped.skipIntro);
            gameplay::SetDiscordRichPresenceEnabled(shipped.enableDiscordRichPresence);

            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::ImpulseTriggers);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SkipIntro);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::SinglePlayerPause);
            RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::DiscordRichPresence);

            std::array<void*, kMaxTrackedWidgetSlots> dzSliders{};
            AcquireSRWLockShared(&g_uiLock);
            dzSliders = g_activeStickDeadzoneSliderWidgets;
            ReleaseSRWLockShared(&g_uiLock);
            for (void* sliderWidget : dzSliders) {
                if (sliderWidget) {
                    SyncStickDeadzoneSliderWidgetVisuals(sliderWidget, shipped.stickDeadzone);
                }
            }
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
            g_stagedDisplay.antiLag2 = shipped.antiLag2;
            g_stagedDisplay.nvidiaReflex = shipped.nvidiaReflex;
            g_stagedDisplay.resolutionScale = defaultScale;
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
        }
    }

    if (isRenderPresetBool && !g_applyingGraphicsPreset.load(std::memory_order_acquire) &&
        (evId == kEvent_SetTrue || evId == kEvent_SetFalse || evId == kEvent_Toggle ||
         evId == kEvent_Revert || evId == kEvent_RestoreDefault)) {
        RefreshTrackedSelectorWidgetSeh(CustomSelectorKind::GraphicsPreset);
    }
}

// Live same-session Scaleform dirty-flag & Color.Alpha refresh for Gamepad diagram L3 callout
// (ClientRaceUIElementTextFieldEntity::vt24_draw @ 0x140913B20, 6 args from UIDrawList::dispatch 0x140376E22:
//  rcx=drawSubObj, rdx=a2, r8=a3, r9=drawItem (+0x50=RGBA, +0x5C=Alpha), a5=UIRenderContext*, a6=elemCtx).
void __fastcall Hooked_RaceTextFieldDraw(
    void* drawSubObj,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t drawItem,
    uintptr_t a5,
    uintptr_t a6) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (drawSubObj != nullptr) {
        const void* const l3Data = g_xbox360L3TextData.load(std::memory_order_acquire);
        if (l3Data != nullptr) {
            const auto subAddr = reinterpret_cast<uintptr_t>(drawSubObj);
            uintptr_t mData = 0;
            if (SafeReadPtr(subAddr - 0x08ULL, mData) && mData != 0) {
                if (reinterpret_cast<const void*>(mData) == l3Data) {
                    const Config cfg = Config::Get();
                    const bool l3Active = cfg.enablePhotoMode;
                    const uint32_t curState = l3Active ? 1U : 0U;
                    const uint32_t prevState = g_lastSyncedL3State.exchange(curState, std::memory_order_acq_rel);
                    if (prevState != curState) {
                        SyncXbox360L3VisualAlpha();
                        (void)ru::seh::SafeWriteU8(subAddr + 0x90ULL, uint8_t{1}); // m_textDirty -> syncText
                        (void)ru::seh::SafeWriteU8(subAddr + 0x91ULL, uint8_t{1}); // m_colorDirty -> setColor
                        if (IsPlausibleUserPtr(drawItem)) {
                            WriteFieldSafe<float>(drawItem + 0x5CULL, l3Active ? 1.0f : 0.0f);
                        }
                    }
                }
            }
        }
    }
    g_raceTextFieldDrawHook->call<void>(drawSubObj, a2, a3, drawItem, a5, a6);
}

// Keyboard Configuration pure virtual-row overlay (zero eastl::vector mutation):
// Appends rebindable "Photo Mode / Quick Snapshot" row when Photo Mode is enabled.
int64_t __fastcall Hooked_KeyboardGetRowCount(void* self) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int64_t origCount = g_kbGetRowCountHook->call<int64_t>(self);
    if (origCount > 0 && Config::Get().enablePhotoMode) {
        return origCount + 1;
    }
    return origCount;
}

const char* __fastcall Hooked_KeyboardGetRowLabelSid(void* self, uint32_t rowIndex) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int64_t origCount = ReadKeyboardVanillaRowCountSeh(self);
    if (origCount > 0 && static_cast<int64_t>(rowIndex) >= origCount) {
        if (static_cast<int64_t>(rowIndex) == origCount && Config::Get().enablePhotoMode) {
            return "ID_RU_CTRL_KB_PHOTO_MODE";
        }
        return "";
    }
    return g_kbGetRowLabelSidHook->call<const char*>(self, rowIndex);
}

void* __fastcall Hooked_KeyboardGetRowKeyName(void* self, void* outEastlStr, uint32_t rowIndex) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int64_t origCount = ReadKeyboardVanillaRowCountSeh(self);
    if (origCount > 0 && static_cast<int64_t>(rowIndex) >= origCount) {
        if (static_cast<int64_t>(rowIndex) == origCount && Config::Get().enablePhotoMode) {
            if (void* res = CallInputKeyGetDisplayNameSeh(outEastlStr, GetConfiguredPhotoModeDik()); res != nullptr) {
                return res;
            }
        }
        return InitEmptyEastlStringSeh(outEastlStr);
    }
    return g_kbGetRowKeyNameHook->call<void*>(self, outEastlStr, rowIndex);
}

void __fastcall Hooked_KeyboardOnSelect(void* self, uint32_t selectedIndex) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int64_t origCount = ReadKeyboardVanillaRowCountSeh(self);
    if (origCount <= 0) {
        return;
    }
    if (static_cast<int64_t>(selectedIndex) >= origCount) {
        // Allow our virtual Photo Mode row to enter the native "Waiting for new keybind" flow
        // (intercepted safely in Hooked_KeyboardApplyCapturedKeyBinding before vector indexing).
        if (static_cast<int64_t>(selectedIndex) == origCount &&
            Config::Get().enablePhotoMode &&
            *g_kbApplyCapturedKeyHook) {
            g_kbOnSelectHook->call<void>(self, selectedIndex);
        }
        return;
    }
    g_kbOnSelectHook->call<void>(self, selectedIndex);
}

void __fastcall Hooked_KeyboardApplyCapturedKeyBinding(void* self) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    const int64_t origCount = ReadKeyboardVanillaRowCountSeh(self);
    uint32_t selectedIndex = 0u;
    if (origCount > 0 && self != nullptr &&
        SafeReadU32(reinterpret_cast<uintptr_t>(self) + 0x1E0ULL, selectedIndex) &&
        static_cast<int64_t>(selectedIndex) >= origCount) {
        if (static_cast<int64_t>(selectedIndex) == origCount && Config::Get().enablePhotoMode) {
            uint32_t capturedDik = 0u;
            if (TryReadCapturedKeyboardDikSeh(self, capturedDik) &&
                capturedDik >= 2u && capturedDik <= 0xFEu) {
                Config cfg = Config::Get();
                cfg.photoModeKeyboardKey = static_cast<int>(capturedDik);
                Config::Update(cfg);
                Config::Save();
                log::Info("SettingsMenuMod: Rebound Photo Mode keyboard shortcut to DIK 0x%02X.",
                          capturedDik);
            }
            RefreshKeyboardButtonListSeh(self, static_cast<uint32_t>(origCount + 1), selectedIndex);
        }
        return;
    }
    g_kbApplyCapturedKeyHook->call<void>(self);
}

void __fastcall Hooked_CustomInputProxyOnEvent(void* self, const void* eventInfo) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    uint32_t eventId = 0u;
    if (eventInfo != nullptr &&
        SafeReadU32(reinterpret_cast<uintptr_t>(eventInfo) + 0x08ULL, eventId)) {
        if (eventId == kEventIdCustomInputResetDefault) {
            Config cfg = Config::Get();
            const Config shipped = Config::GetShippedDefaults();
            if (cfg.photoModeKeyboardKey != shipped.photoModeKeyboardKey) {
                cfg.photoModeKeyboardKey = shipped.photoModeKeyboardKey;
                Config::Update(cfg);
                Config::Save();
                log::Info("SettingsMenuMod: Reset Photo Mode keyboard shortcut to default DIK 0x%02X.",
                          static_cast<unsigned int>(cfg.photoModeKeyboardKey));
            }
        } else if (eventId == kEventIdCustomInputSave) {
            Config::Save();
        }
    }
    g_customInputProxyOnEventHook->call<void>(self, eventInfo);
}


// Verified Inline Hook Installer (.pdata BeginAddress + 16B Prologue Check)
// ============================================================================

template <typename FnPtr>
bool TryInstallInlineHook(
    uintptr_t targetAddr,
    FnPtr detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    const uint8_t (&expectedProlog)[16],
    uintptr_t expectedEnd = 0,
    bool exactEnd = false) {
    const uintptr_t pdataEnd = (expectedEnd != 0) ? expectedEnd : targetAddr;
    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            targetAddr, pdataEnd, expectedProlog, sizeof(expectedProlog), label, exactEnd)) {
        return false;
    }

    auto res = SafetyHookInline::create(
        reinterpret_cast<void*>(targetAddr),
        reinterpret_cast<void*>(detour),
        SafetyHookInline::StartDisabled);
    if (!res) {
        log::Warn("SettingsMenuMod: failed to hook %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    outHook = std::move(*res);
    if (!outHook->enable()) {
        log::Warn("SettingsMenuMod: failed to enable hook %s (0x%llX).", label, static_cast<unsigned long long>(targetAddr));
        outHook->reset();
        return false;
    }
    return true;
}

bool VerifyLeafFunctionAndPrologue(
    uintptr_t fnStart,
    const uint8_t (&expectedProlog)[16],
    const char* label) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rf =
        RtlLookupFunctionEntry(static_cast<DWORD64>(fnStart), &imageBase, nullptr);
    if (rf != nullptr) {
        log::Warn(
            "SettingsMenuMod: expected leaf function (no .pdata) for %s @ 0x%llX (found 0x%llX..0x%llX).",
            label ? label : "LeafHook",
            static_cast<unsigned long long>(fnStart),
            static_cast<unsigned long long>(static_cast<uintptr_t>(imageBase) + rf->BeginAddress),
            static_cast<unsigned long long>(static_cast<uintptr_t>(imageBase) + rf->EndAddress));
        return false;
    }
    return ru::hooks::VerifyPrologueBytes(fnStart, expectedProlog, sizeof(expectedProlog), label);
}

size_t TryInstallKeyboardVirtualRowHooksAtomic() {
    const bool allVerified =
        VerifyLeafFunctionAndPrologue(kAddrKbGetRowCount, kPrologKbGetRowCount, "KeyboardWidget::vt45_getRowCount") &&
        VerifyLeafFunctionAndPrologue(kAddrKbGetRowLabelSid, kPrologKbGetRowLabelSid, "KeyboardWidget::vt62_getRowLabelSid") &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrKbGetRowKeyName,
            kAddrKbGetRowKeyNameEnd,
            kPrologKbGetRowKeyName,
            sizeof(kPrologKbGetRowKeyName),
            "KeyboardWidget::getRowKeyName",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrKbOnSelect,
            kAddrKbOnSelectEnd,
            kPrologKbOnSelect,
            sizeof(kPrologKbOnSelect),
            "KeyboardWidget::vt53_onSelect",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrKbApplyCapturedKey,
            kAddrKbApplyCapturedKeyEnd,
            kPrologKbApplyCapturedKey,
            sizeof(kPrologKbApplyCapturedKey),
            "KeyboardWidget::applyCapturedKeyBinding",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrCustomInputProxyOnEvent,
            kAddrCustomInputProxyOnEventEnd,
            kPrologCustomInputProxyOnEvent,
            sizeof(kPrologCustomInputProxyOnEvent),
            "CustomInputManagerProxy::onEvent",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrInputKeyGetDisplayName,
            kAddrInputKeyGetDisplayNameEnd,
            kPrologInputKeyGetDisplayName,
            sizeof(kPrologInputKeyGetDisplayName),
            "InputDeviceKeys::getDisplayName",
            true);
    if (!allVerified) {
        return 0;
    }

    // Install all 6 keyboard virtual-row & rebind hooks atomically (guarding capture/label/key/select
    // before exposing count) so a partial failure rolls back cleanly and never exposes an unguarded row.
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddInline(
            g_kbGetRowLabelSidHook,
            kAddrKbGetRowLabelSid,
            reinterpret_cast<void*>(&Hooked_KeyboardGetRowLabelSid),
            "KeyboardWidget::vt62_getRowLabelSid") ||
        !tx.AddInline(
            g_kbGetRowKeyNameHook,
            kAddrKbGetRowKeyName,
            reinterpret_cast<void*>(&Hooked_KeyboardGetRowKeyName),
            "KeyboardWidget::getRowKeyName") ||
        !tx.AddInline(
            g_kbApplyCapturedKeyHook,
            kAddrKbApplyCapturedKey,
            reinterpret_cast<void*>(&Hooked_KeyboardApplyCapturedKeyBinding),
            "KeyboardWidget::applyCapturedKeyBinding") ||
        !tx.AddInline(
            g_customInputProxyOnEventHook,
            kAddrCustomInputProxyOnEvent,
            reinterpret_cast<void*>(&Hooked_CustomInputProxyOnEvent),
            "CustomInputManagerProxy::onEvent") ||
        !tx.AddInline(
            g_kbOnSelectHook,
            kAddrKbOnSelect,
            reinterpret_cast<void*>(&Hooked_KeyboardOnSelect),
            "KeyboardWidget::vt53_onSelect") ||
        !tx.AddInline(
            g_kbGetRowCountHook,
            kAddrKbGetRowCount,
            reinterpret_cast<void*>(&Hooked_KeyboardGetRowCount),
            "KeyboardWidget::vt45_getRowCount")) {
        return 0;
    }

    tx.Commit();
    return 6;
}

bool WriteXbox360L3AlphaIfValidSeh(uintptr_t l3Addr, float alpha) noexcept {
    if (!IsPlausibleUserPtr(l3Addr)) {
        return false;
    }
    __try {
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(l3Addr);
        if (vft != kVtableRaceTextFieldEntityData) {
            return false;
        }
        const char* instName = *reinterpret_cast<const char* const*>(l3Addr + 0x18ULL);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(instName)) ||
            instName[0] != 'L' || instName[1] != '3' || instName[2] != '\0') {
            return false;
        }
        *reinterpret_cast<float*>(l3Addr + 0x60ULL) = alpha;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return false;
    }
}

} // namespace

void SyncXbox360L3VisualAlpha() noexcept {
    const Config cfg = Config::Get();
    const bool l3Active = cfg.enablePhotoMode;
    if (const void* l3Data = g_xbox360L3TextData.load(std::memory_order_acquire); l3Data != nullptr) {
        if (!WriteXbox360L3AlphaIfValidSeh(reinterpret_cast<uintptr_t>(l3Data), l3Active ? 1.0f : 0.0f)) {
            const void* expected = l3Data;
            (void)g_xbox360L3TextData.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            return;
        }
    }
    for (size_t i = 0; i < kXbox360L3DotCount; ++i) {
        if (void* dotData = g_xbox360L3DotDataPtrs[i].load(std::memory_order_acquire); dotData != nullptr) {
            const float dotAlpha = l3Active ? (i == 0 ? 1.0f : 0.92f) : 0.0f;
            WriteFieldSafe<float>(reinterpret_cast<uintptr_t>(dotData) + 0x60ULL, dotAlpha);
        }
    }
}

void OnXbox360CalloutTextDataPatched(const void* l3TextData) noexcept {
    if (l3TextData != nullptr) {
        g_xbox360L3TextData.store(l3TextData, std::memory_order_release);
        g_lastSyncedL3State.store(0xFFFFFFFFU, std::memory_order_release);
    }
    SyncXbox360L3VisualAlpha();
}

void* FindRenderProfileOptionDataSeh(const char* uniqueId) noexcept {
    return FindProfileOptionDataSeh(1, uniqueId); // 1 = GstRender
}


void ApplyAudioSettingsLive() noexcept {
    const Config cfg = Config::Get();
    ApplyMasterVolumeLiveSeh(cfg.masterVolume);
    ApplyAudioSpeakersLiveSeh(cfg.speakers);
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
    const double refreshHz = engine::GetPrimaryDisplayRefreshHz();
    const bool liveVsync = (cfg.vsync >= 0) ? (cfg.vsync != 0) : GetRenderProfileBoolSeh("VSyncEnabled", true);
    const int clampedScale = ClampResolutionScaleStep(cfg.resolutionScale);

    AcquireSRWLockExclusive(&g_uiLock);
    g_stagedDisplay.windowMode = cfg.windowMode;
    g_stagedDisplay.vsyncOn = liveVsync;
    g_stagedDisplay.configVsync = cfg.vsync;
    g_stagedDisplay.antiLag2 = cfg.antiLag2;
    g_stagedDisplay.nvidiaReflex = cfg.nvidiaReflex;
    g_stagedDisplay.resolutionScale = clampedScale;
    g_stagedDisplay.ambientOcclusion = cfg.ambientOcclusion;
    g_stagedDisplay.lightingQuality = cfg.lightingQuality;
    g_stagedDisplay.reflectionQuality = cfg.reflectionQuality;
    g_stagedDisplay.tonemapper = cfg.tonemapper;
    RebuildDisplayChoiceTablesLocked(cfg.maxFps, cfg.antiAliasing, refreshHz);
    g_snapshotDisplay = g_stagedDisplay;
    ReleaseSRWLockExclusive(&g_uiLock);

    if (void* resIface = g_resScaleIfaceData.load(std::memory_order_acquire); resIface != nullptr) {
        WriteFieldSafe<float>(
            reinterpret_cast<uintptr_t>(resIface) + 0x30,
            ScalePercentToNormalized(clampedScale));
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
        engine::RequestImmediateSettingsSync();
    }
}


void SyncShadowQualityProfileFromConfig() noexcept {
    if (g_shadowPromotedToProfile.load(std::memory_order_acquire)) {
        return;
    }
    const int32_t curShadow = GetProfileEnumIndexSeh(1, "ShadowQuality", -1);
    if (curShadow < 0) {
        return;
    }
    if (g_shadowPromotedToProfile.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    Config cfg = Config::Get();
    if (curShadow == 4) {
        if (cfg.lightingQuality != LightingQualityMode::Unleashed) {
            cfg.lightingQuality = LightingQualityMode::Unleashed;
            Config::Update(cfg);
        }
        display::SetUnleashedShadowsEnabled(true);
    } else if (curShadow == 3 && cfg.lightingQuality == LightingQualityMode::Unleashed) {
        // Promote stock-safe saved Ultra (3) back to Unleashed (4) in memory.
        SetProfileEnumIndexSeh(1, "ShadowQuality", 4);
        display::SetUnleashedShadowsEnabled(true);
    } else if ((curShadow == 0 || curShadow == 1 || curShadow == 2) &&
               cfg.lightingQuality != LightingQualityMode::Default) {
        // User lowered Lighting Quality in stock; respect it and clear stale Unleashed override.
        cfg.lightingQuality = LightingQualityMode::Default;
        Config::Update(cfg);
        display::SetUnleashedShadowsEnabled(false);
        engine::RequestImmediateSettingsSync();
    }
}


void SyncReflectionQualityProfileFromConfig() noexcept {
    if (g_reflectionPromotedToProfile.load(std::memory_order_acquire)) {
        return;
    }
    const int32_t curRefl = GetProfileEnumIndexSeh(1, "ReflectionQuality", -1);
    if (curRefl < 0) {
        return;
    }
    if (g_reflectionPromotedToProfile.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    Config cfg = Config::Get();
    if (curRefl == 4) {
        if (cfg.reflectionQuality != ReflectionQualityMode::Unleashed) {
            cfg.reflectionQuality = ReflectionQualityMode::Unleashed;
            Config::Update(cfg);
        }
    } else if (curRefl == 3 && cfg.reflectionQuality == ReflectionQualityMode::Unleashed) {
        // Promote stock-safe saved Ultra (3) back to Unleashed (4) in memory.
        SetProfileEnumIndexSeh(1, "ReflectionQuality", 4);
    } else if ((curRefl == 0 || curRefl == 1 || curRefl == 2) &&
               cfg.reflectionQuality != ReflectionQualityMode::Default) {
        // User lowered Reflection Quality in stock; respect it and clear stale Unleashed override.
        cfg.reflectionQuality = ReflectionQualityMode::Default;
        Config::Update(cfg);
        engine::RequestImmediateSettingsSync();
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

    bool speakerMidOk = false;
    {
        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION rf =
            RtlLookupFunctionEntry(static_cast<DWORD64>(kAddrMasterPatchSpeakerHook), &imageBase, nullptr);
        if (rf &&
            (static_cast<uintptr_t>(imageBase) + rf->BeginAddress) == kAddrMasterPatchSpeakerChunkBegin &&
            (static_cast<uintptr_t>(imageBase) + rf->EndAddress) == kAddrMasterPatchSpeakerChunkEnd) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeHookCalls, 200);
            if (tx.AddMidVerified(
                    g_masterPatchSpeakerHook,
                    kAddrMasterPatchSpeakerHook,
                    kExpectedMasterPatchSpeakerBytes,
                    sizeof(kExpectedMasterPatchSpeakerBytes),
                    &OnMasterPatchSetSpeakerCount,
                    "RaceAudio::updateMasterPatchParams(SpeakerCount)")) {
                tx.Commit();
                speakerMidOk = true;
            }
        }
    }
    if (!speakerMidOk) {
        log::Warn("SettingsMenuMod: failed to install RaceAudio::updateMasterPatchParams(SpeakerCount) mid-hook.");
    }

    hooked += TryInstallInlineHook(
        kAddrRaceTextFieldDraw, &Hooked_RaceTextFieldDraw, g_raceTextFieldDrawHook,
        "RaceUIElementTextField::vt24_draw", kPrologRaceTextFieldDraw,
        kAddrRaceTextFieldDrawEnd, true) ? 1 : 0;
    hooked += TryInstallKeyboardVirtualRowHooksAtomic();

    fb_patch::RegisterPreInstantiateCallback(&OnPreInstantiateBlueprint);
    fb_patch::InstallBlueprintPatcher();

    log::Info("SettingsMenuMod active (%zu/25 inline UI/Audio hooks + pre-EntityBus blueprint patcher).", hooked);
}

void ShutdownSettingsMenuMod() {
    using namespace detail;
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    fb_patch::RegisterPreInstantiateCallback(nullptr);

    // Disable vt45_getRowCount FIRST among the keyboard virtual-row hooks so no caller requests
    // row index `origCount` while label/key/select guards are being torn down.
    ru::NoDestruct<SafetyHookInline>* const kHooks[] = {
        &g_kbGetRowCountHook,
        &g_kbOnSelectHook,
        &g_kbApplyCapturedKeyHook,
        &g_customInputProxyOnEventHook,
        &g_kbGetRowKeyNameHook,
        &g_kbGetRowLabelSidHook,
        &g_raceTextFieldDrawHook,
        &g_updateMasterPatchHook,
        &g_profileOptionEnumSyncOutHook,
        &g_profileOptionResOnEventHook,
        &g_profileOptionResCtorHook,
        &g_profileOptionBoolSyncOutHook,
        &g_profileOptionBoolOnEventHook,
        &g_sliderWidgetOnInitHook,
        &g_sliderWidgetOnInputHook,
        &g_selectorWidgetOnInitHook,
        &g_selectorIfaceOnPropChangedHook,
        &g_selectorSelNextHook,
        &g_selectorSelPrevHook,
        &g_selectorCanNextHook,
        &g_selectorCanPrevHook,
        &g_selectorGetValueHook,
        &g_saveSettingsHook,
        &g_locMgrVt17Hook,
        &g_getStringByIdHook,
    };
    for (auto* hook : kHooks) {
        if (hook && **hook) {
            (*hook)->disable();
        }
    }

    if (g_masterPatchSpeakerHook && *g_masterPatchSpeakerHook) {
        g_masterPatchSpeakerHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        if (g_masterPatchSpeakerHook && *g_masterPatchSpeakerHook) {
            g_masterPatchSpeakerHook->reset();
        }
        for (auto* hook : kHooks) {
            if (hook && **hook) {
                (*hook)->reset();
            }
        }
    }

    g_xbox360L3TextData.store(nullptr, std::memory_order_release);
    g_lastSyncedL3State.store(0xFFFFFFFFU, std::memory_order_release);
}

} // namespace ru::ui
