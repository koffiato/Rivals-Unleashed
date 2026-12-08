// SPDX-License-Identifier: MIT
#include "gameplay/DiscordRichPresence.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "gameplay/DiscordIpcClient.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ru::gameplay {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Offsets & Signatures
// ============================================================================

constexpr uintptr_t kAddrOnRichPresenceChanged    = 0x14079E150ULL;
constexpr uintptr_t kAddrOnRichPresenceChangedEnd = 0x14079E21AULL;

constexpr uintptr_t kAddrSetRichPresenceState     = 0x140853A40ULL;
constexpr uintptr_t kAddrSetRichPresenceStateEnd  = 0x140853AFEULL;

constexpr uintptr_t kAddrSetRichPresenceCarMap    = 0x140853B00ULL;
constexpr uintptr_t kAddrSetRichPresenceCarMapEnd = 0x140853BBEULL;

constexpr uintptr_t kAddrFormatRichPresence       = 0x140841CA0ULL;
constexpr uintptr_t kAddrFormatRichPresenceEnd    = 0x140841E09ULL;

constexpr uintptr_t kAddrLocFormatString          = 0x140661300ULL;
constexpr uintptr_t kAddrLocFormatStringEnd       = 0x140661359ULL;

constexpr uintptr_t kAddrLocLookup                = 0x140661C90ULL;
constexpr uintptr_t kAddrLocLookupEnd             = 0x140661D1EULL;

constexpr uintptr_t kAddrLocGetLanguage           = 0x140661C60ULL;
constexpr uintptr_t kAddrLocGetLanguageEnd        = 0x140661C86ULL;

constexpr uintptr_t kAddrRichPresenceModeTable    = 0x141542510ULL; // 20 entries * 0x30 bytes
constexpr size_t    kRichPresenceModeCount        = 20u;
constexpr size_t    kRichPresenceEntryStride      = 0x30u;

constexpr const char* kFallbackCarRpSid = "ID_CAR_ASTON_MARTIN_VANQUISH_RP";
constexpr const char* kDefaultDiscordClientId = "1124352992297111622";

// OriginRichPresenceManager offsets (verified @ 0x14079E150..0x14079E201 & 0x140856290..0x140856468):
constexpr size_t kOffRpMode         = 0x28u;
constexpr size_t kOffRpNearbyCount  = 0x2Cu;
constexpr size_t kOffRpVehicleId    = 0x38u;
constexpr size_t kOffRpTextBuf      = 0xA8u;
constexpr size_t kRpTextBufCapacity = 0x64u;
constexpr size_t kOffRpOriginHelper = 0x120u;

// OnlineCore / OnlineManagerWin32 offsets (verified @ 0x14083D9E3, 0x140853D30, 0x14079469A):
constexpr size_t kOffOnlineCoreWin32        = 0x58u;
constexpr size_t kOffOnlineWin32Initialized = 0xE48u;
constexpr size_t kOffOnlineWin32OriginHelper = 0x16E8u;

