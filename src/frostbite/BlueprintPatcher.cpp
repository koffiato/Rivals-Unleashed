// SPDX-License-Identifier: MIT
#include "frostbite/BlueprintPatcher.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <winnt.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ru::frostbite {
namespace {

ru::seh::FaultSite g_memFault{"BlueprintPatcher::MemoryAccess"};

// NFS14.exe v1.4.0.0 x64 section virtual address bounds (ImageBase = 0x140000000).
constexpr uintptr_t kExeBase       = 0x140000000ULL;
constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
constexpr uintptr_t kCodeStart     = 0x140001000ULL;
constexpr uintptr_t kCodeEnd       = 0x1413A961CULL; // End of .text + ctr
constexpr uintptr_t kRdataStart    = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd      = ru::frostbite::kRdataEnd;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// Verified Frostbite 3 EntityFactory / ReferenceObject / FullEntityBus entry points in NFS14.exe
// (.pdata / .xdata / .rdata verified). Hooking pre-FullEntityBus entry points guarantees that
// DataBusData::m_propertyConnections is ALWAYS rewired BEFORE FullEntityBus copies and sorts it.
// NOTE: Never install heuristic mid-hooks across [0x140230000..0x140247000]; functions like
// 0x1402448A0 (EntityBus::release) write destructor vtables and run millions of times during
// level streaming/unloading.
constexpr uintptr_t kAddrFullEntityBusCtor                 = 0x1402335A0ULL; // .pdata 0x1402335A0..0x1402339BB
constexpr uintptr_t kAddrEntityBusCreate                   = 0x140238630ULL; // .pdata 0x140238630..0x1402387A3
constexpr uintptr_t kAddrFullEntityBusCreateHelper         = 0x140239220ULL; // .pdata 0x140239220..0x1402392C3
constexpr uintptr_t kAddrBaseRefObjectCreate               = 0x1402B9900ULL; // .pdata 0x1402B9900..0x1402B992B
constexpr uintptr_t kAddrLogicRefObjectCreate              = 0x1402B99E0ULL; // prolog=0x04
constexpr uintptr_t kAddrWorldPartRefObjectCreate          = 0x1402B9AF0ULL; // prolog=0x06
constexpr uintptr_t kAddrStreamedLogicRefObjectCreate      = 0x14040ACA0ULL; // .pdata 0x14040ACA0..0x14040ACCE
constexpr uintptr_t kAddrStreamedWorldPartRefObjectCreate  = 0x14040AE30ULL; // .pdata 0x14040AE30..0x14040AE60

constexpr uint8_t kExpectedFullEntityBusProlog[15] = {
    0x48, 0x89, 0x54, 0x24, 0x10,
    0x48, 0x89, 0x4C, 0x24, 0x08,
    0x55, 0x56, 0x57, 0x41, 0x54,
};

constexpr uint8_t kExpectedEntityBusCreateProlog[19] = {
    0x48, 0x8B, 0xC4,
    0x4C, 0x89, 0x40, 0x18,
    0x56, 0x57,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x83, 0xEC, 0x60,
};

constexpr uint8_t kExpectedFullEntityBusHelperProlog[9] = {
    0x40, 0x56, 0x57, 0x41, 0x56,
    0x48, 0x83, 0xEC, 0x50,
};

constexpr uint8_t kExpectedBaseRefObjCreateProlog[11] = {
    0x40, 0x53,
    0x48, 0x83, 0xEC, 0x30,
    0x48, 0x8D, 0x4C, 0x24, 0x20,
};

constexpr uint8_t kExpectedLogicRefObjCreateProlog[14] = {
    0x48, 0x83, 0xEC, 0x38,
    0x8B, 0x4A, 0x24,
    0x48, 0x8B, 0x82, 0xB0, 0x00, 0x00, 0x00,
};

constexpr uint8_t kExpectedWorldPartRefObjCreateProlog[11] = {
    0x40, 0x53,
    0x48, 0x83, 0xEC, 0x30,
    0x48, 0x8D, 0x4C, 0x24, 0x20,
};

constexpr uint8_t kExpectedStreamedRefObjCreateProlog[14] = {
    0x40, 0x53,
    0x48, 0x83, 0xEC, 0x30,
    0x4C, 0x8B, 0xC2,
    0x48, 0x8D, 0x54, 0x24, 0x20,
};

// Frostbite 32-bit DJB2-XOR (seed 5381) field hashes for Schematics PropertyConnection rewiring.
constexpr fb::s32 kField_RaceVehicleTransform  = static_cast<fb::s32>(0x054E3844u);
constexpr fb::s32 kField_RPM                   = static_cast<fb::s32>(0x0B8809EAu);
constexpr fb::s32 kField_Transform             = static_cast<fb::s32>(0x87525469u);
constexpr fb::s32 kField_WeaponTransform       = static_cast<fb::s32>(0x0132AF2Bu);
constexpr fb::s32 kField_Out                   = static_cast<fb::s32>(0x0B87DF4Bu);
constexpr fb::s32 kField_TargetTransform       = static_cast<fb::s32>(0x37501398u);
constexpr fb::s32 kField_BlueprintTransform    = static_cast<fb::s32>(0xE790F446u);

constexpr fb::s32 kField_InterpolatedTransform = static_cast<fb::s32>(0xDCAE85AAu);
constexpr fb::s32 kField_InterpolatedRpm       = static_cast<fb::s32>(0x1DD6F529u);
constexpr fb::s32 kField_InterpolatedOut       = static_cast<fb::s32>(0x1DD6C2C8u);

// Immutable reflection lookup tables populated once via EnsureCatalogReady().
SRWLOCK g_catalogLock = SRWLOCK_INIT;
int g_catalogAttempts = 0;
std::atomic<bool> g_catalogValid{false};
ru::NoDestruct<std::unordered_map<uintptr_t, const fb::ClassInfo*>> g_vtableToClassInfo{};
ru::NoDestruct<std::unordered_map<uintptr_t, const fb::ClassInfo*>> g_dataBusVtables{};
ru::NoDestruct<std::unordered_map<uintptr_t, const fb::ClassInfo*>> g_refObjVtables{};
ru::NoDestruct<std::unordered_map<uintptr_t, const fb::ClassInfo*>> g_prefabBpVtables{};
ru::NoDestruct<std::unordered_map<uintptr_t, const fb::ClassInfo*>> g_objectBpVtables{};
ru::NoDestruct<std::unordered_set<uintptr_t>> g_levelBusVtables{};
static_assert(std::is_trivially_destructible_v<decltype(g_vtableToClassInfo)>);
static_assert(std::is_trivially_destructible_v<decltype(g_dataBusVtables)>);
static_assert(std::is_trivially_destructible_v<decltype(g_refObjVtables)>);
static_assert(std::is_trivially_destructible_v<decltype(g_prefabBpVtables)>);
static_assert(std::is_trivially_destructible_v<decltype(g_objectBpVtables)>);
static_assert(std::is_trivially_destructible_v<decltype(g_levelBusVtables)>);

// Live-verified defaults in NFS14.exe v1.4.0.0:
// DataBusData::PropertyConnections = +0x18, sizeof(PropertyConnection) = 0x20,
// ReferenceObjectData::Blueprint = +0x18, PrefabBlueprint::Objects = +0x40, ObjectBlueprint::Object = +0x40.
size_t g_propConnOffset        = 0x18;
size_t g_propConnStride        = sizeof(fb::PropertyConnection);
size_t g_refObjBlueprintOffset = 0x18;
size_t g_prefabObjectsOffset   = 0x40;
size_t g_objectBpObjectOffset  = 0x40;
bool   g_enableRuleA           = false;
bool   g_enableRuleBC          = false;

struct BusSignature {
    uintptr_t vft = 0;
    uintptr_t namePtr = 0;
    uintptr_t connsAddr = 0;
    fb::s32 connCount = 0;
    fb::s32 probeConnIdx = -1;
    fb::s32 expectedFieldId = 0;

    bool matchesHeader(uintptr_t inVft, uintptr_t inNamePtr, uintptr_t inConnsAddr, fb::s32 inConnCount) const noexcept {
        return vft == inVft &&
               namePtr == inNamePtr &&
               connsAddr == inConnsAddr &&
               connCount == inConnCount;
    }

