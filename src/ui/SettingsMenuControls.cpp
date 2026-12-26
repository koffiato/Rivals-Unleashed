// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <winnt.h>

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::ui::detail {
namespace {

// Gamepad diagram live-refresh and Keyboard virtual-row hooks (NFS14.exe v1.4.0.0)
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

using FnInputKeyGetDisplayName = void*(__fastcall*)(void*, uint32_t);
using FnLinkHandleCtor         = void*(__fastcall*)(void*, const void*, const void*, const void*, void*);
using FnLinkHandleGet          = void*(__fastcall*)(void*, uint8_t);
using FnLinkHandleDtor         = void(__fastcall*)(void*);
using FnGetTypeInfo            = const void*(__fastcall*)(const void*);
using FnButtonListRefreshList  = void(__fastcall*)(void*, uint32_t, uint32_t);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

std::atomic<uint32_t> g_lastSyncedL3State{0xFFFFFFFFU};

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

// Live same-session Scaleform dirty-flag and Color.Alpha refresh for Gamepad diagram L3 callout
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

    // Install all 6 keyboard virtual-row and rebind hooks atomically (guarding capture/label/key/select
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

size_t InstallControlsSettingsHooks() {
    size_t hooked = 0;
    hooked += ru::hooks::InstallInlineHookVerified(
        g_raceTextFieldDrawHook,
        kAddrRaceTextFieldDraw,
        kAddrRaceTextFieldDrawEnd,
        kPrologRaceTextFieldDraw,
        sizeof(kPrologRaceTextFieldDraw),
        reinterpret_cast<void*>(&Hooked_RaceTextFieldDraw),
        "RaceUIElementTextField::vt24_draw",
        true) ? 1u : 0u;
    hooked += TryInstallKeyboardVirtualRowHooksAtomic();
    return hooked;
}

} // namespace ru::ui::detail