// Expected 16-byte function prologues in unpacked NFS14.exe .text:
constexpr uint8_t kSigOnRichPresenceChanged[16] = {
    0x40, 0x53, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00,
    0x00, 0x48, 0x8B, 0x05, 0x20, 0xB0, 0x27, 0x01,
};
constexpr uint8_t kSigSetRichPresenceState[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigSetRichPresenceCarMap[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigFormatRichPresence[16] = {
    0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC,
    0x50, 0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF,
};
constexpr uint8_t kSigLocFormatString[16] = {
    0x4C, 0x89, 0x44, 0x24, 0x18, 0x4C, 0x89, 0x4C,
    0x24, 0x20, 0x53, 0x57, 0x48, 0x83, 0xEC, 0x38,
};
constexpr uint8_t kSigLocLookup[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F,
};
constexpr uint8_t kSigLocGetLanguage[16] = {
    0x48, 0x83, 0xEC, 0x28, 0xE8, 0x87, 0xFF, 0xFF,
    0xFF, 0x48, 0x85, 0xC0, 0x74, 0x0E, 0x48, 0x8B,
};

struct NativeRichPresenceState {
    uint32_t activity;         // +0x00: 0=freedrive, 1=racing/chasing, 2=fleeing
    uint8_t  isIdle;           // +0x04
    uint8_t  isCop;            // +0x05
    uint8_t  isRacer;          // +0x06
    uint8_t  copBustedRacer;   // +0x07
    uint8_t  racerWonRace;     // +0x08
    uint8_t  inSafeHouse;      // +0x09
    uint8_t  pad[2];           // +0x0A
    uint32_t vehicleContextId; // +0x0C
};
static_assert(sizeof(NativeRichPresenceState) == 16, "NativeRichPresenceState must be 16 bytes");

struct CarMapEntry {
    uint32_t    vehicleContextId = 0u;
    std::string sid;
};

using FnOnRichPresenceChanged = void(__fastcall*)(void* self);
using FnSetRichPresenceState  = void(__fastcall*)(void* onlineWrapper, const NativeRichPresenceState* state);
using FnSetRichPresenceCarMap = void(__fastcall*)(void* onlineWrapper, const void* carMap);
using FnFormatRichPresence    = void(__fastcall*)(void* rpMgr, int32_t mode, uint32_t carId, int32_t count, char* outBuf, uint32_t outCap);
using FnLocFormatString       = bool(__fastcall*)(char* outBuf, int32_t outCap, const char* sid, uintptr_t arg0, uintptr_t arg1, uintptr_t arg2);
using FnLocLookup             = void(__fastcall*)(const char* sid, char* outBuf, uint32_t outCap);
using FnLocGetLanguage        = int32_t(__fastcall*)();

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline>         g_onRichPresenceChangedHook{};
ru::NoDestruct<SafetyHookInline>         g_setRichPresenceStateHook{};
ru::NoDestruct<SafetyHookInline>         g_setRichPresenceCarMapHook{};
ru::NoDestruct<DiscordIpcClient>         g_ipcClient{};
ru::NoDestruct<std::vector<CarMapEntry>> g_carMapCache{};
SRWLOCK                                  g_carMapLock = SRWLOCK_INIT;
ru::NoDestruct<std::string>              g_clientId{};
ru::NoDestruct<std::string>              g_cachedStatus{};
SRWLOCK                                  g_cachedStatusLock = SRWLOCK_INIT;
SRWLOCK                                  g_toggleLock       = SRWLOCK_INIT;

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_enabled{false};
std::atomic<bool>     g_formatStringVerified{false};
std::atomic<bool>     g_fallbackLocVerified{false};
std::atomic<uint32_t> g_activeHookCalls{0};

ru::seh::FaultSite g_faultOnChangedRead{"DiscordRP.OnChangedRead"};
ru::seh::FaultSite g_faultFormatFallback{"DiscordRP.FormatFallback"};
ru::seh::FaultSite g_faultCarMapWalk{"DiscordRP.CarMapWalk"};
ru::seh::FaultSite g_faultStateFallback{"DiscordRP.StateFallback"};

void LogInfoBridge(const char* msg) noexcept {
    ru::log::Info("%s", msg);
}
void LogDebugBridge(const char* msg) noexcept {
    ru::log::Debug("%s", msg);
}
void LogWarnBridge(const char* msg) noexcept {
    ru::log::Warn("%s", msg);
}

void PublishRichPresenceStatus(std::string_view rawText) noexcept {
    std::string clamped = ClampUtf8(rawText, 128u);
    if (clamped.empty()) {
        return;
    }

    AcquireSRWLockExclusive(&g_cachedStatusLock);
    *g_cachedStatus = clamped;
    ReleaseSRWLockExclusive(&g_cachedStatusLock);

    if (g_enabled.load(std::memory_order_acquire)) {
        g_ipcClient->SetStatus(clamped);
    }
}

bool StartIpcWithCachedStatusLocked() noexcept {
    std::string initialStatus;
    AcquireSRWLockShared(&g_cachedStatusLock);
    initialStatus = *g_cachedStatus;
    ReleaseSRWLockShared(&g_cachedStatusLock);

    DiscordIpcConfig ipcCfg{};
    ipcCfg.clientId = g_clientId->empty() ? kDefaultDiscordClientId : g_clientId->c_str();
    ipcCfg.initialDetails = initialStatus.empty() ? nullptr : initialStatus.c_str();
    ipcCfg.logInfo  = &LogInfoBridge;
    ipcCfg.logDebug = &LogDebugBridge;
    ipcCfg.logWarn  = &LogWarnBridge;

    if (!g_ipcClient->Start(ipcCfg)) {
        return false;
    }

    g_enabled.store(true, std::memory_order_release);

    std::string latestStatus;
    AcquireSRWLockShared(&g_cachedStatusLock);
    latestStatus = *g_cachedStatus;
    ReleaseSRWLockShared(&g_cachedStatusLock);

    if (!latestStatus.empty() && latestStatus != initialStatus) {
        g_ipcClient->SetStatus(latestStatus);
    }
    return true;
}

bool SafeReadFixedCStr(uintptr_t addr, char* outBuf, size_t maxBytes) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || maxBytes == 0u) {
        return false;
    }
    __try {
        size_t i = 0u;
        for (; i + 1u < maxBytes; ++i) {
            const char ch = reinterpret_cast<const char*>(addr)[i];
            if (ch == '\0') {
                break;
            }
            outBuf[i] = ch;
        }
        outBuf[i] = '\0';
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultOnChangedRead, GetExceptionCode())) {
        outBuf[0] = '\0';
        return false;
    }
}