    bool operator==(const BusSignature& other) const noexcept {
        return vft == other.vft &&
               namePtr == other.namePtr &&
               connsAddr == other.connsAddr &&
               connCount == other.connCount &&
               probeConnIdx == other.probeConnIdx &&
               expectedFieldId == other.expectedFieldId;
    }
};

// Runtime maps protected by slim reader/writer lock (held ONLY for O(1) hash insert/lookup,
// NEVER held across blueprint traversal, SEH probes, or logging).
constexpr size_t kVisitedBusesInitialReserve = 8192u;
constexpr size_t kMaxVisitedBuses            = 131072u;
SRWLOCK g_stateLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_inFlightCv = CONDITION_VARIABLE_INIT;
ru::NoDestruct<std::unordered_map<uintptr_t, BusSignature>> g_visitedBuses{};
ru::NoDestruct<std::unordered_map<uintptr_t, DWORD>> g_inFlightBuses{};
ru::NoDestruct<std::unordered_map<uintptr_t, uintptr_t>> g_interpolatedMultipliers{};
ru::NoDestruct<std::unordered_set<std::string>> g_loggedRewiredAssets{};
static_assert(std::is_trivially_destructible_v<decltype(g_visitedBuses)>);
static_assert(std::is_trivially_destructible_v<decltype(g_inFlightBuses)>);
static_assert(std::is_trivially_destructible_v<decltype(g_interpolatedMultipliers)>);
static_assert(std::is_trivially_destructible_v<decltype(g_loggedRewiredAssets)>);

// Low-contention, zero-TLS per-thread MRU cache for EntityBus scanning (invalidates automatically if
// an EntityBus heap block is recycled with new internal pointers). Up to 64 threads claim dedicated
// banks via ownerTid; past 64 threads, g_entityBusVictimCursor reuses banks round-robin and
// TryAcquireSRWLockExclusive(&bank->lock) guards all reads and writes to bank.entries.
struct EntityBusCacheEntry {
    uintptr_t busAddr;
    uintptr_t sig1;
    uintptr_t sig2;
    uintptr_t sig3;
    uint64_t  epoch;
};

#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
struct alignas(64) ThreadEntityBusCacheBank {
    std::atomic<DWORD> ownerTid{0};
    SRWLOCK            lock = SRWLOCK_INIT;
    EntityBusCacheEntry entries[8]{};
};
#pragma warning(pop)

static_assert(std::atomic<DWORD>::is_always_lock_free);
static_assert(std::is_trivially_destructible_v<ThreadEntityBusCacheBank>);
ThreadEntityBusCacheBank g_entityBusCacheBanks[64]{};
std::atomic<uint64_t>    g_entityBusCacheEpoch{1};
std::atomic<uint32_t>    g_entityBusVictimCursor{0};

ThreadEntityBusCacheBank* AcquireThreadEntityBusCacheBank() noexcept {
    const DWORD tid = GetCurrentThreadId();
    if (tid == 0) {
        return nullptr;
    }
    for (DWORD probe = 0; probe < 4U; ++probe) {
        ThreadEntityBusCacheBank& bank =
            g_entityBusCacheBanks[((tid * 2654435761U) + probe) & 63U];
        DWORD owner = bank.ownerTid.load(std::memory_order_acquire);
        if (owner == tid) {
            return &bank;
        }
        if (owner == 0 &&
            bank.ownerTid.compare_exchange_strong(
                owner, tid, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return &bank;
        }
        if (owner == tid) {
            return &bank;
        }
    }
    // Reuse banks round-robin past 64 threads; TryAcquireSRWLockExclusive protects bank.entries.
    const uint32_t victimIdx = g_entityBusVictimCursor.fetch_add(1U, std::memory_order_relaxed) & 63U;
    ThreadEntityBusCacheBank& victim = g_entityBusCacheBanks[victimIdx];
    victim.ownerTid.store(tid, std::memory_order_release);
    return &victim;
}

// Persistent mid-hooks kept alive for process lifetime (NoDestruct skips ExitProcess CRT teardown).
ru::NoDestruct<SafetyHookMid> g_entityBusCreateHook{};
ru::NoDestruct<SafetyHookMid> g_fullEntityBusHelperHook{};
ru::NoDestruct<SafetyHookMid> g_fullEntityBusCtorHook{};
ru::NoDestruct<SafetyHookMid> g_baseRefObjCreateHook{};
ru::NoDestruct<SafetyHookMid> g_logicRefObjCreateHook{};
ru::NoDestruct<SafetyHookMid> g_worldPartRefObjCreateHook{};
ru::NoDestruct<SafetyHookMid> g_streamedLogicRefObjCreateHook{};
ru::NoDestruct<SafetyHookMid> g_streamedWorldPartRefObjCreateHook{};
std::atomic<bool> g_installed{false};
std::atomic<bool> g_hooksInstalled{false};
SRWLOCK g_installHooksLock = SRWLOCK_INIT;

constexpr size_t kMaxPreInstantiateCallbacks = 8;
SRWLOCK g_callbackRegLock = SRWLOCK_INIT;
std::atomic<PreInstantiateBlueprintCallback> g_preInstantiateCallbacks[kMaxPreInstantiateCallbacks]{};
std::atomic<size_t> g_preInstantiateCallbackCount{0};
std::atomic<size_t> g_interpolatedMultiplierCount{0};

// ============================================================================
// Zero-Syscall User-Mode SEH Memory Readers (Replaces hot-path VirtualQuery)
// ============================================================================

__forceinline bool IsPlausibleUserAddr(uintptr_t addr) noexcept {
    return ru::seh::IsPlausibleUserPtr(addr);
}

__forceinline bool IsPlausibleInstanceAddr(uintptr_t addr) noexcept {
    if (!IsPlausibleUserAddr(addr) || (addr & 0x7ULL) != 0) {
        return false;
    }
    if (addr >= kExeBase && addr < kDataStart) {
        return false;
    }
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    if (tib) {
        const auto stackLo = reinterpret_cast<uintptr_t>(tib->StackLimit);
        const auto stackHi = reinterpret_cast<uintptr_t>(tib->StackBase);
        if (addr >= stackLo && addr < stackHi) {
            return false;
        }
    }
    return true;
}

bool SafeReadPtrSeh(uintptr_t addr, uintptr_t& outVal) noexcept {
    return ru::seh::SafeReadPtr(addr, outVal);
}

bool SafeReadI32Seh(uintptr_t addr, fb::s32& outVal) noexcept {
    return ru::seh::SafeReadI32(addr, outVal);
}

bool SafeTouchSpanSeh(uintptr_t addr, size_t byteLen) noexcept {
    if (!IsPlausibleUserAddr(addr) || byteLen == 0 || addr > 0x00007FFFFFFEFFFFULL - byteLen) {
        return false;
    }
    __try {
        const auto* p = reinterpret_cast<const volatile uint8_t*>(addr);
        (void)p[0];
        for (size_t off = 4096; off < byteLen; off += 4096) {
            (void)p[off];
        }
        (void)p[byteLen - 1];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool SafeReadEntityBusSlotsSeh(uintptr_t busAddr, uintptr_t (&outSlots)[10]) noexcept {
    if (!IsPlausibleInstanceAddr(busAddr)) {
        return false;
    }
    __try {
        const auto* words = reinterpret_cast<const uintptr_t*>(busAddr + 0x08);
        for (size_t i = 0; i < 10; ++i) {
            outSlots[i] = words[i];
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool TryReadAssetNameFirstCharSeh(uintptr_t busAddr, char& outFirst) noexcept {
    outFirst = '\0';
    __try {
        const uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(busAddr + 0x10);
        if (!IsPlausibleUserAddr(strPtr)) {
            return false;
        }
        const unsigned char c = static_cast<unsigned char>(*reinterpret_cast<const char*>(strPtr));
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
        outFirst = static_cast<char>(c);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        outFirst = '\0';
        return false;
    }
}

bool SafeReadAssetNameSeh(uintptr_t busAddr, char (&outRaw)[192]) noexcept {
    outRaw[0] = '\0';
    __try {
        const uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(busAddr + 0x10);
        if (!IsPlausibleUserAddr(strPtr)) {
            return false;
        }
        const auto* chars = reinterpret_cast<const char*>(strPtr);
        for (size_t i = 0; i + 1 < sizeof(outRaw); ++i) {
            const unsigned char c = static_cast<unsigned char>(chars[i]);
            if (c == '\0') {
                outRaw[i] = '\0';
                return i > 0;
            }
            if (c < 0x20 || c > 0x7E) {
                outRaw[0] = '\0';
                return false;
            }
            outRaw[i] = static_cast<char>(c);
        }
        outRaw[0] = '\0';
        return false;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        outRaw[0] = '\0';
        return false;
    }
}

bool SafeWriteInt32DirectSeh(fb::s32* target, fb::s32 newValue) noexcept {
    __try {
        *target = newValue;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

void WriteInt32Safe(fb::s32* target, fb::s32 newValue) {
    if (SafeWriteInt32DirectSeh(target, newValue)) {
        return;
    }
    mem::PatchBytes(reinterpret_cast<uintptr_t>(target), &newValue, sizeof(newValue));
}

// ============================================================================
// One-Time Reflection Catalog Builder (Uses ReadableRangeCache + SEH)
// ============================================================================

bool IsInTypeInfoRange(uintptr_t addr, size_t sz = sizeof(fb::ClassInfo)) noexcept {
    return mem::IsRangeWithin(addr, sz, kTypeInfoStart, kTypeInfoEnd) ||
           mem::IsRangeWithin(addr, sz, kDataStart, kDataEnd);
}

bool IsValidRdataIdentifier(const mem::ReadableRangeCache& cache, const char* str) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (!mem::IsRangeWithin(addr, 2, kRdataStart, kRdataEnd)) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (!cache.IsReadable(addr, maxLen) || str[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        if (c == '\0') {
            return i >= 2;
        }
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return false;
}

const char* SafeGetClassNameCached(const mem::ReadableRangeCache& cache, const fb::ClassInfo* ci) noexcept {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!IsInTypeInfoRange(ciAddr, sizeof(fb::ClassInfo)) ||
        !cache.IsReadable(ciAddr, sizeof(fb::ClassInfo))) {
        return nullptr;
    }
    const fb::ClassInfoData* infoData = ci->getClassInfoData();
    const auto infoAddr = reinterpret_cast<uintptr_t>(infoData);
    const bool validData =
        IsInTypeInfoRange(infoAddr, sizeof(fb::ClassInfoData)) ||
        mem::IsRangeWithin(infoAddr, sizeof(fb::ClassInfoData), kRdataStart, kRdataEnd);
    if (!validData || !cache.IsReadable(infoAddr, sizeof(fb::ClassInfoData))) {
        return nullptr;
    }
    const char* name = infoData->basicInfo.name;
    return IsValidRdataIdentifier(cache, name) ? name : nullptr;
}

const char* SafeGetClassNameRuntime(const fb::ClassInfo* ci) noexcept {
    if (!ci) {
        return nullptr;
    }
    const fb::ClassInfoData* infoData = ci->getClassInfoData();
    return infoData ? infoData->basicInfo.name : nullptr;
}

bool IsClassDerivedFrom(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* targetBaseName) noexcept {
    const fb::ClassInfo* cur = ci;
    for (int depth = 0; depth < 32 && cur != nullptr; ++depth) {
        const char* name = SafeGetClassNameCached(cache, cur);
        if (!name) {
            return false;
        }
        if (std::strcmp(name, targetBaseName) == 0) {
            return true;
        }
        const fb::ClassInfo* next = cur->getSuperClass();
        if (!next && cur->getClassInfoData()) {
            next = cur->getClassInfoData()->superClass;
        }
        if (next == cur) {
            break;
        }
        cur = next;
    }
    return false;
}

bool FindFieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* fieldName,
    size_t& outOffset) noexcept {
    const fb::ClassInfo* cur = ci;
    for (int depth = 0; depth < 32 && cur != nullptr; ++depth) {
        if (!SafeGetClassNameCached(cache, cur)) {
            break;
        }
        const fb::ClassInfoData* data = cur->getClassInfoData();
        const fb::u8 count = data->basicInfo.fieldCount;
        const fb::FieldInfoData* fields = data->fields;
        const auto fieldsAddr = reinterpret_cast<uintptr_t>(fields);
        if (count > 0 && fields != nullptr) {
            const size_t byteSpan = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
            const bool inKnownSection =
                mem::IsRangeWithin(fieldsAddr, byteSpan, kFieldInfStart, kFieldInfEnd) ||
                mem::IsRangeWithin(fieldsAddr, byteSpan, kTypeInfoStart, kTypeInfoEnd) ||
                mem::IsRangeWithin(fieldsAddr, byteSpan, kRdataStart, kRdataEnd);
            if (inKnownSection && cache.IsReadable(fieldsAddr, byteSpan)) {
                for (fb::u8 i = 0; i < count; ++i) {
                    const char* fname = fields[i].name;
                    if (IsValidRdataIdentifier(cache, fname) && std::strcmp(fname, fieldName) == 0) {
                        outOffset = static_cast<size_t>(fields[i].fieldOffset);
                        return true;
                    }
                }
            }
        }
        const fb::ClassInfo* next = cur->getSuperClass();
        if (next == cur) {
            break;
        }
        cur = next;
    }
    return false;
}

const fb::ClassInfo* ResolveGetTypeThunk(
    const mem::ReadableRangeCache& cache,
    uintptr_t fnAddr) noexcept {
    if (!mem::IsRangeWithin(fnAddr, 8, kCodeStart, kCodeEnd) || !cache.IsReadable(fnAddr, 8)) {
        return nullptr;
    }
    const auto* code = reinterpret_cast<const uint8_t*>(fnAddr);
    if (code[0] == 0xE9) {
        const int32_t jmpDisp = *reinterpret_cast<const int32_t*>(code + 1);
        fnAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 5) + jmpDisp);
        if (!mem::IsRangeWithin(fnAddr, 8, kCodeStart, kCodeEnd) || !cache.IsReadable(fnAddr, 8)) {
            return nullptr;
        }
        code = reinterpret_cast<const uint8_t*>(fnAddr);
    }

    if (code[0] == 0x48 && code[1] == 0x8D && code[2] == 0x05 && code[7] == 0xC3) {
        const int32_t disp = *reinterpret_cast<const int32_t*>(code + 3);
        const uintptr_t tiAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 7) + disp);
        const auto* ci = reinterpret_cast<const fb::ClassInfo*>(tiAddr);
        if (SafeGetClassNameCached(cache, ci) != nullptr) {
            return ci;
        }
    }
    return nullptr;
}

void BuildReflectionCatalogImpl(const mem::ReadableRangeCache& cache) {
    g_vtableToClassInfo->reserve(8192);
    const fb::ClassInfo* dataBusClass  = nullptr;
    const fb::ClassInfo* refObjClass   = nullptr;
    const fb::ClassInfo* prefabBpClass = nullptr;
    const fb::ClassInfo* objectBpClass = nullptr;

    for (uintptr_t addr = kTypeInfoStart;
         mem::IsRangeWithin(addr, sizeof(fb::TypeInfo), kTypeInfoStart, kTypeInfoEnd);
         addr += alignof(void*)) {
        if (!cache.IsReadable(addr, sizeof(fb::TypeInfo))) {
            continue;
        }
        const auto* ti = reinterpret_cast<const fb::TypeInfo*>(addr);
        const fb::TypeInfo::TypeInfoData* td = ti->getTypeInfoData();
        const auto tdAddr = reinterpret_cast<uintptr_t>(td);
        if (!td || !IsInTypeInfoRange(tdAddr, sizeof(fb::TypeInfo::TypeInfoData)) ||
            !cache.IsReadable(tdAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
            continue;
        }
        if (IsValidRdataIdentifier(cache, td->name) && std::strcmp(td->name, "PropertyConnection") == 0) {
            if (td->totalSize >= 0x18 && td->totalSize <= 0x40) {
                g_propConnStride = static_cast<size_t>(td->totalSize);
            }
            break;
        }
    }

    for (uintptr_t addr = kTypeInfoStart;
         mem::IsRangeWithin(addr, sizeof(fb::ClassInfo), kTypeInfoStart, kTypeInfoEnd);
         addr += alignof(void*)) {
        const auto* ci = reinterpret_cast<const fb::ClassInfo*>(addr);
        const char* cname = SafeGetClassNameCached(cache, ci);
        if (!cname) {
            continue;
        }

        if (!dataBusClass && std::strcmp(cname, "DataBusData") == 0) {
            dataBusClass = ci;
        } else if (!refObjClass && std::strcmp(cname, "ReferenceObjectData") == 0) {
            refObjClass = ci;
        } else if (!prefabBpClass && std::strcmp(cname, "PrefabBlueprint") == 0) {
            prefabBpClass = ci;
        } else if (!objectBpClass && std::strcmp(cname, "ObjectBlueprint") == 0) {
            objectBpClass = ci;
        }

        uintptr_t vt = 0;
        const auto defInstAddr = reinterpret_cast<uintptr_t>(ci->getDefaultInstance());
        if (SafeReadPtrSeh(defInstAddr, vt) &&
            mem::IsRangeWithin(vt, sizeof(uintptr_t), kRdataStart, kRdataEnd) &&
            cache.IsReadable(vt, sizeof(uintptr_t))) {
            g_vtableToClassInfo->emplace(vt, ci);
        }
    }

    for (uintptr_t vt = kRdataStart;
         mem::IsRangeWithin(vt, sizeof(uintptr_t), kRdataStart, kRdataEnd);
         vt += sizeof(uintptr_t)) {
        if (!cache.IsReadable(vt, sizeof(uintptr_t))) {
            continue;
        }
        const uintptr_t slot0 = *reinterpret_cast<const uintptr_t*>(vt);
        const fb::ClassInfo* ci = ResolveGetTypeThunk(cache, slot0);
        if (!ci) {
            continue;
        }
        g_vtableToClassInfo->emplace(vt, ci);

        const char* cname = SafeGetClassNameCached(cache, ci);
        if (cname) {
            if (!dataBusClass && std::strcmp(cname, "DataBusData") == 0) {
                dataBusClass = ci;
            } else if (!refObjClass && std::strcmp(cname, "ReferenceObjectData") == 0) {
                refObjClass = ci;
            } else if (!prefabBpClass && std::strcmp(cname, "PrefabBlueprint") == 0) {
                prefabBpClass = ci;
            } else if (!objectBpClass && std::strcmp(cname, "ObjectBlueprint") == 0) {
                objectBpClass = ci;
            }
        }
    }

    for (const auto& [vt, ci] : *g_vtableToClassInfo) {
        if (IsClassDerivedFrom(cache, ci, "DataBusData")) {
            g_dataBusVtables->emplace(vt, ci);
            if (IsClassDerivedFrom(cache, ci, "PrefabBlueprint")) {
                g_prefabBpVtables->emplace(vt, ci);
            } else if (IsClassDerivedFrom(cache, ci, "ObjectBlueprint")) {
                g_objectBpVtables->emplace(vt, ci);
            }
            if (IsClassDerivedFrom(cache, ci, "SubWorldData") ||
                IsClassDerivedFrom(cache, ci, "WorldPartData")) {
                g_levelBusVtables->insert(vt);
            }
        } else if (IsClassDerivedFrom(cache, ci, "ReferenceObjectData")) {
            g_refObjVtables->emplace(vt, ci);
        }
    }

    size_t resolvedOffset = 0;
    if (dataBusClass && FindFieldOffset(cache, dataBusClass, "PropertyConnections", resolvedOffset) &&
        resolvedOffset >= 0x10 && resolvedOffset <= 0x80) {
        g_propConnOffset = resolvedOffset;
    }
    if (refObjClass && FindFieldOffset(cache, refObjClass, "Blueprint", resolvedOffset) &&
        resolvedOffset >= 0x10 && resolvedOffset <= 0x100) {
        g_refObjBlueprintOffset = resolvedOffset;
    }
    if (prefabBpClass && FindFieldOffset(cache, prefabBpClass, "Objects", resolvedOffset) &&
        resolvedOffset >= 0x18 && resolvedOffset <= 0x100) {
        g_prefabObjectsOffset = resolvedOffset;
    }
    if (objectBpClass && FindFieldOffset(cache, objectBpClass, "Object", resolvedOffset) &&
        resolvedOffset >= 0x18 && resolvedOffset <= 0x100) {
        g_objectBpObjectOffset = resolvedOffset;
    }
}

bool BuildReflectionCatalogSeh(const mem::ReadableRangeCache* cache) {
    __try {
        BuildReflectionCatalogImpl(*cache);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

void ClearCatalogTables() {
    g_vtableToClassInfo->clear();
    g_dataBusVtables->clear();
    g_refObjVtables->clear();
    g_prefabBpVtables->clear();
    g_objectBpVtables->clear();
    g_levelBusVtables->clear();
}

void EnsureCatalogReady() {
    if (g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockExclusive(&g_catalogLock);
    if (g_catalogValid.load(std::memory_order_relaxed) || g_catalogAttempts >= 4) {
        ReleaseSRWLockExclusive(&g_catalogLock);
        return;
    }
    ++g_catalogAttempts;

    ClearCatalogTables();

    mem::ReadableRangeCache cache;
    cache.Build(kExeBase, kExeScanEnd);

    if (!BuildReflectionCatalogSeh(&cache)) {
        ClearCatalogTables();
        log::Warn("BlueprintPatcher: SEH caught exception during reflection catalog build (attempt %d/4).", g_catalogAttempts);
        ReleaseSRWLockExclusive(&g_catalogLock);
        return;
    }

    if (g_vtableToClassInfo->empty() || g_dataBusVtables->empty()) {
        log::Warn("BlueprintPatcher: reflection catalog not ready yet (%zu vtables, %zu DataBusData; attempt %d/4).",
                  g_vtableToClassInfo->size(), g_dataBusVtables->size(), g_catalogAttempts);
        ClearCatalogTables();
        ReleaseSRWLockExclusive(&g_catalogLock);
        return;
    }

    log::Info(
        "BlueprintPatcher catalog: %zu ITypedObject vtables (%zu DataBusData, %zu PrefabBp, %zu RefObj), "
        "PropertyConnections=+0x%zX (stride=0x%zX), RefObj::Blueprint=+0x%zX, PrefabBp::Objects=+0x%zX",
        g_vtableToClassInfo->size(),
        g_dataBusVtables->size(),
        g_prefabBpVtables->size(),
        g_refObjVtables->size(),
        g_propConnOffset,
        g_propConnStride,
        g_refObjBlueprintOffset,
        g_prefabObjectsOffset);

    AcquireSRWLockExclusive(&g_stateLock);
    g_visitedBuses->reserve(kVisitedBusesInitialReserve);
    ReleaseSRWLockExclusive(&g_stateLock);

    g_catalogValid.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_catalogLock);
}

// ============================================================================
// Zero-Syscall Runtime Blueprint Inspection & Rewiring
// ============================================================================

const char* TryGetObjectTypeName(const void* obj) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(obj);
    if (!IsPlausibleInstanceAddr(addr)) {
        return nullptr;
    }
    uintptr_t vft = 0;
    if (!SafeReadPtrSeh(addr, vft) || !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return nullptr;
    }
    const auto it = g_vtableToClassInfo->find(vft);
    return (it != g_vtableToClassInfo->end()) ? SafeGetClassNameRuntime(it->second) : nullptr;
}

void NormalizeAssetPath(const char* rawName, char (&outBuf)[192]) noexcept {
    if (!rawName || rawName[0] == '\0' || rawName[0] == '<') {
        outBuf[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < sizeof(outBuf) && rawName[i] != '\0'; ++i) {
        unsigned char c = static_cast<unsigned char>(rawName[i]);
        if (c == '\\') {
            c = '/';
        } else if (c >= 'A' && c <= 'Z') {
            c = static_cast<unsigned char>(c - 'A' + 'a');
        }
        outBuf[i] = static_cast<char>(c);
    }
    outBuf[i] = '\0';
}

bool StartsWithPrefix(const char* str, const char* prefix) noexcept {
    for (size_t i = 0; prefix[i] != '\0'; ++i) {
        if (str[i] != prefix[i]) {
            return false;
        }
    }
    return true;
}

struct SmallChildBlueprintList {
    static constexpr size_t kInlineCap = 32u;
    uintptr_t inlineBuf[kInlineCap]{};
    size_t    inlineCount = 0u;
    std::vector<uintptr_t> overflow;

    void push_back(uintptr_t addr) {
        if (inlineCount < kInlineCap) {
            inlineBuf[inlineCount++] = addr;
        } else {
            overflow.push_back(addr);
        }
    }
};

void CollectChildRefObjectBlueprint(uintptr_t objAddr, SmallChildBlueprintList& outChildren) {
    if (!IsPlausibleInstanceAddr(objAddr)) {
        return;
    }
    uintptr_t objVft = 0;
    if (!SafeReadPtrSeh(objAddr, objVft) ||
        !mem::IsRangeWithin(objVft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !g_refObjVtables->contains(objVft)) {
        return;
    }
    uintptr_t childBp = 0;
    if (SafeReadPtrSeh(objAddr + g_refObjBlueprintOffset, childBp) && IsPlausibleInstanceAddr(childBp)) {
        outChildren.push_back(childBp);
    }
}

void RecordInterpolatedMultiplierData(const void* srcObj) noexcept {
    const auto srcAddr = reinterpret_cast<uintptr_t>(srcObj);
    uintptr_t srcVft = 0;
    if (!IsPlausibleInstanceAddr(srcAddr) || !SafeReadPtrSeh(srcAddr, srcVft)) {
        return;
    }
    AcquireSRWLockExclusive(&g_stateLock);
    (*g_interpolatedMultipliers)[srcAddr] = srcVft;
    g_interpolatedMultiplierCount.store(g_interpolatedMultipliers->size(), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_stateLock);
}

void EvictStaleMultiplierDataIfPresent(const void* srcObj) noexcept {
    const auto srcAddr = reinterpret_cast<uintptr_t>(srcObj);
    bool present = false;
    AcquireSRWLockShared(&g_stateLock);
    present = g_interpolatedMultipliers->contains(srcAddr);
    ReleaseSRWLockShared(&g_stateLock);
    if (!present) {
        return;
    }
    AcquireSRWLockExclusive(&g_stateLock);
    g_interpolatedMultipliers->erase(srcAddr);
    g_interpolatedMultiplierCount.store(g_interpolatedMultipliers->size(), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_stateLock);
}

void InvokeSingleCallbackSeh(PreInstantiateBlueprintCallback cb, void* busPtr, const char* rawName) noexcept {
    __try {
        cb(busPtr, rawName);
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
    }
}

void InvokePreInstantiateCallbacks(uintptr_t busAddr, const char* rawName) noexcept {
    const size_t count = g_preInstantiateCallbackCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < count && i < kMaxPreInstantiateCallbacks; ++i) {
        if (const auto cb = g_preInstantiateCallbacks[i].load(std::memory_order_acquire); cb != nullptr) {
            InvokeSingleCallbackSeh(cb, reinterpret_cast<void*>(busAddr), rawName);
        }
    }
}

bool SafeReadPropConnSeh(uintptr_t addr, fb::PropertyConnection& out) noexcept {
    if (!IsPlausibleUserAddr(addr)) {
        return false;
    }
    __try {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(fb::PropertyConnection));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

struct InFlightBusGuard {
    uintptr_t busAddr = 0;
    bool active = false;
    explicit InFlightBusGuard(uintptr_t addr) noexcept : busAddr(addr), active(true) {}
    ~InFlightBusGuard() noexcept {
        if (active) {
            AcquireSRWLockExclusive(&g_stateLock);
            g_inFlightBuses->erase(busAddr);
            WakeAllConditionVariable(&g_inFlightCv);
            ReleaseSRWLockExclusive(&g_stateLock);
        }
    }
    InFlightBusGuard(const InFlightBusGuard&) = delete;
    InFlightBusGuard& operator=(const InFlightBusGuard&) = delete;
};

void PatchDataBusIfNeeded(uintptr_t busAddr, int depth = 0);

void PatchDataBusIfNeededKnownVft(uintptr_t busAddr, uintptr_t vft, int depth) {
    // Fast-reject non-target blueprint domains before reading PropertyConnections,
    // locking g_stateLock, updating visited/in-flight maps, or traversing children.
    // Child target blueprints are still inspected directly on their own hooks.
    const bool needRuleCEvictionCheck =
        (g_interpolatedMultiplierCount.load(std::memory_order_acquire) > 0);
    if (!needRuleCEvictionCheck) {
        char firstChar = '\0';
        if (!TryReadAssetNameFirstCharSeh(busAddr, firstChar)) {
            return;
        }
        if (firstChar >= 'A' && firstChar <= 'Z') {
            firstChar = static_cast<char>(firstChar - 'A' + 'a');
        }
        if (firstChar != 'l' && firstChar != 'u' && firstChar != 'a' &&
            firstChar != 'g' && firstChar != 'w' && firstChar != 'v') {
            return;
        }
    }

    char rawAssetName[192]{};
    const bool hasName = SafeReadAssetNameSeh(busAddr, rawAssetName);
    const char* assetName = hasName ? rawAssetName : "<unnamed>";
    char normPath[192]{};
    NormalizeAssetPath(assetName, normPath);

    const bool isFrontEndLevel = hasName && StartsWithPrefix(normPath, "levels/frontend/");
    const bool isUiAsset       = hasName && StartsWithPrefix(normPath, "ui/");
    const bool isAudioAsset    = hasName && StartsWithPrefix(normPath, "audio/");
    const bool isCollectible   = hasName && StartsWithPrefix(normPath, "gameplay/collectibles/");
    const bool isWeaponAsset   = hasName && StartsWithPrefix(normPath, "weapons/");
    const bool isTrafficLogic  = hasName && (std::strcmp(normPath, "vehicles/traffic/standardtrafficvehiclelogic") == 0);
    const bool isTargetDomain =
        isFrontEndLevel || isUiAsset || isAudioAsset || isCollectible || isWeaponAsset || isTrafficLogic;
    if (!isTargetDomain && !needRuleCEvictionCheck) {
        return;
    }

    const bool isGameplayLevel =
        (!hasName ||
         (normPath[0] == '\0') ||
         g_levelBusVtables->contains(vft) ||
         StartsWithPrefix(normPath, "levels/")) &&
        !isFrontEndLevel;
    if (isGameplayLevel) {
        return;
    }

    auto readBusHeader = [&](uintptr_t& outNamePtr, uintptr_t& outConnsAddr, fb::s32& outConnCount) noexcept {
        outNamePtr = 0;
        outConnsAddr = 0;
        outConnCount = 0;
        (void)SafeReadPtrSeh(busAddr + 0x10, outNamePtr);
        if (SafeReadPtrSeh(busAddr + g_propConnOffset, outConnsAddr) && IsPlausibleUserAddr(outConnsAddr)) {
            if (!SafeReadI32Seh(outConnsAddr - sizeof(fb::s32), outConnCount) || outConnCount < 0 || outConnCount > 4096) {
                outConnCount = 0;
            }
        } else {
            outConnsAddr = 0;
        }
    };

    auto isCachedMatch = [&](const BusSignature& sig, uintptr_t inVft, uintptr_t inNamePtr, uintptr_t inConnsAddr, fb::s32 inConnCount) noexcept -> bool {
        if (!sig.matchesHeader(inVft, inNamePtr, inConnsAddr, inConnCount)) {
            return false;
        }
        if (sig.probeConnIdx < 0 || sig.probeConnIdx >= inConnCount) {
            return true;
        }
        fb::s32 liveFieldId = 0;
        const uintptr_t probeFieldAddr =
            inConnsAddr + static_cast<size_t>(sig.probeConnIdx) * g_propConnStride +
            offsetof(fb::PropertyConnection, sourceFieldId);
        return SafeReadI32Seh(probeFieldAddr, liveFieldId) && liveFieldId == sig.expectedFieldId;
    };

    uintptr_t namePtr = 0;
    uintptr_t connsAddr = 0;
    fb::s32 connCount = 0;
    readBusHeader(namePtr, connsAddr, connCount);

    // O(1) zero-syscall fast path under shared lock before contending for per-bus patching.
    {
        BusSignature cachedSig{};
        bool hasCached = false;
        AcquireSRWLockShared(&g_stateLock);
        if (const auto it = g_visitedBuses->find(busAddr); it != g_visitedBuses->end()) {
            cachedSig = it->second;
            hasCached = true;
        }
        ReleaseSRWLockShared(&g_stateLock);

        if (hasCached && isCachedMatch(cachedSig, vft, namePtr, connsAddr, connCount)) {
            return;
        }
    }

    const DWORD selfTid = GetCurrentThreadId();
    for (;;) {
        bool alreadyDone = false;
        bool otherInFlight = false;
        AcquireSRWLockExclusive(&g_stateLock);
        if (const auto inFlightIt = g_inFlightBuses->find(busAddr); inFlightIt != g_inFlightBuses->end()) {
            if (inFlightIt->second == selfTid) {
                ReleaseSRWLockExclusive(&g_stateLock);
                return;
            }
            otherInFlight = true;
            SleepConditionVariableSRW(&g_inFlightCv, &g_stateLock, 2U, 0);
        } else {
            if (const auto visIt = g_visitedBuses->find(busAddr); visIt != g_visitedBuses->end() &&
                isCachedMatch(visIt->second, vft, namePtr, connsAddr, connCount)) {
                alreadyDone = true;
            } else {
                (*g_inFlightBuses)[busAddr] = selfTid;
            }
        }
        ReleaseSRWLockExclusive(&g_stateLock);

        if (alreadyDone) {
            return;
        }
        if (otherInFlight) {
            if (!SafeReadPtrSeh(busAddr, vft) ||
                !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
                !g_dataBusVtables->contains(vft)) {
                return;
            }
            readBusHeader(namePtr, connsAddr, connCount);
            continue;
        }
        break;
    }
    InFlightBusGuard inFlightGuard(busAddr);

    const bool allowPreInstantiateCallbacks =
        isFrontEndLevel ||
        StartsWithPrefix(normPath, "ui/") ||
        StartsWithPrefix(normPath, "audio/");
    if (allowPreInstantiateCallbacks &&
        g_preInstantiateCallbackCount.load(std::memory_order_acquire) > 0) {
        InvokePreInstantiateCallbacks(busAddr, hasName ? rawAssetName : nullptr);
        // Refresh PropertyConnections header in case a pre-instantiation callback replaced it.
        if (SafeReadPtrSeh(busAddr + g_propConnOffset, connsAddr) && IsPlausibleUserAddr(connsAddr)) {
            if (!SafeReadI32Seh(connsAddr - sizeof(fb::s32), connCount) || connCount < 0 || connCount > 4096) {
                connCount = 0;
            }
        } else {
            connsAddr = 0;
            connCount = 0;
        }
    }

    // Strictly protect level / SubWorldData / WorldPartData schematics (e.g. 'Levels/HP2/Freedrive')
    // where RaceVehicleComponentProxyData connections run on server/spawn logic before interpolation.
    // Scope client rewiring 1:1 to Frosty's RivalsUnlocked.fbproject asset domains:
    //   - Rule A Transform: UI/*, Audio/*, Gameplay/Collectibles/*, and
    //                       vehicles/traffic/standardtrafficvehiclelogic (all 5 RaceVehicleComponentProxyData
    //                       0x054E3844 connections in StandardTrafficVehicleLogic target SoundEntityData/
    //                       RaceSoundEntityData::Transform 0x87525469, including INST[6] TrafficPassbyPatch)
    //                       (CopHUD, RacerHUD, CollectiblesOffCarLogic, SharedRaceVehicleAudio, SirenAudio, InWorldJumpUI)
    //   - Rule A RPM:       UI/Hud/* ONLY (CopHUD, RacerHUD; SharedRaceVehicleAudio keeps raw RPM.)
    //   - Rule B Weapon:    Weapons/* and UI/* (EMPWeapon, EMPRacerWeapon WeaponTransform,
    //                       plus weapon SoundEntityData Transform for Turbo/ESF/Shockwave/SpikeStrip)
    //   - Rule C Reticule:  DISABLED. ClientTargetingEntity / EmpTargetReticleUpdater in
    //                       UIAndWorldInterpolation now pushes the target vehicle's live interpolated
    //                       body transform directly onto TargetEntityData.0x7BDE9651 during PostFrame
    //                       (priority 0), so TargetReticule.inst[3] propagates smoothly via native Out
    //                       with zero lag (matching SelfTargetDisplay) instead of double-interpolating
    //                       phase-jittered PostSim samples 1.2-2.0 ticks behind the target car.
    const bool isLevelAsset =
        !hasName ||
        (normPath[0] == '\0') ||
        g_levelBusVtables->contains(vft) ||
        StartsWithPrefix(normPath, "levels/");

    const bool allowRuleATransform =
        g_enableRuleA && !isLevelAsset &&
        (StartsWithPrefix(normPath, "ui/") ||
         StartsWithPrefix(normPath, "audio/") ||
         StartsWithPrefix(normPath, "gameplay/collectibles/") ||
         (std::strcmp(normPath, "vehicles/traffic/standardtrafficvehiclelogic") == 0));
    const bool allowRuleARpm =
        g_enableRuleA && !isLevelAsset &&
        StartsWithPrefix(normPath, "ui/hud/");
    const bool allowRuleB =
        g_enableRuleBC && !isLevelAsset &&
        (StartsWithPrefix(normPath, "weapons/") || StartsWithPrefix(normPath, "ui/"));
    constexpr bool allowRuleC = false;

    const bool needRuleCEviction =
        !allowRuleC && (g_interpolatedMultiplierCount.load(std::memory_order_acquire) > 0);

    size_t patchedCount = 0;
    fb::s32 probeConnIdx = -1;
    fb::s32 expectedFieldId = 0;

    if ((allowRuleATransform || allowRuleARpm || allowRuleB || allowRuleC || needRuleCEviction) &&
        connsAddr != 0 && connCount > 0) {
        const size_t arrayBytes = static_cast<size_t>(connCount) * g_propConnStride;
        if (SafeTouchSpanSeh(connsAddr, arrayBytes)) {
            for (fb::s32 i = 0; i < connCount; ++i) {
                const uintptr_t connAddr = connsAddr + static_cast<size_t>(i) * g_propConnStride;
                fb::PropertyConnection conn{};
                if (!SafeReadPropConnSeh(connAddr, conn)) {
                    break;
                }
                auto* fieldPtr = reinterpret_cast<fb::s32*>(
                    connAddr + offsetof(fb::PropertyConnection, sourceFieldId));
                const char* srcType = TryGetObjectTypeName(conn.source);
                if (!srcType) {
                    continue;
                }

                // Rule A: RaceVehicleComponentProxyData -> InterpolatedTransform & HUD-only InterpolatedRpm
                if ((allowRuleATransform || allowRuleARpm) &&
                    std::strcmp(srcType, "RaceVehicleComponentProxyData") == 0) {
                    if (allowRuleATransform &&
                        (conn.sourceFieldId == kField_RaceVehicleTransform ||
                         conn.sourceFieldId == kField_InterpolatedTransform)) {
                        if (conn.sourceFieldId == kField_RaceVehicleTransform) {
                            WriteInt32Safe(fieldPtr, kField_InterpolatedTransform);
                            ++patchedCount;
                        }
                        if (probeConnIdx < 0) {
                            probeConnIdx = i;
                            expectedFieldId = kField_InterpolatedTransform;
                        }
                    } else if (allowRuleARpm &&
                               (conn.sourceFieldId == kField_RPM ||
                                conn.sourceFieldId == kField_InterpolatedRpm)) {
                        if (conn.sourceFieldId == kField_RPM) {
                            WriteInt32Safe(fieldPtr, kField_InterpolatedRpm);
                            ++patchedCount;
                        }
                        if (probeConnIdx < 0) {
                            probeConnIdx = i;
                            expectedFieldId = kField_InterpolatedRpm;
                        }
                    }
                }
                // Rule B: VehicleWeaponEntityData -> InterpolatedTransform for WeaponTransform
                // and weapon SoundEntityData.Transform (keeping TargetingEntityData on raw 30 Hz).
                else if (allowRuleB &&
                         std::strcmp(srcType, "VehicleWeaponEntityData") == 0) {
                    bool allowWeaponTarget = (conn.targetFieldId == kField_WeaponTransform);
                    if (!allowWeaponTarget && conn.targetFieldId == kField_Transform) {
                        const char* dstType = TryGetObjectTypeName(conn.target);
                        allowWeaponTarget = (dstType != nullptr) &&
                            (std::strcmp(dstType, "SoundEntityData") == 0 ||
                             std::strcmp(dstType, "RaceSoundEntityData") == 0);
                    }
                    if (allowWeaponTarget &&
                        (conn.sourceFieldId == kField_Transform ||
                         conn.sourceFieldId == kField_InterpolatedTransform)) {
                        if (conn.sourceFieldId == kField_Transform) {
                            WriteInt32Safe(fieldPtr, kField_InterpolatedTransform);
                            ++patchedCount;
                        }
                        if (probeConnIdx < 0) {
                            probeConnIdx = i;
                            expectedFieldId = kField_InterpolatedTransform;
                        }
                    }
                }
                // Rule C: TransformMultiplierEntityData -> InterpolatedOut ONLY in TargetReticule
                else if (std::strcmp(srcType, "TransformMultiplierEntityData") == 0) {
                    if constexpr (allowRuleC) {
                        if (conn.targetFieldId == kField_TargetTransform ||
                            conn.targetFieldId == kField_BlueprintTransform) {
                            if (conn.sourceFieldId == kField_Out) {
                                WriteInt32Safe(fieldPtr, kField_InterpolatedOut);
                                RecordInterpolatedMultiplierData(conn.source);
                                ++patchedCount;
                                if (probeConnIdx < 0) {
                                    probeConnIdx = i;
                                    expectedFieldId = kField_InterpolatedOut;
                                }
                            } else if (conn.sourceFieldId == kField_InterpolatedOut) {
                                RecordInterpolatedMultiplierData(conn.source);
                                if (probeConnIdx < 0) {
                                    probeConnIdx = i;
                                    expectedFieldId = kField_InterpolatedOut;
                                }
                            }
                        }
                    } else {
                        EvictStaleMultiplierDataIfPresent(conn.source);
                    }
                }
            }

            if (probeConnIdx < 0) {
                fb::s32 firstFieldId = 0;
                if (SafeReadI32Seh(connsAddr + offsetof(fb::PropertyConnection, sourceFieldId), firstFieldId)) {
                    probeConnIdx = 0;
                    expectedFieldId = firstFieldId;
                }
            }
        }
    } else if (connsAddr != 0 && connCount > 0) {
        fb::s32 firstFieldId = 0;
        if (SafeReadI32Seh(connsAddr + offsetof(fb::PropertyConnection, sourceFieldId), firstFieldId)) {
            probeConnIdx = 0;
            expectedFieldId = firstFieldId;
        }
    }

    // Patch UI/EaseOutAnimation StopWatchEntityData from UpdatePass_PreSim (30 Hz) to
    // UpdatePass_PostFrame (native render FPS) so Hideout / Command Post button lists and carousels
    // scroll smoothly at high FPS with exact 1:1 vanilla duration (StopWatchEntity integrates dt).
    if (std::strcmp(normPath, "ui/easeoutanimation") == 0 && g_prefabBpVtables->contains(vft)) {
        uintptr_t arrAddr = 0;
        fb::s32 objCount = 0;
        if (SafeReadPtrSeh(busAddr + g_prefabObjectsOffset, arrAddr) &&
            IsPlausibleUserAddr(arrAddr) &&
            SafeReadI32Seh(arrAddr - sizeof(fb::s32), objCount) &&
            objCount > 0 && objCount <= 256 &&
            SafeTouchSpanSeh(arrAddr, static_cast<size_t>(objCount) * sizeof(uintptr_t))) {
            constexpr size_t kOffStopWatchRealm      = 0x18ULL;
            constexpr size_t kOffStopWatchUpdatePass = 0x1CULL;
            size_t stopWatchPatched = 0;
            for (fb::s32 i = 0; i < objCount; ++i) {
                uintptr_t objPtr = 0;
                if (!SafeReadPtrSeh(arrAddr + static_cast<size_t>(i) * sizeof(uintptr_t), objPtr) ||
                    !IsPlausibleInstanceAddr(objPtr)) {
                    continue;
                }
                const char* objType = TryGetObjectTypeName(reinterpret_cast<const void*>(objPtr));
                if (!objType || std::strcmp(objType, "StopWatchEntityData") != 0) {
                    continue;
                }
                fb::s32 realm = -1;
                fb::s32 pass  = -1;
                if (SafeReadI32Seh(objPtr + kOffStopWatchRealm, realm) &&
                    SafeReadI32Seh(objPtr + kOffStopWatchUpdatePass, pass) &&
                    realm == static_cast<fb::s32>(fb::Realm_Client) &&
                    pass == static_cast<fb::s32>(fb::UpdatePass_PreSim)) {
                    WriteInt32Safe(
                        reinterpret_cast<fb::s32*>(objPtr + kOffStopWatchUpdatePass),
                        static_cast<fb::s32>(fb::UpdatePass_PostFrame));
                    ++stopWatchPatched;
                }
            }
            if (stopWatchPatched > 0) {
                bool logFirst = false;
                AcquireSRWLockExclusive(&g_stateLock);
                logFirst = g_loggedRewiredAssets->emplace("ui/easeoutanimation:stopwatch_postframe").second;
                ReleaseSRWLockExclusive(&g_stateLock);
                if (logFirst) {
                    log::Info("BlueprintPatcher: moved %zu StopWatchEntityData in '%s' to UpdatePass_PostFrame.",
                              stopWatchPatched, assetName);
                }
            }
        }
    }

    // Record signature AFTER PropertyConnections rewiring finishes so concurrent callers never
    // observe a cached signature before m_propertyConnections is updated in memory.
    const BusSignature finalSig{vft, namePtr, connsAddr, connCount, probeConnIdx, expectedFieldId};
    bool shouldTraverseChildren = true;
    AcquireSRWLockExclusive(&g_stateLock);
    g_inFlightBuses->erase(busAddr);
    inFlightGuard.active = false;
    WakeAllConditionVariable(&g_inFlightCv);
    if (g_visitedBuses->size() >= kMaxVisitedBuses && g_visitedBuses->find(busAddr) == g_visitedBuses->end()) {
        g_visitedBuses->clear();
    }
    auto [insIt, inserted] = g_visitedBuses->emplace(busAddr, finalSig);
    if (!inserted) {
        if (insIt->second == finalSig) {
            shouldTraverseChildren = false;
        } else {
            insIt->second = finalSig;
        }
    }
    const bool firstTimeLogged = (patchedCount > 0) && g_loggedRewiredAssets->emplace(assetName).second;
    ReleaseSRWLockExclusive(&g_stateLock);

    if (patchedCount > 0 && firstTimeLogged) {
        log::Info("BlueprintPatcher: rewired %zu PropertyConnection(s) in '%s'", patchedCount, assetName);
    }

    if (!shouldTraverseChildren) {
        return;
    }

    // Walk nested ReferenceObjectData::Blueprint children (pure user-mode, zero VirtualQuery syscalls,
    // zero lock held across traversal, zero heap allocations for <= 32 children).
    SmallChildBlueprintList childBlueprints;
    if (g_prefabBpVtables->contains(vft)) {
        uintptr_t arrAddr = 0;
        fb::s32 objCount = 0;
        if (SafeReadPtrSeh(busAddr + g_prefabObjectsOffset, arrAddr) &&
            IsPlausibleUserAddr(arrAddr) &&
            SafeReadI32Seh(arrAddr - sizeof(fb::s32), objCount) &&
            objCount > 0 && objCount <= 8192 &&
            SafeTouchSpanSeh(arrAddr, static_cast<size_t>(objCount) * sizeof(uintptr_t))) {
            for (fb::s32 i = 0; i < objCount; ++i) {
                uintptr_t objPtr = 0;
                if (!SafeReadPtrSeh(arrAddr + static_cast<size_t>(i) * sizeof(uintptr_t), objPtr)) {
                    break;
                }
                CollectChildRefObjectBlueprint(objPtr, childBlueprints);
            }
        }
    } else if (g_objectBpVtables->contains(vft)) {
        uintptr_t rootObj = 0;
        if (SafeReadPtrSeh(busAddr + g_objectBpObjectOffset, rootObj)) {
            CollectChildRefObjectBlueprint(rootObj, childBlueprints);
        }
    }

    for (size_t i = 0; i < childBlueprints.inlineCount; ++i) {
        PatchDataBusIfNeeded(childBlueprints.inlineBuf[i], depth + 1);
    }
    for (uintptr_t childBp : childBlueprints.overflow) {
        PatchDataBusIfNeeded(childBp, depth + 1);
    }
}

void PatchDataBusIfNeeded(uintptr_t busAddr, int depth) {
    if (depth > 6 || !IsPlausibleInstanceAddr(busAddr)) {
        return;
    }

    uintptr_t vft = 0;
    if (!SafeReadPtrSeh(busAddr, vft) ||
        !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !g_dataBusVtables->contains(vft)) {
        return;
    }

    PatchDataBusIfNeededKnownVft(busAddr, vft, depth);
}

void InspectCandidatePtr(uintptr_t candidate) {
    if (!IsPlausibleInstanceAddr(candidate)) {
        return;
    }

    uintptr_t vft = 0;
    if (!SafeReadPtrSeh(candidate, vft) ||
        !mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return;
    }

    if (g_dataBusVtables->contains(vft)) {
        PatchDataBusIfNeededKnownVft(candidate, vft, 0);
        return;
    }

    if (g_refObjVtables->contains(vft)) {
        uintptr_t childBp = 0;
        if (SafeReadPtrSeh(candidate + g_refObjBlueprintOffset, childBp)) {
            PatchDataBusIfNeeded(childBp, 0);
        }
    }
}

void InspectDataBusAndOptionalRefObj(uintptr_t busCandidate, uintptr_t refObjCandidate) {
    if (busCandidate != 0) {
        InspectCandidatePtr(busCandidate);
    }
    if (refObjCandidate == 0 || refObjCandidate == busCandidate || !IsPlausibleInstanceAddr(refObjCandidate)) {
        return;
    }

    uintptr_t refVft = 0;
    if (!SafeReadPtrSeh(refObjCandidate, refVft) ||
        !mem::IsRangeWithin(refVft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !g_refObjVtables->contains(refVft)) {
        return;
    }

    uintptr_t childBp = 0;
    if (SafeReadPtrSeh(refObjCandidate + g_refObjBlueprintOffset, childBp) &&
        childBp != 0 && childBp != busCandidate) {
        InspectCandidatePtr(childBp);
    }
}

void ScanEntityBusObjectForDataBus(uintptr_t entityBusAddr) {
    uintptr_t slots[10]{};
    if (!SafeReadEntityBusSlotsSeh(entityBusAddr, slots)) {
        return;
    }

    // Fast lock-free per-thread MRU check: hits in ~2 ns during batch entity creation on the
    // same EntityBus while still re-scanning automatically if the heap block is recycled later.
    if (ThreadEntityBusCacheBank* bank = AcquireThreadEntityBusCacheBank();
        bank != nullptr && TryAcquireSRWLockExclusive(&bank->lock)) {
        const uint64_t curEpoch = g_entityBusCacheEpoch.load(std::memory_order_acquire);
        EntityBusCacheEntry* ce = &bank->entries[(entityBusAddr >> 6) & 7U];
        const bool hit =
            (ce->epoch == curEpoch &&
             ce->busAddr == entityBusAddr &&
             ce->sig1 == slots[1] &&
             ce->sig2 == slots[2] &&
             ce->sig3 == slots[3]);
        if (!hit) {
            ce->busAddr = entityBusAddr;
            ce->sig1    = slots[1];
            ce->sig2    = slots[2];
            ce->sig3    = slots[3];
            ce->epoch   = curEpoch;
        }
        ReleaseSRWLockExclusive(&bank->lock);
        if (hit) {
            return;
        }
    }

    for (uintptr_t fieldPtr : slots) {
        if (IsPlausibleInstanceAddr(fieldPtr)) {
            InspectCandidatePtr(fieldPtr);
        }
    }
}

void TryInspectEntityFactoryParams(uintptr_t paramsAddr) {
    // EntityFactoryParams may be constructed on the caller's stack or inside an 8-byte-aligned
    // streaming context. Read base.entityBus (+0x10) and data (+0xB0) in pure user mode.
    if (!IsPlausibleUserAddr(paramsAddr) || (paramsAddr & 0x7ULL) != 0) {
        return;
    }

    uintptr_t paramsVft = 0;
    uintptr_t busAddr   = 0;
    uintptr_t dataAddr  = 0;
    if (!SafeReadPtrSeh(paramsAddr, paramsVft) ||
        !mem::IsRangeWithin(paramsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !SafeReadPtrSeh(paramsAddr + offsetof(fb::EntityFactoryParams, base), busAddr) ||
        !SafeReadPtrSeh(paramsAddr + offsetof(fb::EntityFactoryParams, data), dataAddr)) {
        return;
    }

    if (IsPlausibleInstanceAddr(dataAddr)) {
        InspectCandidatePtr(dataAddr);
    }
    if (IsPlausibleInstanceAddr(busAddr)) {
        ScanEntityBusObjectForDataBus(busAddr);
    }
}

void OnEntityBusCreate(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    // EntityBus::create @ 0x140238630 (covers both FullEntityBus and SubEntityBus before allocation):
    // rcx = EntityOwner*, rdx = parentBus, r8 = creator (ReferenceObjectData*), r9 = DataBusData*.
    InspectDataBusAndOptionalRefObj(ctx.r9, ctx.r8);
}

void OnFullEntityBusCreateHelper(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    // Secondary FullEntityBus helper @ 0x140239220:
    // rcx = parentBus, rdx = DataBusData*.
    InspectCandidatePtr(ctx.rdx);
    ScanEntityBusObjectForDataBus(ctx.rcx);
}

void OnFullEntityBusCtor(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    // FullEntityBus::FullEntityBus @ 0x1402335A0 (instruction 0 before prolog pushes):
    // rcx = this (uninitialized), rdx = arena, r8 = EntityOwner*, r9 = parentBus,
    // [entryRsp + 0x28] = creator (ReferenceObjectData* or 0), [entryRsp + 0x30] = DataBusData*.
    // NOTE: SafetyHookMid's x64 stub (external/safetyhook/safetyhook.cpp:745-746, 840-841) executes
    // `push qword ptr [rip+0x15f]` (pushing trampoline RIP) BEFORE `push rsp` (0x54), and restores
    // via `pop rsp; ret`, so `entryRsp == ctx.rsp + 0x08` ([ctx.rsp + 0x30] & [ctx.rsp + 0x38]).
    if (ctx.rsp != 0 && ctx.rsp <= 0x00007FFFFFFEFFFFULL - 0x40ULL) {
        const uintptr_t entryRsp = ctx.rsp + sizeof(uintptr_t);
        uintptr_t stackCreator = 0;
        uintptr_t stackDataBus = 0;
        (void)SafeReadPtrSeh(entryRsp + 0x28, stackCreator);
        (void)SafeReadPtrSeh(entryRsp + 0x30, stackDataBus);
        InspectDataBusAndOptionalRefObj(stackDataBus, stackCreator);
    }
}

void OnReferenceObjectCreate(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    // ReferenceObjectData::create (0x1402B9900), LogicReferenceObjectData::create (0x1402B99E0 / streamed 0x14040ACA0),
    // and WorldPartReferenceObjectData::create (0x1402B9AF0 / streamed 0x14040AE30):
    // rcx = EntityCreator*, rdx = EntityFactoryParams&.
    TryInspectEntityFactoryParams(ctx.rdx);
}

bool TryInstallMidHook(
    uintptr_t targetAddr,
    safetyhook::MidHookFn callback,
    ru::NoDestruct<SafetyHookMid>& outHook,
    const char* label,
    const uint8_t* expectedProlog,
    size_t expectedPrologLen) {
    if (expectedProlog == nullptr || expectedPrologLen == 0) {
        log::Warn("BlueprintPatcher: %s (0x%llX) missing expected prologue bytes; skipping hook.",
                  label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    if (!ru::hooks::VerifyFunctionPdata(targetAddr, targetAddr, label, false)) {
        return false;
    }
    ru::hooks::HookTransaction tx;
    if (!tx.AddMidVerified(outHook, targetAddr, expectedProlog, expectedPrologLen, callback, label)) {
        return false;
    }
    tx.Commit();
    return true;
}

void EnsurePreEntityBusHooksInstalled() {
    if (g_hooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockExclusive(&g_installHooksLock);
    if (g_hooksInstalled.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_installHooksLock);
        return;
    }

    EnsureCatalogReady();

    // Primary pre-EntityBus / ReferenceObject hooks (rewire DataBusData::m_propertyConnections BEFORE FullEntityBus/SubEntityBus sorts/copies it):
    bool anyHookInstalled = false;
    anyHookInstalled |= TryInstallMidHook(
        kAddrEntityBusCreate,
        &OnEntityBusCreate,
        g_entityBusCreateHook,
        "EntityBus::create",
        kExpectedEntityBusCreateProlog,
        sizeof(kExpectedEntityBusCreateProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrFullEntityBusCreateHelper,
        &OnFullEntityBusCreateHelper,
        g_fullEntityBusHelperHook,
        "EntityBus::createFullEntityBusHelper",
        kExpectedFullEntityBusHelperProlog,
        sizeof(kExpectedFullEntityBusHelperProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrFullEntityBusCtor,
        &OnFullEntityBusCtor,
        g_fullEntityBusCtorHook,
        "FullEntityBus::FullEntityBus",
        kExpectedFullEntityBusProlog,
        sizeof(kExpectedFullEntityBusProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrBaseRefObjectCreate,
        &OnReferenceObjectCreate,
        g_baseRefObjCreateHook,
        "ReferenceObjectData::create",
        kExpectedBaseRefObjCreateProlog,
        sizeof(kExpectedBaseRefObjCreateProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrLogicRefObjectCreate,
        &OnReferenceObjectCreate,
        g_logicRefObjCreateHook,
        "LogicReferenceObjectData::create",
        kExpectedLogicRefObjCreateProlog,
        sizeof(kExpectedLogicRefObjCreateProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrWorldPartRefObjectCreate,
        &OnReferenceObjectCreate,
        g_worldPartRefObjCreateHook,
        "WorldPartReferenceObjectData::create",
        kExpectedWorldPartRefObjCreateProlog,
        sizeof(kExpectedWorldPartRefObjCreateProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrStreamedLogicRefObjectCreate,
        &OnReferenceObjectCreate,
        g_streamedLogicRefObjCreateHook,
        "LogicReferenceObjectData::createStreamed",
        kExpectedStreamedRefObjCreateProlog,
        sizeof(kExpectedStreamedRefObjCreateProlog));
    anyHookInstalled |= TryInstallMidHook(
        kAddrStreamedWorldPartRefObjectCreate,
        &OnReferenceObjectCreate,
        g_streamedWorldPartRefObjCreateHook,
        "WorldPartReferenceObjectData::createStreamed",
        kExpectedStreamedRefObjCreateProlog,
        sizeof(kExpectedStreamedRefObjCreateProlog));

    g_hooksInstalled.store(anyHookInstalled, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_installHooksLock);

    if (anyHookInstalled) {
        log::Info("BlueprintPatcher: active (pre-FullEntityBus + ReferenceObject zero-syscall hooks).");
    } else {
        log::Error("BlueprintPatcher: all pre-EntityBus hooks failed to install; leaving hooksInstalled=false.");
    }
}

} // namespace

void RegisterPreInstantiateCallback(PreInstantiateBlueprintCallback callback) {
    if (!callback) {
        return;
    }

    AcquireSRWLockExclusive(&g_callbackRegLock);
    const size_t count = g_preInstantiateCallbackCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count && i < kMaxPreInstantiateCallbacks; ++i) {
        if (g_preInstantiateCallbacks[i].load(std::memory_order_relaxed) == callback) {
            ReleaseSRWLockExclusive(&g_callbackRegLock);
            return;
        }
    }
    if (count >= kMaxPreInstantiateCallbacks) {
        ReleaseSRWLockExclusive(&g_callbackRegLock);
        return;
    }
    g_preInstantiateCallbacks[count].store(callback, std::memory_order_release);
    g_preInstantiateCallbackCount.store(count + 1, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_callbackRegLock);

    AcquireSRWLockExclusive(&g_stateLock);
    g_visitedBuses->clear();
    ReleaseSRWLockExclusive(&g_stateLock);
    g_entityBusCacheEpoch.fetch_add(1, std::memory_order_acq_rel);

    if (g_installed.load(std::memory_order_acquire)) {
        EnsurePreEntityBusHooksInstalled();
    }
}

void InstallBlueprintPatcher() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    g_enableRuleA  = true;
    g_enableRuleBC = true;

    EnsurePreEntityBusHooksInstalled();
}

void NotifyEntityBus(const void* entityBus, const void* dataContainerPtr) {
    if (!g_hooksInstalled.load(std::memory_order_acquire)) {
        return;
    }
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }
    if (dataContainerPtr) {
        InspectCandidatePtr(reinterpret_cast<uintptr_t>(dataContainerPtr));
    }
    if (entityBus) {
        ScanEntityBusObjectForDataBus(reinterpret_cast<uintptr_t>(entityBus));
    }
}

bool IsInterpolatedMultiplierData(const void* dataContainerPtr) {
    const auto dataAddr = reinterpret_cast<uintptr_t>(dataContainerPtr);
    if (!IsPlausibleInstanceAddr(dataAddr)) {
        return false;
    }

    uintptr_t expectedVft = 0;
    bool found = false;
    AcquireSRWLockShared(&g_stateLock);
    if (const auto it = g_interpolatedMultipliers->find(dataAddr); it != g_interpolatedMultipliers->end()) {
        expectedVft = it->second;
        found = true;
    }
    ReleaseSRWLockShared(&g_stateLock);

    if (!found) {
        return false;
    }

    uintptr_t liveVft = 0;
    if (!SafeReadPtrSeh(dataAddr, liveVft) || liveVft != expectedVft) {
        AcquireSRWLockExclusive(&g_stateLock);
        if (const auto it = g_interpolatedMultipliers->find(dataAddr);
            it != g_interpolatedMultipliers->end() && it->second == expectedVft) {
            g_interpolatedMultipliers->erase(it);
            g_interpolatedMultiplierCount.store(g_interpolatedMultipliers->size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_stateLock);
        return false;
    }

    return true;
}

} // namespace ru::frostbite