bool TryFormatViaNativeManager(
    void* rpMgr,
    int32_t mode,
    uint32_t carId,
    int32_t count,
    char* outBuf,
    size_t outCap) noexcept {
    if (!rpMgr || !g_formatStringVerified.load(std::memory_order_acquire)) {
        return false;
    }
    const auto fn = reinterpret_cast<FnFormatRichPresence>(kAddrFormatRichPresence);
    __try {
        std::memset(outBuf, 0, outCap);
        fn(rpMgr, mode, carId, count, outBuf, static_cast<uint32_t>(outCap));
        outBuf[outCap - 1u] = '\0';
        return outBuf[0] != '\0';
    } __except (ru::seh::RecordFaultFilter(g_faultFormatFallback, GetExceptionCode())) {
        outBuf[0] = '\0';
        return false;
    }
}

bool TryCheckActiveOriginPath(void* onlineWrapper) noexcept {
    if (!onlineWrapper) {
        return false;
    }
    uintptr_t onlineCore = 0u;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(onlineWrapper), onlineCore) ||
        !ru::seh::IsPlausibleUserPtr(onlineCore)) {
        return false;
    }
    uintptr_t onlineWin32 = 0u;
    if (!ru::seh::SafeReadPtr(onlineCore + kOffOnlineCoreWin32, onlineWin32) ||
        !ru::seh::IsPlausibleUserPtr(onlineWin32)) {
        return false;
    }
    uint32_t inited = 0u;
    uintptr_t originHelper = 0u;
    if (!ru::seh::SafeReadU32(onlineWin32 + kOffOnlineWin32Initialized, inited) ||
        !ru::seh::SafeReadPtr(onlineWin32 + kOffOnlineWin32OriginHelper, originHelper)) {
        return false;
    }
    return inited != 0u && originHelper != 0u;
}

bool ReadCarMapNodeSeh(
    uintptr_t node,
    uint32_t& outKey,
    char (&outSid)[128],
    size_t& outSidLen,
    uintptr_t& outRight,
    uintptr_t& outLeft) noexcept {
    outKey = 0u;
    outSid[0] = '\0';
    outSidLen = 0u;
    outRight = 0u;
    outLeft = 0u;
    __try {
        outKey = *reinterpret_cast<const uint32_t*>(node + 0x18u);
        const char* sidPtr = *reinterpret_cast<const char* const*>(node + 0x20u);
        if (sidPtr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(sidPtr))) {
            size_t len = 0u;
            while (len + 1u < sizeof(outSid) && sidPtr[len] != '\0') {
                outSid[len] = sidPtr[len];
                ++len;
            }
            outSid[len] = '\0';
            outSidLen = len;
        }
        outRight = *reinterpret_cast<const uintptr_t*>(node + 0x00u);
        outLeft  = *reinterpret_cast<const uintptr_t*>(node + 0x08u);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultCarMapWalk, GetExceptionCode())) {
        return false;
    }
}

bool ReadCarMapEntriesSeh(const void* carMap, std::vector<CarMapEntry>& outEntries) noexcept {
    outEntries.clear();
    if (!carMap) {
        return false;
    }

    const auto mapBase = reinterpret_cast<uintptr_t>(carMap);
    uintptr_t rootRaw = 0u;
    if (!ru::seh::SafeReadPtr(mapBase + 0x18u, rootRaw)) {
        return false;
    }
    const uintptr_t root = rootRaw & ~1ULL;
    if (!ru::seh::IsPlausibleUserPtr(root)) {
        return true;
    }

    constexpr size_t kMaxNodes = 512u;
    uintptr_t stack[kMaxNodes]{};
    size_t sp = 0u;
    stack[sp++] = root;

    size_t visited = 0u;
    while (sp > 0u && visited < kMaxNodes) {
        const uintptr_t node = stack[--sp];
        if (!ru::seh::IsPlausibleUserPtr(node)) {
            continue;
        }
        ++visited;

        uint32_t key = 0u;
        char sidBuf[128]{};
        size_t sidLen = 0u;
        uintptr_t right = 0u;
        uintptr_t left = 0u;
        if (!ReadCarMapNodeSeh(node, key, sidBuf, sidLen, right, left)) {
            return false;
        }
        if (sidLen > 0u) {
            outEntries.push_back(CarMapEntry{key, std::string(sidBuf, sidLen)});
        }
        if (ru::seh::IsPlausibleUserPtr(right) && sp < kMaxNodes) {
            stack[sp++] = right;
        }
        if (ru::seh::IsPlausibleUserPtr(left) && sp < kMaxNodes) {
            stack[sp++] = left;
        }
    }
    return true;
}

bool SafeCopyRichPresenceState(const NativeRichPresenceState* src, NativeRichPresenceState& dst) noexcept {
    if (!src || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(src))) {
        return false;
    }
    __try {
        dst = *src;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultStateFallback, GetExceptionCode())) {
        return false;
    }
}

std::string LookupCachedCarSid(uint32_t vehicleContextId) {
    std::string result = kFallbackCarRpSid;
    AcquireSRWLockShared(&g_carMapLock);
    for (const CarMapEntry& entry : *g_carMapCache) {
        if (entry.vehicleContextId == vehicleContextId) {
            result = entry.sid;
            break;
        }
    }
    ReleaseSRWLockShared(&g_carMapLock);
    return result;
}

uint32_t ComputeSoloMode(const NativeRichPresenceState& s) noexcept {
    if (s.copBustedRacer != 0u) {
        return 16u;
    }
    if (s.racerWonRace != 0u) {
        return 15u;
    }
    if (s.isIdle != 0u) {
        return 19u;
    }
    if (s.isCop != 0u) {
        if (s.inSafeHouse != 0u) {
            return 17u;
        }
        return (s.activity == 0u) ? 3u : 12u;
    }
    if (s.isRacer != 0u) {
        if (s.inSafeHouse != 0u) {
            return 18u;
        }
        if (s.activity == 0u) {
            return 0u;
        }
        return (s.activity == 1u) ? 6u : 9u;
    }
    return 19u;
}

bool TryFormatFallbackSoloState(
    const NativeRichPresenceState& state,
    const char* carSid,
    char* outBuf,
    size_t outCap) noexcept {
    if (!g_fallbackLocVerified.load(std::memory_order_acquire) || !carSid || !outBuf || outCap == 0u) {
        return false;
    }

    const uint32_t mode = ComputeSoloMode(state);
    if (mode >= kRichPresenceModeCount) {
        return false;
    }

    const auto fnGetLang = reinterpret_cast<FnLocGetLanguage>(kAddrLocGetLanguage);
    const auto fnLookup  = reinterpret_cast<FnLocLookup>(kAddrLocLookup);
    const auto fnFormat  = reinterpret_cast<FnLocFormatString>(kAddrLocFormatString);

    __try {
        bool useVowel = false;
        if (fnGetLang() == 0) {
            char carLoc[128]{};
            fnLookup(carSid, carLoc, sizeof(carLoc));
            const unsigned char c = static_cast<unsigned char>(carLoc[0]);
            if (c == 'A' || c == 'E' || c == 'I' || c == 'O' || c == 'U' ||
                c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u') {
                useVowel = true;
            }
        }

        const uintptr_t entryAddr = kAddrRichPresenceModeTable + static_cast<uintptr_t>(mode) * kRichPresenceEntryStride;
        const char* rpSid = *reinterpret_cast<const char* const*>(entryAddr + (useVowel ? 0x08u : 0x00u));
        const uint32_t arg0Type = *reinterpret_cast<const uint32_t*>(entryAddr + 0x20u);
        if (!rpSid || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rpSid))) {
            return false;
        }

        const uintptr_t arg0 = (arg0Type == 0u) ? reinterpret_cast<uintptr_t>(carSid) : 0u;
        std::memset(outBuf, 0, outCap);
        (void)fnFormat(outBuf, static_cast<int32_t>(outCap), rpSid, arg0, 0u, 0u);
        outBuf[outCap - 1u] = '\0';
        return outBuf[0] != '\0';
    } __except (ru::seh::RecordFaultFilter(g_faultStateFallback, GetExceptionCode())) {
        outBuf[0] = '\0';
        return false;
    }
}

void __fastcall Hooked_OnRichPresenceChanged(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (static_cast<bool>(*g_onRichPresenceChangedHook)) {
        g_onRichPresenceChangedHook->call<void>(self);
    }

    if (!self) {
        return;
    }

    const auto rpBase = reinterpret_cast<uintptr_t>(self);
    uintptr_t originHelper = 0u;
    if (!ru::seh::SafeReadPtr(rpBase + kOffRpOriginHelper, originHelper)) {
        ru::seh::ReportFaultOnce(g_faultOnChangedRead);
        return;
    }

    char textBuf[128]{};
    if (originHelper != 0u) {
        if (SafeReadFixedCStr(rpBase + kOffRpTextBuf, textBuf, kRpTextBufCapacity) && textBuf[0] != '\0') {
            PublishRichPresenceStatus(textBuf);
        } else {
            ru::seh::ReportFaultOnce(g_faultOnChangedRead);
        }
        return;
    }

    int32_t mode = 0;
    int32_t count = 0;
    uint32_t carId = 0u;
    if (ru::seh::SafeReadI32(rpBase + kOffRpMode, mode) &&
        ru::seh::SafeReadI32(rpBase + kOffRpNearbyCount, count) &&
        ru::seh::SafeReadU32(rpBase + kOffRpVehicleId, carId)) {
        if (TryFormatViaNativeManager(self, mode, carId, count, textBuf, sizeof(textBuf))) {
            PublishRichPresenceStatus(textBuf);
        } else {
            ru::seh::ReportFaultOnce(g_faultFormatFallback);
        }
    }
}

void __fastcall Hooked_SetRichPresenceCarMap(void* onlineWrapper, const void* carMap) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    std::vector<CarMapEntry> parsed;
    if (ReadCarMapEntriesSeh(carMap, parsed)) {
        AcquireSRWLockExclusive(&g_carMapLock);
        *g_carMapCache = std::move(parsed);
        ReleaseSRWLockExclusive(&g_carMapLock);
    } else {
        ru::seh::ReportFaultOnce(g_faultCarMapWalk);
    }

    if (static_cast<bool>(*g_setRichPresenceCarMapHook)) {
        g_setRichPresenceCarMapHook->call<void>(onlineWrapper, carMap);
    }
}

void __fastcall Hooked_SetRichPresenceState(void* onlineWrapper, const NativeRichPresenceState* state) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (static_cast<bool>(*g_setRichPresenceStateHook)) {
        g_setRichPresenceStateHook->call<void>(onlineWrapper, state);
    }

    if (!state || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(state))) {
        return;
    }

    // When Origin/EA App initialization succeeded, presence_thr -> 0x14079E150 handles updates
    // with full multiplayer friend/stranger counts. Otherwise fall back to formatting solo state.
    if (TryCheckActiveOriginPath(onlineWrapper)) {
        return;
    }

    NativeRichPresenceState stateCopy{};
    if (!SafeCopyRichPresenceState(state, stateCopy)) {
        ru::seh::ReportFaultOnce(g_faultStateFallback);
        return;
    }

    const std::string carSid = LookupCachedCarSid(stateCopy.vehicleContextId);
    char textBuf[128]{};
    if (TryFormatFallbackSoloState(stateCopy, carSid.c_str(), textBuf, sizeof(textBuf))) {
        PublishRichPresenceStatus(textBuf);
    } else {
        ru::seh::ReportFaultOnce(g_faultStateFallback);
    }
}

bool VerifyLocLookupWithHookTolerance() noexcept {
    if (!ru::hooks::VerifyFunctionPdata(kAddrLocLookup, kAddrLocLookupEnd, "LocLookup", true)) {
        return false;
    }
    if (!ru::mem::IsMemoryReadable(kAddrLocLookup, sizeof(kSigLocLookup))) {
        ru::log::Warn("DiscordRichPresence: LocLookup prologue unreadable.");
        return false;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(kAddrLocLookup);
    if (std::memcmp(bytes, kSigLocLookup, sizeof(kSigLocLookup)) == 0) {
        return true;
    }
    if (bytes[0] == 0xE9u &&
        std::memcmp(bytes + 5u, kSigLocLookup + 5u, sizeof(kSigLocLookup) - 5u) == 0) {
        return true;
    }
    if (bytes[0] == 0xFFu && bytes[1] == 0x25u &&
        std::memcmp(bytes + 14u, kSigLocLookup + 14u, sizeof(kSigLocLookup) - 14u) == 0) {
        return true;
    }
    ru::log::Warn("DiscordRichPresence: LocLookup prologue signature mismatch.");
    return false;
}

} // namespace

void InstallDiscordRichPresence(bool enabled, const char* clientIdOverride) noexcept {
    if (g_installed.load(std::memory_order_acquire)) {
        return;
    }

    *g_clientId = (clientIdOverride && clientIdOverride[0] != '\0')
        ? clientIdOverride
        : kDefaultDiscordClientId;

    const bool formatOk = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrFormatRichPresence,
        kAddrFormatRichPresenceEnd,
        kSigFormatRichPresence,
        sizeof(kSigFormatRichPresence),
        "RichPresenceManager::formatString",
        true);
    g_formatStringVerified.store(formatOk, std::memory_order_release);

    const bool locOk =
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrLocFormatString,
            kAddrLocFormatStringEnd,
            kSigLocFormatString,
            sizeof(kSigLocFormatString),
            "LocFormatString",
            true) &&
        VerifyLocLookupWithHookTolerance() &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrLocGetLanguage,
            kAddrLocGetLanguageEnd,
            kSigLocGetLanguage,
            sizeof(kSigLocGetLanguage),
            "LocGetLanguage",
            true);
    g_fallbackLocVerified.store(locOk, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls);

    if (!tx.AddInlineVerified(
            g_onRichPresenceChangedHook,
            kAddrOnRichPresenceChanged,
            kAddrOnRichPresenceChangedEnd,
            kSigOnRichPresenceChanged,
            sizeof(kSigOnRichPresenceChanged),
            reinterpret_cast<void*>(&Hooked_OnRichPresenceChanged),
            "OriginRichPresenceManager::onRichPresenceChanged",
            true)) {
        ru::log::Warn("DiscordRichPresence: hook verification failed at onRichPresenceChanged; disabled.");
        return;
    }

    if (!tx.AddInlineVerified(
            g_setRichPresenceCarMapHook,
            kAddrSetRichPresenceCarMap,
            kAddrSetRichPresenceCarMapEnd,
            kSigSetRichPresenceCarMap,
            sizeof(kSigSetRichPresenceCarMap),
            reinterpret_cast<void*>(&Hooked_SetRichPresenceCarMap),
            "OnlineManager::setRichPresenceCarMap",
            true)) {
        ru::log::Warn("DiscordRichPresence: hook verification failed at setRichPresenceCarMap; disabled.");
        return;
    }

    if (!tx.AddInlineVerified(
            g_setRichPresenceStateHook,
            kAddrSetRichPresenceState,
            kAddrSetRichPresenceStateEnd,
            kSigSetRichPresenceState,
            sizeof(kSigSetRichPresenceState),
            reinterpret_cast<void*>(&Hooked_SetRichPresenceState),
            "OnlineManager::setRichPresenceState",
            true)) {
        ru::log::Warn("DiscordRichPresence: hook verification failed at setRichPresenceState; disabled.");
        return;
    }

    tx.Commit();
    g_installed.store(true, std::memory_order_release);

    if (enabled) {
        AcquireSRWLockExclusive(&g_toggleLock);
        const bool started = StartIpcWithCachedStatusLocked();
        ReleaseSRWLockExclusive(&g_toggleLock);

        if (started) {
            ru::log::Info(
                "DiscordRichPresence: active (client_id=%s, formatVerified=%d, fallbackLocVerified=%d).",
                g_clientId->c_str(),
                formatOk ? 1 : 0,
                locOk ? 1 : 0);
        } else {
            ru::log::Warn("DiscordRichPresence: hooks installed, but Discord IPC worker failed to start.");
        }
    } else {
        g_enabled.store(false, std::memory_order_release);
        ru::log::Info(
            "DiscordRichPresence: hooks installed (currently disabled via config; formatVerified=%d, fallbackLocVerified=%d).",
            formatOk ? 1 : 0,
            locOk ? 1 : 0);
    }
}

void SetDiscordRichPresenceEnabled(bool enabled) noexcept {
    AcquireSRWLockExclusive(&g_toggleLock);

    if (!g_installed.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_toggleLock);
        if (enabled) {
            ru::log::Warn("DiscordRichPresence: cannot enable live because hooks are not installed.");
        }
        return;
    }

    if (enabled == g_enabled.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_toggleLock);
        return;
    }

    if (enabled) {
        if (StartIpcWithCachedStatusLocked()) {
            ru::log::Info("DiscordRichPresence: enabled live (client_id=%s).", g_clientId->c_str());
        } else {
            ru::log::Warn("DiscordRichPresence: failed to start Discord IPC worker on live enable.");
        }
    } else {
        g_enabled.store(false, std::memory_order_release);
        g_ipcClient->Stop();
        ru::log::Info("DiscordRichPresence: disabled live (activity cleared, IPC stopped).");
    }

    ReleaseSRWLockExclusive(&g_toggleLock);
}

bool IsDiscordRichPresenceEnabled() noexcept {
    return g_enabled.load(std::memory_order_acquire);
}

void ShutdownDiscordRichPresence(bool inDllMain) noexcept {
    const bool wasInstalled = g_installed.exchange(false, std::memory_order_acq_rel);

    if (wasInstalled) {
        if (*g_onRichPresenceChangedHook) {
            g_onRichPresenceChangedHook->disable();
        }
        if (*g_setRichPresenceCarMapHook) {
            g_setRichPresenceCarMapHook->disable();
        }
        if (*g_setRichPresenceStateHook) {
            g_setRichPresenceStateHook->disable();
        }
        if (ru::hooks::DrainActiveCalls(g_activeHookCalls)) {
            g_onRichPresenceChangedHook->reset();
            g_setRichPresenceCarMapHook->reset();
            g_setRichPresenceStateHook->reset();
        }
    }

    AcquireSRWLockExclusive(&g_toggleLock);
    g_enabled.store(false, std::memory_order_release);
    g_ipcClient->Stop(inDllMain);
    ReleaseSRWLockExclusive(&g_toggleLock);

    if (wasInstalled) {
        ru::log::Info("DiscordRichPresence: shut down cleanly.");
    }
}

} // namespace ru::gameplay
